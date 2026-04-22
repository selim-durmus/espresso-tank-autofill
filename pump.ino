/*
 * Espresso tank auto-fill.
 * Pump ON: both sensors empty (safety - prevents start if one sensor fails)
 * Pump OFF: top sensor has water (critical - stop even if bottom fails)
 * Latch: if 60s max run hits AND both sensors read NO water — no pump until power cycle OR reset button.
 */
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <WiFi.h>
#include <HTTPClient.h>

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

// --- Sensor and LED pins ---
const int sensorBottomPin = 4;   // Empties first = when to refill
const int sensorTopPin = 23;     // Full detection = when to stop
const int ledEmpty = 5;
const int ledFull = 19;
const int resetButtonPin = 15;   // Momentary to GND; clears safety latches

// --- Wi-Fi and Tasmota config ---
const char* WIFI_SSID = "XX";
const char* WIFI_PASS = "XX";
const char* TASMOTA_IP = "XX";

// --- Control parameters ---
const unsigned long LOOP_DELAY = 200;
const int REQUIRED_STABLE = 3;
// Failsafe: max continuous pump run if top sensor fails (limits flood volume)
const unsigned long MAX_PUMP_RUN_MS = 60000;  // 60 seconds
const int HTTP_RETRIES = 5;
const unsigned long RETRY_DELAY_MS = 1000;

// --- Internal state ---
int stableEmptyCount = 0;
int stableFullCount = 0;
bool pumpOn = false;
unsigned long pumpStartMillis = 0;
bool safetyMaxRunTripped = false;  // Max run hit; cleared on normal both-empty cycle (unless latched)
bool haltUntilPowerCycle = false;  // Latched: 50s failsafe + both sensors NO water — no pump until reboot
bool displayAvailable = false;
bool screenAsleep = false;
unsigned long screenIdleSince = 0;
const unsigned long SCREEN_SLEEP_MS = 15000;

unsigned long lastResetMillis = 0;
int resetCount = 0;
const unsigned long RESET_BANNER_MS = 2500;

// --- Status tracking ---
bool wifiConnected = false;
int lastHttpCode = -999;
String lastHttpMsg = "NONE";
String lastCommand = "NONE";

unsigned long lastLoopTime = 0;

// --- HTTP code meanings (for display) ---
const char* getHttpStatusMsg(int code) {
  if (code > 0) return (code == 200) ? "OK" : "ERR";
  switch (code) {
    case -1:  return "NO CONN";   // Couldn't connect: WiFi stale, timeout, or Tasmota unreachable
    case -2:  return "SEND FAIL";
    case -4:  return "NOT CONN";
    case -5:  return "CONN LOST";
    case -11: return "TIMEOUT";    // Server didn't respond in time
    default:  return "FAIL";
  }
}

void fullWifiReconnect() {
  WiFi.disconnect();
  delay(500);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
    delay(250);
  }
}

// Tasmota JSON: {"POWER":"OFF"} or {"POWER1":"OFF"} etc. (case-insensitive)
bool tasmotaPayloadIndicatesOff(const String& payload) {
  String u = payload;
  u.toUpperCase();
  if (u.indexOf("\"POWER\":\"OFF\"") >= 0) return true;
  if (u.indexOf("\"POWER1\":\"OFF\"") >= 0) return true;
  if (u.indexOf("\"POWER2\":\"OFF\"") >= 0) return true;
  if (u.indexOf("\"POWER3\":\"OFF\"") >= 0) return true;
  return false;
}

// Read current relay state (cmnd=Power with no argument)
bool tasmotaQueryConfirmsOff() {
  HTTPClient http;
  String url = String("http://") + TASMOTA_IP + "/cm?cmnd=Power";
  http.begin(url);
  http.setTimeout(5000);
  int code = http.GET();
  if (code <= 0) {
    http.end();
    return false;
  }
  String payload = http.getString();
  http.end();
  bool ok = tasmotaPayloadIndicatesOff(payload);
  if (!ok) {
    Serial.println("Tasmota cmnd=Power (read state) body:");
    Serial.println(payload);
  }
  return ok;
}

void setup() {
  Serial.begin(115200);

  pinMode(sensorTopPin, INPUT_PULLUP);
  pinMode(sensorBottomPin, INPUT_PULLUP);
  pinMode(ledEmpty, OUTPUT);
  pinMode(ledFull, OUTPUT);
  pinMode(resetButtonPin, INPUT_PULLUP);

  if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    displayAvailable = true;
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
  } else {
    Serial.println("SSD1306 not found (continuing without display).");
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  Serial.print("Connecting to WiFi");
  unsigned long start = millis();

  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(250);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    wifiConnected = true;
    Serial.println();
    Serial.print("WiFi connected, IP: ");
    Serial.println(WiFi.localIP());
  } else {
    wifiConnected = false;
    Serial.println();
    Serial.println("WiFi connection failed (continuing offline).");
  }
}

void loop() {

  if (millis() - lastLoopTime < LOOP_DELAY) return;
  lastLoopTime = millis();

  // --- Reset button (falling edge: clears latches on every press) ---
  static bool prevResetBtn = HIGH;
  bool resetBtn = digitalRead(resetButtonPin);
  if (prevResetBtn == HIGH && resetBtn == LOW) {
    resetCount++;
    lastResetMillis = millis();
    Serial.printf("Reset button pressed (#%d).\n", resetCount);
    haltUntilPowerCycle = false;
    safetyMaxRunTripped = false;
    lastHttpMsg = "RESET";
  }
  prevResetBtn = resetBtn;

  wifiConnected = (WiFi.status() == WL_CONNECTED);
  // WiFi only connects when needed (in turnPump) - no periodic reconnect

  bool topHasWater = (digitalRead(sensorTopPin) == LOW);
  bool bottomHasWater = (digitalRead(sensorBottomPin) == LOW);

  bool isEmpty = (!topHasWater && !bottomHasWater);  // Both empty = need refill
  bool topFull = topHasWater;  // Pump stops when top has water (critical, independent of bottom)

  if (isEmpty) {
    stableEmptyCount++;
    if (!haltUntilPowerCycle) {
      safetyMaxRunTripped = false;  // Normal new empty cycle — clear 50s fuse banner
    }
  } else {
    stableEmptyCount = 0;
  }

  // --- Turn pump ON (both sensors empty) ---
  if (!haltUntilPowerCycle && stableEmptyCount >= REQUIRED_STABLE && !pumpOn) {
    if (turnPump(true)) {
      pumpOn = true;
      pumpStartMillis = millis();
    }
  }

  // --- Turn pump OFF when top has water ---
  if (pumpOn && topFull) {
    stableFullCount++;
    if (stableFullCount >= REQUIRED_STABLE) {
      if (turnPump(false)) {
        pumpOn = false;
        stableFullCount = 0;
      }
    }
  } else {
    stableFullCount = 0;
  }

  // --- Failsafe: max run time (top sensor stuck / failed) ---
  if (pumpOn && (millis() - pumpStartMillis > MAX_PUMP_RUN_MS)) {
    Serial.println("FAILSAFE: max pump run (60s) — forcing OFF.");
    safetyMaxRunTripped = true;
    lastHttpMsg = "60s FUSE";
    if (turnPump(false)) {
      pumpOn = false;
    }
    // If both sensors still read NO water, assume unsafe (e.g. dual sensor fault) — never auto-restart
    if (!topHasWater && !bottomHasWater) {
      haltUntilPowerCycle = true;
      Serial.println("LATCH: 60s failsafe + both sensors NO water — power-cycle ESP32 or press reset button to resume.");
      lastHttpMsg = "HALT RESET";
    }
  }

  // --- LEDs ---
  if (isEmpty) {
    digitalWrite(ledEmpty, HIGH);
    digitalWrite(ledFull, LOW);
  } else if (topFull) {
    digitalWrite(ledEmpty, LOW);
    digitalWrite(ledFull, HIGH);
  } else {
    digitalWrite(ledEmpty, LOW);
    digitalWrite(ledFull, LOW);
  }

  // --- Display sleep/wake ---
  bool recentReset = (lastResetMillis > 0 && millis() - lastResetMillis < RESET_BANNER_MS);
  bool systemIdle = !pumpOn && !haltUntilPowerCycle && !safetyMaxRunTripped && !recentReset;

  if (displayAvailable) {
    if (systemIdle) {
      if (screenIdleSince == 0) screenIdleSince = millis();
      if (!screenAsleep && millis() - screenIdleSince >= SCREEN_SLEEP_MS) {
        display.ssd1306_command(SSD1306_DISPLAYOFF);
        screenAsleep = true;
      }
    } else {
      screenIdleSince = 0;
      if (screenAsleep) {
        display.ssd1306_command(SSD1306_DISPLAYON);
        screenAsleep = false;
      }
    }

    if (!screenAsleep) {
      display.clearDisplay();
      display.setCursor(0, 0);
      if (recentReset) {
        display.print("!! RESET #");
        display.print(resetCount);
        display.println(" !!");
      } else if (haltUntilPowerCycle) {
        display.println("!! HALT: RESET ESP !!");
      } else if (safetyMaxRunTripped) {
        display.println("!! SAFE: 60s MAX !!");
      } else {
        display.println(isEmpty ? "Status: EMPTY" : (topFull ? "Status: FULL" : "Status: PARTIAL"));
      }
      display.setCursor(0, 16);
      display.print("Top: ");
      display.println(topHasWater ? "WATER" : "NO");
      display.print("Bottom: ");
      display.println(bottomHasWater ? "WATER" : "NO");
      display.print("Pump: ");
      display.println(pumpOn ? "ON" : "OFF");
      display.setCursor(0, 48);
      display.print("WiFi:");
      display.print(wifiConnected ? "OK " : "DOWN ");
      display.print("HTTP:");
      display.print(lastHttpCode);
      display.print(" ");
      display.println(getHttpStatusMsg(lastHttpCode));
      display.setCursor(0, 56);
      display.print(lastCommand);
      display.print(" ");
      display.println(lastHttpMsg);
      display.display();
    }
  }
}

bool turnPump(bool on) {

  lastCommand = on ? "ON" : "OFF";

  if (on && haltUntilPowerCycle) {
    lastHttpMsg = "HALT";
    return false;
  }

  for (int attempt = 1; attempt <= HTTP_RETRIES; attempt++) {

    if (WiFi.status() != WL_CONNECTED) {
      wifiConnected = false;
      lastHttpCode = -1;
      lastHttpMsg = "NO WIFI";
      Serial.printf("Attempt %d/%d: WiFi not connected. Doing full reconnect...\n", attempt, HTTP_RETRIES);
      fullWifiReconnect();
      if (WiFi.status() != WL_CONNECTED) {
        if (attempt < HTTP_RETRIES) delay(RETRY_DELAY_MS);
        continue;
      }
    }

    wifiConnected = true;

    HTTPClient http;
    String url = String("http://") + TASMOTA_IP + "/cm?cmnd=Power%20";
    url += lastCommand;

    http.begin(url);
    http.setTimeout(5000);  // 5 sec timeout for reliability
    int httpCode = http.GET();

    lastHttpCode = httpCode;

    if (httpCode > 0) {
      String payload = http.getString();
      http.end();

      // Pump OFF: confirm Tasmota reports OFF (not just HTTP 200)
      if (!on) {
        if (!tasmotaPayloadIndicatesOff(payload)) {
          delay(300);  // brief settle for relay
          if (!tasmotaQueryConfirmsOff()) {
            lastHttpMsg = "OFF UNVER";
            Serial.println("Tasmota OFF not verified — retrying.");
            Serial.println("Body from Power Off command was:");
            Serial.println(payload);
            if (attempt < HTTP_RETRIES) {
              fullWifiReconnect();
              delay(RETRY_DELAY_MS);
            }
            continue;
          }
        }
      }

      lastHttpMsg = "OK";
      if (attempt > 1) Serial.printf("Succeeded on attempt %d\n", attempt);
      return true;
    }

    lastHttpMsg = getHttpStatusMsg(httpCode);
    http.end();

    Serial.printf("Attempt %d/%d failed: HTTP %d (%s)\n", attempt, HTTP_RETRIES, httpCode, lastHttpMsg);

    if (attempt < HTTP_RETRIES) {
      Serial.println("Retrying after full WiFi reconnect...");
      fullWifiReconnect();
      delay(RETRY_DELAY_MS);
    }
  }

  lastHttpMsg = "RETRY EXH";
  return false;
}