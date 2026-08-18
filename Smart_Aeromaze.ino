/*
 * SMART AEROMAZE - ESP32 Firmware (Single‑Player Mode)
 * WebSocket-Driven, Non-Blocking Architecture
 * Includes DNS Server to redirect "AEROMAZE" to 192.168.4.1
 * 
 * Face Sensors (INPUT - active low):
 *   - GPIO 34, 35, 36, 39, 32, 33, 25, 26
 */

#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <WebSocketsServer.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <DNSServer.h>

// --------------------------- PIN DEFINITIONS ---------------------------
const int facePins[8] = {34, 35, 36, 39, 32, 33, 25, 26};

// --------------------------- GAME CONSTANTS ---------------------------
const int MAX_CSV_RECORDS = 50;
const char* FILENAME_CSV = "/results.csv";
const unsigned long MATCH_DURATION_MS = 5 * 60 * 1000UL; // 5 minutes

// --------------------------- GLOBAL STATE ---------------------------
enum GameState {
  STATE_IDLE,
  STATE_REGISTERING,
  STATE_READY,
  STATE_COUNTDOWN,
  STATE_PLAYING,
  STATE_PAUSED,
  STATE_POINT_SCORED,
  STATE_GAME_OVER
};

GameState gameState = STATE_IDLE;

struct Player {
  String name;
  bool loggedIn = false;
};

Player currentPlayer;

// Single Player Game Data
int playerPoints = 0;
int totalFacesForLevel = 8; // Senior default
int milestonesLeft = 8; 

// --------------------------- IR SENSOR STATE ---------------------------
// IR sensors are ACTIVE-LOW: HIGH = beam clear/released, LOW = beam blocked.
// A face is counted only on a genuine HIGH -> LOW transition. This prevents a
// continuously LOW/floating sensor from generating another face every loop.
const unsigned long SENSOR_DEBOUNCE_MS = 50;

bool sensorStableState[8] = {true, true, true, true, true, true, true, true};
bool sensorLastRawState[8] = {true, true, true, true, true, true, true, true};
bool sensorArmed[8] = {true, true, true, true, true, true, true, true};
unsigned long sensorLastChangeTime[8] = {0};

// A sensor that is already blocked when a game starts is NOT counted.
// It must first be released and then blocked again to register a face.
void prepareFaceSensorsForNewMatch() {
  unsigned long now = millis();
  for (int i = 0; i < 8; i++) {
    bool state = digitalRead(facePins[i]) == HIGH;
    sensorStableState[i] = state;
    sensorLastRawState[i] = state;
    sensorLastChangeTime[i] = now;
    sensorArmed[i] = state;
  }
}

// Level setting
int gameLevel = 1;

unsigned long matchStartTime = 0;
unsigned long pointFlashStartTime = 0;
unsigned long countdownStartTime = 0;
unsigned long gameOverStartTime = 0;
String winnerName = "";
bool matchEnded = false;
bool musicMuted = false;
bool sfxMuted = false;
int volumePercent = 75;

Preferences preferences;
Preferences bestPref; // For Highest Score persistence
AsyncWebServer server(80);
WebSocketsServer webSocket(81, "/ws");
DNSServer dnsServer;

// --------------------------- LITTLEFS & CSV HANDLING ---------------------------
bool initLittleFS() {
  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS Mount Failed");
    return false;
  }
  return true;
}

int getMatchCount() {
  preferences.begin("aeromaze", false);
  int count = preferences.getInt("matchCount", 0);
  preferences.end();
  return count;
}

void setMatchCount(int count) {
  preferences.begin("aeromaze", false);
  preferences.putInt("matchCount", count);
  preferences.end();
}

String csvEscape(const String& value) {
  String out = value;
  out.replace("\"", "\"\"");
  return String("\"") + out + String("\"");
}

void appendCSV(const String& line) {
  const char* header = "Match ID,Player,Level,Level Name,Points,Total Faces Passed,Duration(sec),Winner,Timestamp";

  // FILE_APPEND can create a new file without giving us a chance to write the
  // header first. Always create the header explicitly when the results file
  // does not exist (or is empty), otherwise the browser sees the first match
  // as the CSV header and renders no records.
  bool needsHeader = !LittleFS.exists(FILENAME_CSV);
  if (!needsHeader) {
    File check = LittleFS.open(FILENAME_CSV, FILE_READ);
    needsHeader = !check || check.size() == 0;
    if (check) check.close();
  }

  if (needsHeader) {
    File headerFile = LittleFS.open(FILENAME_CSV, FILE_WRITE);
    if (headerFile) {
      headerFile.println(header);
      headerFile.close();
    } else {
      Serial.println("Could not create results.csv");
      return;
    }
  }

  File file = LittleFS.open(FILENAME_CSV, FILE_APPEND);
  if (file) {
    file.println(line);
    file.close();
  } else {
    Serial.println("Could not append to results.csv");
  }
}

void saveMatchResult() {
  unsigned long duration = (matchStartTime > 0) ? (millis() - matchStartTime) / 1000 : 0;
  String winnerStr = (winnerName == "" || winnerName == "TIME'S UP") ? "TIME'S UP" : winnerName;
  int matchId = getMatchCount() + 1;
  setMatchCount(matchId);
  
  int totalFacesPassed = totalFacesForLevel - milestonesLeft;
  String levelName = (gameLevel == 1) ? "SENIOR" : (gameLevel == 2) ? "JUNIOR" : "INFANT";
  String line = String(matchId) + "," +
                csvEscape(currentPlayer.name) + "," +
                String(gameLevel) + "," +
                csvEscape(levelName) + "," +
                String(playerPoints) + "," +
                String(totalFacesPassed) + "," +
                String(duration) + "," +
                csvEscape(winnerStr) + "," +
                String(millis());
  appendCSV(line);

  // --- Highest Score Calculation (Persisted) ---
  bestPref.begin("best", false);
  int bestScore = bestPref.getInt("score", 0);
  unsigned long bestTime = bestPref.getULong("time", 999999);
  
  // Single player highest score
  if (playerPoints > bestScore || (playerPoints == bestScore && duration < bestTime)) {
    bestPref.putString("name", currentPlayer.name);
    bestPref.putInt("score", playerPoints);
    bestPref.putULong("time", duration);
  }
  bestPref.end();
}

// --------------------------- WEBSOCKET BROADCASTS ---------------------------
void broadcastEvent(const String& event, const String& extraKey = "", const String& extraValue = "") {
  StaticJsonDocument<128> doc;
  doc["event"] = event;
  if (extraKey.length() > 0) doc[extraKey] = extraValue;
  String output;
  serializeJson(doc, output);
  webSocket.broadcastTXT(output);
}

const char* gameStateName() {
  switch (gameState) {
    case STATE_IDLE: return "idle";
    case STATE_REGISTERING: return "registering";
    case STATE_READY: return "ready";
    case STATE_COUNTDOWN: return "countdown";
    case STATE_PLAYING: return "playing";
    case STATE_PAUSED: return "paused";
    case STATE_POINT_SCORED: return "point_scored";
    case STATE_GAME_OVER: return "game_over";
    default: return "idle";
  }
}

void broadcastState() {
  StaticJsonDocument<512> doc;
  doc["type"] = "state";
  doc["phase"] = gameStateName();
  doc["musicMuted"] = musicMuted;
  doc["sfxMuted"] = sfxMuted;
  doc["volume"] = volumePercent;
  doc["level"] = gameLevel;
  doc["totalFaces"] = totalFacesForLevel;
  
  doc["playerName"] = currentPlayer.name;
  doc["playerPoints"] = playerPoints;
  
  doc["milestonesLeft"] = milestonesLeft;
  
  long remaining = 0;
  if (gameState == STATE_PLAYING || gameState == STATE_PAUSED || gameState == STATE_POINT_SCORED) {
    unsigned long elapsed = millis() - matchStartTime;
    remaining = (MATCH_DURATION_MS > elapsed) ? (MATCH_DURATION_MS - elapsed) / 1000 : 0;
  } else if (gameState == STATE_COUNTDOWN) {
    remaining = 3 - (millis() - countdownStartTime) / 1000;
    if (remaining < 0) remaining = 0;
  }
  doc["timer"] = remaining;
  doc["winner"] = winnerName;
  doc["matchEnded"] = matchEnded;

  bestPref.begin("best", false);
  doc["bestPlayer"] = bestPref.getString("name", "");
  doc["bestScore"] = bestPref.getInt("score", 0);
  bestPref.end();

  String output;
  serializeJson(doc, output);
  webSocket.broadcastTXT(output);
}

// --------------------------- WEBSOCKET EVENT HANDLER ---------------------------
void handleWebSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (type == WStype_TEXT) {
    String message = String((char*)payload);
    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, message);
    if (err) return;

    String msgType = doc["type"];
    
    if (msgType == "login") {
      String name = doc["playerName"];
      currentPlayer.name = name;
      currentPlayer.loggedIn = true;
      gameState = STATE_READY;
      broadcastEvent("login_success", "player", "1");
      broadcastEvent("players_ready");
      broadcastState();

    } else if (msgType == "PLAY_MATCH") {
      if (gameState == STATE_READY) {
        countdownStartTime = millis();
        gameState = STATE_COUNTDOWN;
        broadcastEvent("countdown");
        broadcastState();
      } else if (gameState == STATE_PAUSED) {
        gameState = STATE_PLAYING;
        matchStartTime += (millis() - gameOverStartTime);
        broadcastEvent("match_resume");
        broadcastState();
      }

    } else if (msgType == "PAUSE_MATCH") {
      if (gameState == STATE_PLAYING || gameState == STATE_POINT_SCORED) {
        gameOverStartTime = millis();
        gameState = STATE_PAUSED;
        broadcastEvent("match_pause");
        broadcastState();
      }

    } else if (msgType == "RESUME_MATCH") {
      if (gameState == STATE_PAUSED) {
        gameState = STATE_PLAYING;
        matchStartTime += (millis() - gameOverStartTime);
        broadcastEvent("match_resume");
        broadcastState();
      }

    } else if (msgType == "RESET_MATCH") {
      resetGame();

    } else if (msgType == "PROCEED_NEXT_PLAYER") {
      // The previous result has already been saved by the time the game
      // reaches STATE_GAME_OVER. Clear the active player and return to
      // registration without deleting the saved history/leaderboard data.
      if (gameState == STATE_GAME_OVER) {
        currentPlayer.loggedIn = false;
        currentPlayer.name = "";
        playerPoints = 0;
        milestonesLeft = totalFacesForLevel;
        winnerName = "";
        matchEnded = false;
        prepareFaceSensorsForNewMatch();
        gameState = STATE_IDLE;
        broadcastEvent("next_player");
        broadcastState();
      }

    } else if (msgType == "RESTART_MATCH") {
      if (currentPlayer.loggedIn) {
        playerPoints = 0;
        milestonesLeft = totalFacesForLevel;
        winnerName = "";
        matchEnded = false;
        prepareFaceSensorsForNewMatch();
        countdownStartTime = millis();
        gameState = STATE_COUNTDOWN;
        broadcastEvent("countdown");
        broadcastState();
      }

    } else if (msgType == "DOWNLOAD_RESULTS") {
      File file = LittleFS.open(FILENAME_CSV, FILE_READ);
      if (file) {
        String csvContent = file.readString();
        file.close();
        webSocket.sendTXT(num, csvContent);
      } else {
        webSocket.sendTXT(num, "No CSV records found.");
      }
    } else if (msgType == "SET_MUSIC_MUTE") {
      musicMuted = doc["muted"] | false;
      preferences.begin("aeromaze", false);
      preferences.putBool("musicMuted", musicMuted);
      preferences.end();
      broadcastState();

    } else if (msgType == "SET_SFX_MUTE") {
      sfxMuted = doc["muted"] | false;
      preferences.begin("aeromaze", false);
      preferences.putBool("sfxMuted", sfxMuted);
      preferences.end();
      broadcastState();

    } else if (msgType == "SET_VOLUME") {
      int volume = doc["volume"] | 75;
      volumePercent = constrain(volume, 0, 100);
      preferences.begin("aeromaze", false);
      preferences.putInt("volume", volumePercent);
      preferences.end();
      broadcastState();

    } else if (msgType == "SETTINGS_LEVEL") {
      int level = doc["level"];
      if (level >= 1 && level <= 3) {
        preferences.begin("aeromaze", false);
        preferences.putInt("level", level);
        preferences.end();
        gameLevel = level;
        
        if (level == 1) totalFacesForLevel = 8; // Senior
        else if (level == 2) totalFacesForLevel = 5; // Junior
        else totalFacesForLevel = 3; // Infant

        // Reset game to apply new rules
        matchEnded = false;
        playerPoints = 0;
        milestonesLeft = totalFacesForLevel;
        prepareFaceSensorsForNewMatch();
        
        if (currentPlayer.loggedIn) gameState = STATE_READY;
        else gameState = STATE_IDLE;
        
        broadcastState();
      }
    }
  }
}

// --------------------------- GAME LOGIC FUNCTIONS ---------------------------
void resetGame() {
  gameState = STATE_IDLE;
  currentPlayer.loggedIn = false;
  currentPlayer.name = "";
  winnerName = "";
  matchEnded = false;
  playerPoints = 0;
  milestonesLeft = totalFacesForLevel;
  prepareFaceSensorsForNewMatch();
  
  broadcastEvent("reset");
  broadcastState();
}

void handleGoalDetection() {
  const unsigned long now = millis();

  for (int i = 0; i < totalFacesForLevel; i++) {
    // Active-low IR output: HIGH means clear, LOW means blocked.
    bool rawReleased = (digitalRead(facePins[i]) == HIGH);

    // Detect raw changes and start debounce timing.
    if (rawReleased != sensorLastRawState[i]) {
      sensorLastRawState[i] = rawReleased;
      sensorLastChangeTime[i] = now;
    }

    // Ignore transitions until the new level is stable.
    if (now - sensorLastChangeTime[i] < SENSOR_DEBOUNCE_MS) continue;

    if (rawReleased != sensorStableState[i]) {
      sensorStableState[i] = rawReleased;

      if (sensorStableState[i]) {
        // Beam clear: arm the sensor for the next interruption.
        sensorArmed[i] = true;
      } else if (sensorArmed[i]) {
        // Genuine HIGH -> LOW transition: one face passed.
        sensorArmed[i] = false;

        if (gameState == STATE_PLAYING && milestonesLeft > 0) {
          milestonesLeft--;
          playerPoints++;

          gameState = STATE_POINT_SCORED;
          pointFlashStartTime = now;
          broadcastEvent("face_passed", "player", "1");
          broadcastState();
          break;
        }
      }
    }
  }
}

// --------------------------- SETUP & MAIN LOOP ---------------------------
void setup() {
  Serial.begin(115200);
  // GPIO 34-39 are input-only and have no internal pull-up resistors.
  // Keep INPUT and ensure each IR module provides a defined HIGH/LOW output.
  for (int i = 0; i < 8; i++) pinMode(facePins[i], INPUT);
  prepareFaceSensorsForNewMatch();
  if (!initLittleFS()) Serial.println("LittleFS init failed!");

  preferences.begin("aeromaze", false);
  gameLevel = preferences.getInt("level", 1);
  musicMuted = preferences.getBool("musicMuted", false);
  sfxMuted = preferences.getBool("sfxMuted", false);
  volumePercent = preferences.getInt("volume", 75);
  preferences.end();
  
  if (gameLevel == 1) totalFacesForLevel = 8;
  else if (gameLevel == 2) totalFacesForLevel = 5;
  else totalFacesForLevel = 3;
  milestonesLeft = totalFacesForLevel;

  WiFi.softAP("SMARTAEROMAZE001", "12345678");
  Serial.print("AP IP address: ");
  Serial.println(WiFi.softAPIP());

  dnsServer.start(53, "*", WiFi.softAPIP()); 

  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
    request->send(LittleFS, "/index.html", "text/html");
  });
  server.serveStatic("/", LittleFS, "/");
  server.onNotFound([](AsyncWebServerRequest *request){
    request->send(LittleFS, "/index.html", "text/html");
  });
  server.begin();
  webSocket.begin();
  webSocket.onEvent(handleWebSocketEvent);
  broadcastState();
}

void loop() {
  dnsServer.processNextRequest();
  webSocket.loop();
  unsigned long now = millis();

  switch (gameState) {
    case STATE_COUNTDOWN:
      if (now - countdownStartTime >= 3000) {
        gameState = STATE_PLAYING;
        matchStartTime = now;
        matchEnded = false;
        playerPoints = 0;
        milestonesLeft = totalFacesForLevel;
        winnerName = "";
        // Re-sample at PLAYING transition so a blocked sensor during countdown
        // cannot be interpreted as a new face.
        prepareFaceSensorsForNewMatch();
        broadcastEvent("match_start");
        broadcastState();
      }
      break;
    case STATE_PLAYING:
      // Check for Timer or Milestones completion
      if (now - matchStartTime >= MATCH_DURATION_MS) {
        gameState = STATE_GAME_OVER;
        matchEnded = true;
        winnerName = "TIME'S UP";
        saveMatchResult();
        broadcastEvent("results_updated");
        broadcastEvent("match_end", "winner", winnerName);
        broadcastState();
      } else if (milestonesLeft <= 0) {
        gameState = STATE_GAME_OVER;
        matchEnded = true;
        winnerName = currentPlayer.name;
        saveMatchResult();
        broadcastEvent("results_updated");
        broadcastEvent("match_end", "winner", winnerName);
        broadcastState();
      }
      handleGoalDetection();
      break;
    case STATE_POINT_SCORED:
      if (now - pointFlashStartTime >= 1500) {
        gameState = STATE_PLAYING;
        broadcastState();
      }
      break;
    case STATE_PAUSED:
    case STATE_GAME_OVER: break;
    default: break;
  }

  static unsigned long lastStateSend = 0;
  if (now - lastStateSend >= 1000) {
    lastStateSend = now;
    if (gameState == STATE_PLAYING || gameState == STATE_POINT_SCORED || gameState == STATE_COUNTDOWN) {
      broadcastState();
    }
  }
}