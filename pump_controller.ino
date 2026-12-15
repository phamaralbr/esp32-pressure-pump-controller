#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <esp_system.h>
#include <time.h>

#include "secrets.h"
#include "ui_html.h"

// Hardware pins (Wemos S2 Mini)
#define pinPressostato 18
#define pinBomba 35

// NTP / Timezone (POSIX TZ string, e.g. BRT3 = UTC-3)
const char *TZ_INFO = "BRT3";
const char *NTP_SERVER_1 = "pool.ntp.org";
const char *NTP_SERVER_2 = "time.nist.gov";

const char *ssid = WIFI_SSID;
const char *password = WIFI_PASSWORD;

// Controller states
enum PumpState {
  STATE_IDLE,
  STATE_FILLING,
  STATE_SETTLING,
  STATE_SAFETY_LOCK
};

// Persistent configuration (saved in NVS)
struct PumpConfig {
  uint16_t maxRunSec = 240;
  uint8_t signalsRequired = 2;
  uint16_t cooldownMs = 3000;
  uint16_t minLowMs = 2000;
  uint16_t minHighMs = 2000;
  uint16_t wifiRebootMin = 120;
};

// Daily schedule slots (HH:MM)
struct ScheduleSlot {
  uint8_t hour;
  uint8_t minute;
};

const size_t MAX_SCHEDULE_SLOTS = 10;
const size_t MAX_LOGS = 40;

struct LogEntry {
  char ts[24];
  char cat[8];
  char type[20];
  char detail[64];
};

Preferences prefs;
WebServer server(80);

PumpConfig cfg;
PumpState state = STATE_IDLE;
bool bombaLigada = false;
bool currentFillIsScheduled = false;

uint8_t signalsConfirmed = 0;
unsigned long fillStartMs = 0;
unsigned long totalFillRunMs = 0;
unsigned long segmentStartMs = 0;
unsigned long settleStartMs = 0;
unsigned long lastSignalCountedMs = 0;

// Debounced pressostat state
int rawPressostat = HIGH;
int debouncedPressostat = HIGH;
unsigned long lastRawChangeMs = 0;

// Schedule state
bool scheduleEnabled = true;
ScheduleSlot scheduleSlots[MAX_SCHEDULE_SLOTS];
size_t scheduleCount = 0;
long lastTriggeredMinuteKey = -1;

// WiFi & watchdog tracking
unsigned long lastWifiConnectedMs = 0;
unsigned long lastWifiReconnectAttemptMs = 0;

// Fixed-size ring-buffer log (newest at index 0)
LogEntry logs[MAX_LOGS];
size_t logCount = 0;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

const char *resetReasonStr(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_SW: return "SW_RESET";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "WDT";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    default: return "OTHER";
  }
}

bool getNtpTime(struct tm *out) {
  if (!getLocalTime(out, 0)) return false;
  return (out->tm_year + 1900) >= 2024;
}

void formatTimestamp(char *buf, size_t len) {
  struct tm ti;
  if (getNtpTime(&ti)) {
    snprintf(buf, len, "%02d/%02d %02d:%02d:%02d",
             ti.tm_mon + 1, ti.tm_mday, ti.tm_hour, ti.tm_min, ti.tm_sec);
  } else {
    unsigned long sec = millis() / 1000;
    snprintf(buf, len, "UP+%lus", sec);
  }
}

void addLog(const char *cat, const char *type, const char *detail) {
  if (logCount < MAX_LOGS) {
    logCount++;
  }
  for (size_t i = logCount - 1; i > 0; --i) {
    logs[i] = logs[i - 1];
  }
  formatTimestamp(logs[0].ts, sizeof(logs[0].ts));
  strlcpy(logs[0].cat, cat, sizeof(logs[0].cat));
  strlcpy(logs[0].type, type, sizeof(logs[0].type));
  strlcpy(logs[0].detail, detail, sizeof(logs[0].detail));
}

void parseScheduleString(const String &csv) {
  scheduleCount = 0;
  int start = 0;
  while (start < (int)csv.length() && scheduleCount < MAX_SCHEDULE_SLOTS) {
    int comma = csv.indexOf(',', start);
    String token = (comma == -1) ? csv.substring(start) : csv.substring(start, comma);
    token.trim();
    if (token.length() == 5 && token.charAt(2) == ':') {
      int hh = token.substring(0, 2).toInt();
      int mm = token.substring(3, 5).toInt();
      if (hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
        scheduleSlots[scheduleCount].hour = (uint8_t)hh;
        scheduleSlots[scheduleCount].minute = (uint8_t)mm;
        scheduleCount++;
      }
    }
    if (comma == -1) break;
    start = comma + 1;
  }
}

String scheduleToString() {
  String out;
  for (size_t i = 0; i < scheduleCount; ++i) {
    if (i > 0) out += ",";
    char buf[6];
    snprintf(buf, sizeof(buf), "%02u:%02u", scheduleSlots[i].hour, scheduleSlots[i].minute);
    out += buf;
  }
  return out;
}

void loadConfig() {
  prefs.begin("pump-ctrl", true);
  cfg.maxRunSec = prefs.getUShort("maxRunSec", 240);
  cfg.signalsRequired = prefs.getUChar("signalsReq", 2);
  cfg.cooldownMs = prefs.getUShort("cooldownMs", 3000);
  cfg.minLowMs = prefs.getUShort("minLowMs", 2000);
  cfg.minHighMs = prefs.getUShort("minHighMs", 2000);
  cfg.wifiRebootMin = prefs.getUShort("wifiReboot", 120);
  scheduleEnabled = prefs.getBool("schedEn", true);
  String schedCsv = prefs.getString("schedTimes", "14:00,23:30");
  String rebootNote = prefs.getString("rebootNote", "");
  prefs.end();

  parseScheduleString(schedCsv);

  if (rebootNote.length() > 0) {
    addLog("SYS", "WIFI_REBOOT", rebootNote.c_str());
    prefs.begin("pump-ctrl", false);
    prefs.remove("rebootNote");
    prefs.end();
  }
}

void saveConfigToNvs() {
  prefs.begin("pump-ctrl", false);
  prefs.putUShort("maxRunSec", cfg.maxRunSec);
  prefs.putUChar("signalsReq", cfg.signalsRequired);
  prefs.putUShort("cooldownMs", cfg.cooldownMs);
  prefs.putUShort("minLowMs", cfg.minLowMs);
  prefs.putUShort("minHighMs", cfg.minHighMs);
  prefs.putUShort("wifiReboot", cfg.wifiRebootMin);
  prefs.end();
}

void saveScheduleToNvs() {
  prefs.begin("pump-ctrl", false);
  prefs.putBool("schedEn", scheduleEnabled);
  prefs.putString("schedTimes", scheduleToString());
  prefs.end();
}

// ---------------------------------------------------------------------------
// Pump Control
// ---------------------------------------------------------------------------

void ligarBomba() {
  digitalWrite(pinBomba, HIGH);
  digitalWrite(LED_BUILTIN, HIGH);
  bombaLigada = true;
  segmentStartMs = millis();
}

void desligarBomba() {
  if (bombaLigada) {
    totalFillRunMs += (millis() - segmentStartMs);
  }
  digitalWrite(pinBomba, LOW);
  digitalWrite(LED_BUILTIN, LOW);
  bombaLigada = false;
}

void startFillCycle(bool scheduled) {
  if (state != STATE_IDLE) return;
  currentFillIsScheduled = scheduled;
  signalsConfirmed = 0;
  totalFillRunMs = 0;
  fillStartMs = millis();
  lastSignalCountedMs = 0;
  state = STATE_FILLING;
  ligarBomba();
}

void stopFillManual() {
  if (state != STATE_FILLING && state != STATE_SETTLING) return;
  desligarBomba();
  unsigned long sec = totalFillRunMs / 1000;
  char detail[64];
  snprintf(detail, sizeof(detail), "Stopped manually after %lus", sec);
  addLog("FILL", "MANUAL_FILL", detail);
  state = STATE_IDLE;
  signalsConfirmed = 0;
}

void updatePressostat() {
  int reading = digitalRead(pinPressostato);
  unsigned long now = millis();

  if (reading != rawPressostat) {
    rawPressostat = reading;
    lastRawChangeMs = now;
  }

  unsigned long requiredDebounce = (rawPressostat == HIGH) ? cfg.minHighMs : cfg.minLowMs;
  if (rawPressostat != debouncedPressostat && (now - lastRawChangeMs >= requiredDebounce)) {
    debouncedPressostat = rawPressostat;
  }
}

void updateStateMachine() {
  unsigned long now = millis();

  if (state == STATE_SAFETY_LOCK) {
    desligarBomba();
    return;
  }

  if (state == STATE_FILLING) {
    unsigned long activeRunMs = totalFillRunMs + (bombaLigada ? (now - segmentStartMs) : 0);
    if (activeRunMs >= (unsigned long)cfg.maxRunSec * 1000UL) {
      desligarBomba();
      state = STATE_SAFETY_LOCK;
      char detail[64];
      snprintf(detail, sizeof(detail), "Pump exceeded %us limit", cfg.maxRunSec);
      addLog("SYS", "SAFETY_TIMEOUT", detail);
      return;
    }

    // Count a stop signal when debounced pressostat is HIGH (and we haven't already counted this segment)
    if (debouncedPressostat == HIGH && (now - segmentStartMs >= cfg.minHighMs)) {
      signalsConfirmed++;
      desligarBomba();

      if (signalsConfirmed >= cfg.signalsRequired) {
        unsigned long sec = totalFillRunMs / 1000;
        char detail[64];
        snprintf(detail, sizeof(detail), "Completed in %lus (%u/%u signals)",
                 sec, signalsConfirmed, cfg.signalsRequired);
        addLog("FILL", currentFillIsScheduled ? "SCHEDULED_FILL" : "MANUAL_FILL", detail);
        state = STATE_IDLE;
      } else {
        state = STATE_SETTLING;
        settleStartMs = now;
      }
    }
  } else if (state == STATE_SETTLING) {
    if (now - settleStartMs >= cfg.cooldownMs) {
      state = STATE_FILLING;
      ligarBomba();
    }
  }
}

void checkSchedule() {
  if (!scheduleEnabled || state != STATE_IDLE || scheduleCount == 0) return;

  struct tm ti;
  if (!getNtpTime(&ti)) return;

  long minuteKey = ((long)ti.tm_year * 525600L) + ((long)ti.tm_yday * 1440L) + ((long)ti.tm_hour * 60L) + ti.tm_min;
  if (minuteKey == lastTriggeredMinuteKey) return;

  for (size_t i = 0; i < scheduleCount; ++i) {
    if (scheduleSlots[i].hour == ti.tm_hour && scheduleSlots[i].minute == ti.tm_min) {
      lastTriggeredMinuteKey = minuteKey;
      startFillCycle(true);
      break;
    }
  }
}

void updateWifiWatchdog() {
  unsigned long now = millis();
  if (WiFi.status() == WL_CONNECTED) {
    lastWifiConnectedMs = now;
    ArduinoOTA.handle();
    return;
  }

  if (now - lastWifiReconnectAttemptMs >= 30000UL) {
    lastWifiReconnectAttemptMs = now;
    WiFi.reconnect();
  }

  if (now - lastWifiConnectedMs >= (unsigned long)cfg.wifiRebootMin * 60000UL) {
    char note[64];
    snprintf(note, sizeof(note), "Disconnected >%um, auto-rebooted", cfg.wifiRebootMin);
    prefs.begin("pump-ctrl", false);
    prefs.putString("rebootNote", note);
    prefs.end();
    delay(100);
    ESP.restart();
  }
}

// ---------------------------------------------------------------------------
// HTTP Web Server & REST API
// ---------------------------------------------------------------------------

String jsonEscape(const char *s) {
  String out;
  for (size_t i = 0; s[i] != '\0'; ++i) {
    if (s[i] == '"' || s[i] == '\\') out += '\\';
    out += s[i];
  }
  return out;
}

void handleRoot() {
  server.sendHeader("Content-Encoding", "gzip");
  server.send_P(200, "text/html", (const char *)UI_HTML_GZ, UI_HTML_GZ_LEN);
}

void handleStatus() {
  unsigned long now = millis();
  struct tm ti;
  bool ntpOk = getNtpTime(&ti);
  char clockBuf[16] = "--:--:--";
  if (ntpOk) {
    snprintf(clockBuf, sizeof(clockBuf), "%02d:%02d:%02d", ti.tm_hour, ti.tm_min, ti.tm_sec);
  }

  const char *stateStr = "IDLE";
  if (state == STATE_FILLING) stateStr = "FILLING";
  else if (state == STATE_SETTLING) stateStr = "SETTLING";
  else if (state == STATE_SAFETY_LOCK) stateStr = "SAFETY_LOCK";

  unsigned long runSec = 0;
  if (state == STATE_FILLING || state == STATE_SETTLING) {
    runSec = (totalFillRunMs + (bombaLigada ? (now - segmentStartMs) : 0)) / 1000;
  }
  unsigned long settleSec = (state == STATE_SETTLING) ? ((now - settleStartMs) / 1000) : 0;

  String json = "{";
  json += "\"state\":\"" + String(stateStr) + "\",";
  json += "\"pressostat\":\"" + String(debouncedPressostat == HIGH ? "HIGH" : "LOW") + "\",";
  json += "\"signalsConfirmed\":" + String(signalsConfirmed) + ",";
  json += "\"runSeconds\":" + String(runSec) + ",";
  json += "\"settleSeconds\":" + String(settleSec) + ",";
  json += "\"uptimeSeconds\":" + String(now / 1000) + ",";
  json += "\"wifiConnected\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false") + ",";
  json += "\"wifiDropSeconds\":" + String(WiFi.status() == WL_CONNECTED ? 0 : (now - lastWifiConnectedMs) / 1000) + ",";
  json += "\"rssi\":" + String(WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : -100) + ",";
  json += "\"resetReason\":\"" + String(resetReasonStr(esp_reset_reason())) + "\",";
  json += "\"ntpSynced\":" + String(ntpOk ? "true" : "false") + ",";
  json += "\"clock\":\"" + String(clockBuf) + "\",";
  json += "\"scheduleEnabled\":" + String(scheduleEnabled ? "true" : "false") + ",";

  json += "\"scheduleTimes\":[";
  for (size_t i = 0; i < scheduleCount; ++i) {
    if (i > 0) json += ",";
    char buf[8];
    snprintf(buf, sizeof(buf), "\"%02u:%02u\"", scheduleSlots[i].hour, scheduleSlots[i].minute);
    json += buf;
  }
  json += "],";

  json += "\"config\":{";
  json += "\"maxRunSec\":" + String(cfg.maxRunSec) + ",";
  json += "\"signalsRequired\":" + String(cfg.signalsRequired) + ",";
  json += "\"cooldownMs\":" + String(cfg.cooldownMs) + ",";
  json += "\"minLowMs\":" + String(cfg.minLowMs) + ",";
  json += "\"minHighMs\":" + String(cfg.minHighMs) + ",";
  json += "\"wifiRebootMin\":" + String(cfg.wifiRebootMin);
  json += "},";

  json += "\"logs\":[";
  for (size_t i = 0; i < logCount; ++i) {
    if (i > 0) json += ",";
    json += "{\"ts\":\"" + jsonEscape(logs[i].ts) + "\",";
    json += "\"cat\":\"" + jsonEscape(logs[i].cat) + "\",";
    json += "\"type\":\"" + jsonEscape(logs[i].type) + "\",";
    json += "\"detail\":\"" + jsonEscape(logs[i].detail) + "\"}";
  }
  json += "]}";

  server.send(200, "application/json", json);
}

void setupWebServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);

  server.on("/api/pump/start", HTTP_POST, []() {
    startFillCycle(false);
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/pump/stop", HTTP_POST, []() {
    stopFillManual();
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/pump/unlock", HTTP_POST, []() {
    if (state == STATE_SAFETY_LOCK) {
      state = STATE_IDLE;
      signalsConfirmed = 0;
      addLog("SYS", "BOOT", "Safety lock cleared via UI");
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/reboot", HTTP_POST, []() {
    server.send(200, "application/json", "{\"ok\":true}");
    delay(200);
    ESP.restart();
  });

  server.on("/api/schedule", HTTP_POST, []() {
    if (server.hasArg("enabled")) {
      scheduleEnabled = (server.arg("enabled") == "1");
    }
    if (server.hasArg("times")) {
      parseScheduleString(server.arg("times"));
    }
    saveScheduleToNvs();
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/config", HTTP_POST, []() {
    if (server.hasArg("maxRunSec")) cfg.maxRunSec = constrain(server.arg("maxRunSec").toInt(), 15, 600);
    if (server.hasArg("signalsRequired")) cfg.signalsRequired = constrain(server.arg("signalsRequired").toInt(), 1, 10);
    if (server.hasArg("cooldownMs")) cfg.cooldownMs = constrain(server.arg("cooldownMs").toInt(), 500, 60000);
    if (server.hasArg("minLowMs")) cfg.minLowMs = constrain(server.arg("minLowMs").toInt(), 100, 30000);
    if (server.hasArg("minHighMs")) cfg.minHighMs = constrain(server.arg("minHighMs").toInt(), 100, 30000);
    if (server.hasArg("wifiRebootMin")) cfg.wifiRebootMin = constrain(server.arg("wifiRebootMin").toInt(), 10, 1440);
    saveConfigToNvs();
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/logs/clear", HTTP_POST, []() {
    logCount = 0;
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.begin();
}

// ---------------------------------------------------------------------------
// Setup & Loop
// ---------------------------------------------------------------------------

void setup() {
  // Initialize pump pin LOW immediately before anything else
  pinMode(pinBomba, OUTPUT);
  digitalWrite(pinBomba, LOW);
  pinMode(pinPressostato, INPUT_PULLUP);
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);

  rawPressostat = digitalRead(pinPressostato);
  debouncedPressostat = rawPressostat;
  lastRawChangeMs = millis();

  loadConfig();

  char bootDetail[48];
  snprintf(bootDetail, sizeof(bootDetail), "Reset reason: %s", resetReasonStr(esp_reset_reason()));
  addLog("SYS", "BOOT", bootDetail);

  // Connect WiFi (non-blocking past 10s so pump controller works even offline)
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
    delay(100);
  }

  lastWifiConnectedMs = millis();

  if (WiFi.status() == WL_CONNECTED) {
    configTzTime(TZ_INFO, NTP_SERVER_1, NTP_SERVER_2);
    ArduinoOTA.setPassword(nullptr);
    ArduinoOTA.begin();
  }

  setupWebServer();

  // Hardware Task Watchdog (30s timeout)
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
  esp_task_wdt_config_t wdt_config = {
    .timeout_ms = 30000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  esp_task_wdt_init(&wdt_config);
  esp_task_wdt_add(NULL);
#else
  esp_task_wdt_init(30, true);
  esp_task_wdt_add(NULL);
#endif
}

void loop() {
  esp_task_wdt_reset();

  updateWifiWatchdog();
  server.handleClient();
  updatePressostat();
  checkSchedule();
  updateStateMachine();
}
