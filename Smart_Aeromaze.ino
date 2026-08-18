/*
 * SMART AEROMAZE - ESP32 Firmware (Turn-Based, Multi-level)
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
const unsigned long MATCH_DURATION_MS = 5 * 60 * 1000UL; // 5 minutes for all levels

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

Player player1, player2;

// Current Active Player & Level Config
int currentPlayer = 1;
int currentPlayerPoints = 0;
int totalFacesForLevel = 8; // Senior default
int milestonesLeft = 8; 

// Turn tracking for current player
bool currentPlayerPassed[8] = {false};

// Per‑pin debounce timestamps
unsigned long lastPinTriggerTime[8] = {0};

// Totals for Match Result
int p1TotalPoints = 0;
int p2TotalPoints = 0;

// Level setting
int gameLevel = 1;

unsigned long matchStartTime = 0;
unsigned long pointFlashStartTime = 0;
unsigned long countdownStartTime = 0;
unsigned long gameOverStartTime = 0;
String winnerName = "";
bool matchEnded = false;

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

void appendCSV(const String& line) {
  File file = LittleFS.open(FILENAME_CSV, FILE_APPEND);
  if (!file) {
    file = LittleFS.open(FILENAME_CSV, FILE_WRITE);
    if (file) {
      file.println("Match ID,Date,Time,Player 1,Player 2,Points P1,Points P2,Total Faces Passed,Duration(sec),Winner,Timestamp");
      file.close();
      file = LittleFS.open(FILENAME_CSV, FILE_APPEND);
    }
  }
  if (file) {
    file.println(line);
    file.close();
  }
}

void saveMatchResult() {
  unsigned long duration = (matchStartTime > 0) ? (millis() - matchStartTime) / 1000 : 0;
  String winnerStr = (winnerName == "" || winnerName == "DRAW") ? "DRAW" : winnerName;
  int matchId = getMatchCount() + 1;
  setMatchCount(matchId);
  
  int totalFacesPassed = (p1TotalPoints + p2TotalPoints);
  String line = String(matchId) + "," +
                String(millis()/1000) + "," + 
                player1.name + "," + player2.name + "," +
                String(p1TotalPoints) + "," + String(p2TotalPoints) + "," +
                String(totalFacesPassed) + "," + String(duration) + "," +
                winnerStr + "," + String(millis());
  appendCSV(line);

  // --- Highest Score Calculation (Persisted) ---
  bestPref.begin("best", false);
  int bestScore = bestPref.getInt("score", 0);
  unsigned long bestTime = bestPref.getULong("time", 999999);
  
  // Check Player 1
  if (p1TotalPoints > bestScore || (p1TotalPoints == bestScore && duration < bestTime)) {
    bestPref.putString("name", player1.name);
    bestPref.putInt("score", p1TotalPoints);
    bestPref.putULong("time", duration);
  }
  // Check Player 2
  if (p2TotalPoints > bestScore || (p2TotalPoints == bestScore && duration < bestTime)) {
    bestPref.putString("name", player2.name);
    bestPref.putInt("score", p2TotalPoints);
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

void broadcastState() {
  StaticJsonDocument<512> doc;
  doc["type"] = "state";
  doc["phase"] = String(gameState);
  doc["level"] = gameLevel;
  doc["totalFaces"] = totalFacesForLevel;
  
  doc["currentPlayer"] = currentPlayer;
  
  if (currentPlayer == 1) {
    doc["playerName"] = player1.name;
    doc["playerPoints"] = currentPlayerPoints;
    doc["p1Total"] = p1TotalPoints;
    doc["p2Total"] = p2TotalPoints;
  } else {
    doc["playerName"] = player2.name;
    doc["playerPoints"] = currentPlayerPoints;
    doc["p1Total"] = p1TotalPoints;
    doc["p2Total"] = p2TotalPoints;
  }
  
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
      if (!player1.loggedIn) {
        player1.name = name;
        player1.loggedIn = true;
        gameState = STATE_REGISTERING;
        broadcastEvent("login_success", "player", "1");
        if (player2.loggedIn) {
          gameState = STATE_READY;
          broadcastState();
          broadcastEvent("players_ready");
        }
      } else if (!player2.loggedIn) {
        player2.name = name;
        player2.loggedIn = true;
        gameState = STATE_READY;
        broadcastEvent("login_success", "player", "2");
        broadcastState();
        broadcastEvent("players_ready");
      }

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

    } else if (msgType == "DOWNLOAD_RESULTS") {
      File file = LittleFS.open(FILENAME_CSV, FILE_READ);
      if (file) {
        String csvContent = file.readString();
        file.close();
        webSocket.sendTXT(num, csvContent);
        broadcastEvent("download_complete");
      } else {
        webSocket.sendTXT(num, "No CSV records found.");
      }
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
        currentPlayer = 1;
        currentPlayerPoints = 0;
        p1TotalPoints = 0;
        p2TotalPoints = 0;
        milestonesLeft = totalFacesForLevel;
        for (int i=0; i<8; i++) currentPlayerPassed[i] = false;
        
        if (player1.loggedIn && player2.loggedIn) gameState = STATE_READY;
        else gameState = STATE_IDLE;
        
        broadcastState();
      }
    }
  }
}

// --------------------------- GAME LOGIC FUNCTIONS ---------------------------
void resetGame() {
  gameState = STATE_IDLE;
  player1.loggedIn = false; player2.loggedIn = false;
  player1.name = ""; player2.name = "";
  winnerName = "";
  matchEnded = false;
  
  currentPlayer = 1;
  currentPlayerPoints = 0;
  p1TotalPoints = 0;
  p2TotalPoints = 0;
  milestonesLeft = totalFacesForLevel;
  for (int i=0; i<8; i++) currentPlayerPassed[i] = false;
  
  broadcastEvent("reset");
  broadcastState();
}

void handleGoalDetection() {
  unsigned long now = millis();

  for (int i = 0; i < totalFacesForLevel; i++) {
    if (now - lastPinTriggerTime[i] < 200) continue; // Per-pin debounce 200ms

    if (!digitalRead(facePins[i])) { // Sensor triggered (active low)
      lastPinTriggerTime[i] = now;
      if (gameState == STATE_PLAYING && !currentPlayerPassed[i]) {
        currentPlayerPassed[i] = true;
        milestonesLeft--;
        currentPlayerPoints++;
        
        gameState = STATE_POINT_SCORED;
        pointFlashStartTime = now;
        broadcastEvent("face_passed", "player", String(currentPlayer));
        broadcastState();
        break; // Only process one pin per loop iteration
      }
    }
  }
}

void checkPlayerTurnEnd() {
  if (milestonesLeft == 0) {
    if (currentPlayer == 1) {
      p1TotalPoints = currentPlayerPoints;
      currentPlayer = 2;
      currentPlayerPoints = 0;
      milestonesLeft = totalFacesForLevel;
      for (int i=0; i<totalFacesForLevel; i++) currentPlayerPassed[i] = false;
      broadcastEvent("turn_ended", "nextPlayer", "2");
    } else {
      p2TotalPoints = currentPlayerPoints;
      gameState = STATE_GAME_OVER;
      matchEnded = true;
      if (p1TotalPoints > p2TotalPoints) winnerName = player1.name;
      else if (p2TotalPoints > p1TotalPoints) winnerName = player2.name;
      else winnerName = "DRAW";
      broadcastEvent("match_end");
      saveMatchResult();
    }
    broadcastState();
  }
}

// --------------------------- SETUP & MAIN LOOP ---------------------------
void setup() {
  Serial.begin(115200);
  for (int i = 0; i < 8; i++) pinMode(facePins[i], INPUT);
  if (!initLittleFS()) Serial.println("LittleFS init failed!");

  preferences.begin("aeromaze", false);
  gameLevel = preferences.getInt("level", 1);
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
        currentPlayer = 1;
        currentPlayerPoints = 0;
        p1TotalPoints = 0;
        p2TotalPoints = 0;
        milestonesLeft = totalFacesForLevel;
        for (int i=0; i<totalFacesForLevel; i++) currentPlayerPassed[i] = false;
        winnerName = "";
        broadcastEvent("match_start");
        broadcastState();
      }
      break;
    case STATE_PLAYING:
      if (now - matchStartTime >= MATCH_DURATION_MS) {
        gameState = STATE_GAME_OVER;
        matchEnded = true;
        if (p1TotalPoints > p2TotalPoints) winnerName = player1.name;
        else if (p2TotalPoints > p1TotalPoints) winnerName = player2.name;
        else winnerName = "DRAW";
        broadcastEvent("match_end");
        saveMatchResult();
        broadcastState();
      }
      handleGoalDetection();
      checkPlayerTurnEnd();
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