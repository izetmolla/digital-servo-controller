#include <Arduino.h>
#include <EEPROM.h>
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <Servo.h>

#include "web_assets.h"

namespace {

constexpr char kApSsid[] = "DRONE-ESP";
constexpr char kApPass[] = "drone1234";  // WPA2 needs at least 8 characters
const IPAddress kApIp(192, 168, 4, 1);

constexpr int kEscMinUs = 1000;  // 0 % throttle: the default for every motor
constexpr int kEscMaxUs = 2000;  // 100 % throttle
// Motors are cut if the UI stops sending requests for this long.
constexpr uint32_t kFailsafeMs = 1000;
// Short, slow spin of a single motor so the user can confirm it works.
constexpr int kTestUs = 1100;  // 10 %
constexpr uint32_t kTestMs = 1000;

struct Channel {
  const char *label;
  uint8_t gpio;
};

// D3 (GPIO0), D4 (GPIO2) and D8 (GPIO15) are boot-strapping pins and glitch at power-up,
// so they must never drive an ESC.
constexpr Channel kChannels[] = {
    {"D1", 5},
    {"D2", 4},
    {"D5", 14},
    {"D6", 12},
};
constexpr size_t kNumChannels = sizeof(kChannels) / sizeof(kChannels[0]);

Servo escs[kNumChannels];
int throttleUs[kNumChannels];
// Rotation is a stored label: standard SimonK ESCs only take a one-way throttle signal.
bool ccw[kNumChannels];
// Linked motors share one throttle: setting any of them sets all of them.
bool linked[kNumChannels];

constexpr uint32_t kConfigMagic = 0x44524E31;  // "DRN1"
struct Config {
  uint32_t magic;
  uint8_t ccw[kNumChannels];
};
bool armed = false;
// Opt-in: keep motors running without the UI. Cleared on every disarm.
bool keepRunning = false;
int testCh = -1;
uint32_t testStartMs = 0;
uint32_t testsDone = 0;
int lastTested = -1;
const char *disarmReason = "boot";
uint32_t lastRequestMs = 0;
volatile bool clientDropped = false;

ESP8266WebServer server(80);
WiFiEventHandler stationDisconnectedHandler;

void writeChannel(size_t ch, int us) {
  throttleUs[ch] = constrain(us, kEscMinUs, kEscMaxUs);
  escs[ch].writeMicroseconds(throttleUs[ch]);
}

struct WifiConfig {
  uint32_t magic;
  char ssid[33];
  char pass[65];
  uint8_t useStatic;
  uint8_t ip[4];
  uint8_t gateway[4];
  uint8_t subnet[4];
  uint8_t dns[4];
};
constexpr uint32_t kWifiMagic = 0x57494631;  // "WIF1"
constexpr int kWifiOffset = 16;
static_assert(sizeof(Config) <= kWifiOffset, "Config overlaps WifiConfig");

void loadConfig() {
  EEPROM.begin(kWifiOffset + sizeof(WifiConfig));
  Config cfg;
  EEPROM.get(0, cfg);
  const bool valid = cfg.magic == kConfigMagic;
  for (size_t ch = 0; ch < kNumChannels; ch++) ccw[ch] = valid && cfg.ccw[ch] == 1;
}

bool saveConfig() {
  Config cfg;
  cfg.magic = kConfigMagic;
  for (size_t ch = 0; ch < kNumChannels; ch++) cfg.ccw[ch] = ccw[ch] ? 1 : 0;
  EEPROM.put(0, cfg);
  return EEPROM.commit();
}

void disarm(const char *reason) {
  for (size_t ch = 0; ch < kNumChannels; ch++) writeChannel(ch, kEscMinUs);
  testCh = -1;
  keepRunning = false;
  if (armed) Serial.printf("DISARMED (%s)\n", reason);
  armed = false;
  disarmReason = reason;
}

void sendState(int code = 200) {
  String json;
  json.reserve(600);
  json += F("{\"armed\":");
  json += armed ? F("true") : F("false");
  json += F(",\"reason\":\"");
  json += disarmReason;
  json += F("\",\"minUs\":");
  json += kEscMinUs;
  json += F(",\"maxUs\":");
  json += kEscMaxUs;
  json += F(",\"failsafeMs\":");
  json += kFailsafeMs;
  json += F(",\"clients\":");
  json += WiFi.softAPgetStationNum();
  json += F(",\"lan\":");
  json += WiFi.status() == WL_CONNECTED ? F("true") : F("false");
  json += F(",\"keepRunning\":");
  json += keepRunning ? F("true") : F("false");
  json += F(",\"testing\":");
  json += testCh;
  json += F(",\"testsDone\":");
  json += testsDone;
  json += F(",\"lastTested\":");
  json += lastTested;
  json += F(",\"channels\":[");
  for (size_t ch = 0; ch < kNumChannels; ch++) {
    if (ch) json += ',';
    json += F("{\"label\":\"");
    json += kChannels[ch].label;
    json += F("\",\"gpio\":");
    json += kChannels[ch].gpio;
    json += F(",\"us\":");
    json += throttleUs[ch];
    json += F(",\"ccw\":");
    json += ccw[ch] ? F("true") : F("false");
    json += F(",\"linked\":");
    json += linked[ch] ? F("true") : F("false");
    json += '}';
  }
  json += F("]}");
  server.sendHeader(F("Cache-Control"), F("no-store"));
  server.send(code, F("application/json"), json);
}

void sendError(int code, const String &message) {
  server.sendHeader(F("Cache-Control"), F("no-store"));
  server.send(code, F("text/plain"), message);
}

void handleState() {
  lastRequestMs = millis();
  sendState();
}

bool wifiBusy();

void handleArm() {
  lastRequestMs = millis();
  if (server.arg(F("on")) == F("1")) {
    if (wifiBusy()) return sendError(409, F("Wait for Wi-Fi setup to finish"));
    for (size_t ch = 0; ch < kNumChannels; ch++) writeChannel(ch, kEscMinUs);
    testCh = -1;
    keepRunning = false;
    armed = true;
    disarmReason = "";
    Serial.println(F("ARMED"));
  } else {
    disarm("user");
  }
  sendState();
}

void handleStop() {
  lastRequestMs = millis();
  disarm("stop button");
  sendState();
}

int parseChannel(const String &ch) {
  const long index = ch.toInt();
  if (index < 0 || index >= static_cast<long>(kNumChannels) || (index == 0 && ch != F("0"))) {
    return -1;
  }
  return index;
}

// /api/set?ch=<index|all>&us=<1000..2000>
void handleSet() {
  lastRequestMs = millis();
  if (!armed) return sendError(409, F("Disarmed: arm first"));
  if (testCh >= 0) return sendError(409, F("Wait for the motor test to finish"));
  if (!server.hasArg(F("ch")) || !server.hasArg(F("us"))) {
    return sendError(400, F("Expected ch and us"));
  }
  const int us = server.arg(F("us")).toInt();
  const String ch = server.arg(F("ch"));
  if (ch == F("all")) {
    for (size_t i = 0; i < kNumChannels; i++) writeChannel(i, us);
  } else {
    const int index = parseChannel(ch);
    if (index < 0) return sendError(400, F("Bad channel"));
    if (linked[index]) {
      for (size_t i = 0; i < kNumChannels; i++) {
        if (linked[i]) writeChannel(i, us);
      }
    } else {
      writeChannel(index, us);
    }
  }
  sendState();
}

// /api/keep?on=<0|1>
void handleKeep() {
  lastRequestMs = millis();
  if (!armed) return sendError(409, F("Disarmed: arm first"));
  keepRunning = server.arg(F("on")) == F("1");
  Serial.printf("Keep running: %s\n", keepRunning ? "on" : "off");
  sendState();
}

// /api/test?ch=<index>
void handleTest() {
  lastRequestMs = millis();
  if (!armed) return sendError(409, F("Disarmed: arm first"));
  if (testCh >= 0) return sendError(409, F("A motor test is already running"));
  const int index = parseChannel(server.arg(F("ch")));
  if (index < 0) return sendError(400, F("Bad channel"));
  for (size_t i = 0; i < kNumChannels; i++) {
    if (throttleUs[i] != kEscMinUs) return sendError(409, F("Set all motors to 0 % before testing"));
  }
  testCh = index;
  testStartMs = millis();
  writeChannel(index, kTestUs);
  Serial.printf("Testing motor %d\n", index + 1);
  sendState();
}

// /api/rotation?ch=<index>&dir=<cw|ccw>
void handleRotation() {
  lastRequestMs = millis();
  // Flash writes stall the CPU, so only save while the motors are off.
  if (armed) return sendError(409, F("Disarm before changing rotation"));
  const int index = parseChannel(server.arg(F("ch")));
  if (index < 0) return sendError(400, F("Bad channel"));
  const String dir = server.arg(F("dir"));
  if (dir != F("cw") && dir != F("ccw")) return sendError(400, F("Expected dir=cw or dir=ccw"));
  const bool previous = ccw[index];
  ccw[index] = dir == F("ccw");
  if (!saveConfig()) {
    ccw[index] = previous;
    return sendError(500, F("Could not save rotation"));
  }
  Serial.printf("Motor %d rotation: %s\n", index + 1, ccw[index] ? "CCW" : "CW");
  sendState();
}

// /api/link?ch=<index>&on=<0|1>
void handleLink() {
  lastRequestMs = millis();
  const int index = parseChannel(server.arg(F("ch")));
  if (index < 0) return sendError(400, F("Bad channel"));
  linked[index] = server.arg(F("on")) == F("1");
  sendState();
}

// ---------- Home Wi-Fi (station) ----------

constexpr uint32_t kConnectTimeoutMs = 20000;
constexpr uint32_t kRetryMs = 30000;
constexpr size_t kMaxScanResults = 20;

enum class StaState { Off, Connecting, Connected, Retrying };

WifiConfig savedWifi;
WifiConfig activeWifi;
WifiConfig trialWifi;
StaState staState = StaState::Off;
uint32_t staSinceMs = 0;
bool trial = false;
bool applyPending = false;
uint32_t applyAtMs = 0;
uint32_t attemptId = 0;
const char *attemptResult = "";  // "", "pending", "ok", "failed"
const char *attemptError = "";
volatile uint8_t lastStaReason = 0;
WiFiEventHandler staDisconnectedHandler;

bool scanning = false;
bool resumeAfterScan = false;
String scanJson = "[]";
uint32_t scanDoneMs = 0;
bool scanned = false;

void appendJsonString(String &json, const char *text) {
  json += '"';
  for (const char *p = text; *p; p++) {
    const uint8_t c = static_cast<uint8_t>(*p);
    if (c == '"' || c == '\\') {
      json += '\\';
      json += static_cast<char>(c);
    } else if (c < 0x20) {
      char buf[7];
      snprintf(buf, sizeof(buf), "\\u%04x", c);
      json += buf;
    } else {
      json += static_cast<char>(c);
    }
  }
  json += '"';
}

void appendKey(String &json, const char *key, const String &value) {
  json += ",\"";
  json += key;
  json += "\":";
  appendJsonString(json, value.c_str());
}

IPAddress toIp(const uint8_t *b) { return IPAddress(b[0], b[1], b[2], b[3]); }

uint32_t ipNum(const uint8_t *b) {
  return (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
}

bool hasSavedWifi() { return savedWifi.magic == kWifiMagic && savedWifi.ssid[0]; }

void loadWifi() {
  EEPROM.get(kWifiOffset, savedWifi);
  savedWifi.ssid[sizeof(savedWifi.ssid) - 1] = 0;
  savedWifi.pass[sizeof(savedWifi.pass) - 1] = 0;
  if (!hasSavedWifi()) memset(&savedWifi, 0, sizeof(savedWifi));
}

bool storeWifi(const WifiConfig &cfg) {
  EEPROM.put(kWifiOffset, cfg);
  if (!EEPROM.commit()) return false;
  savedWifi = cfg;
  return true;
}

void stopStation(StaState next) {
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, true);
  staState = next;
  staSinceMs = millis();
}

void startStation(const WifiConfig &cfg) {
  activeWifi = cfg;
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, true);
  lastStaReason = 0;
  if (cfg.useStatic) {
    WiFi.config(toIp(cfg.ip), toIp(cfg.gateway), toIp(cfg.subnet), toIp(cfg.dns));
  } else {
    const IPAddress none(0, 0, 0, 0);
    WiFi.config(none, none, none);
  }
  WiFi.setAutoReconnect(true);
  WiFi.begin(cfg.ssid, cfg.pass[0] ? cfg.pass : nullptr);
  staState = StaState::Connecting;
  staSinceMs = millis();
  Serial.printf("Wi-Fi: connecting to \"%s\"\n", cfg.ssid);
}

const char *connectError() {
  const wl_status_t st = WiFi.status();
  if (st == WL_NO_SSID_AVAIL || lastStaReason == WIFI_DISCONNECT_REASON_NO_AP_FOUND) {
    return "Network not found. The ESP only supports 2.4 GHz Wi-Fi.";
  }
  if (st == WL_WRONG_PASSWORD || lastStaReason == WIFI_DISCONNECT_REASON_AUTH_FAIL ||
      lastStaReason == WIFI_DISCONNECT_REASON_4WAY_HANDSHAKE_TIMEOUT ||
      lastStaReason == WIFI_DISCONNECT_REASON_HANDSHAKE_TIMEOUT ||
      lastStaReason == WIFI_DISCONNECT_REASON_AUTH_EXPIRE) {
    return "Wrong password or authentication failed.";
  }
  return "Could not connect to this network.";
}

void restoreSavedWifi() {
  if (hasSavedWifi()) {
    startStation(savedWifi);
  } else {
    stopStation(StaState::Off);
  }
}

const char *securityName(uint8_t enc) {
  switch (enc) {
    case ENC_TYPE_NONE: return "Open";
    case ENC_TYPE_WEP: return "WEP";
    case ENC_TYPE_TKIP: return "WPA";
    case ENC_TYPE_CCMP: return "WPA2";
    default: return "WPA/WPA2";
  }
}

void collectScan(int count) {
  uint8_t picked[kMaxScanResults];
  size_t n = 0;
  // Strongest first, one entry per SSID.
  bool used[128] = {false};
  if (count > 127) count = 127;
  while (n < kMaxScanResults) {
    int best = -1;
    for (int i = 0; i < count; i++) {
      if (used[i]) continue;
      if (best < 0 || WiFi.RSSI(i) > WiFi.RSSI(best)) best = i;
    }
    if (best < 0) break;
    used[best] = true;
    const String ssid = WiFi.SSID(best);
    if (!ssid.length() || ssid == kApSsid) continue;
    bool dup = false;
    for (size_t k = 0; k < n; k++) {
      if (WiFi.SSID(picked[k]) == ssid) dup = true;
    }
    if (!dup) picked[n++] = best;
  }
  String json;
  json.reserve(n * 80 + 4);
  json += '[';
  for (size_t k = 0; k < n; k++) {
    const uint8_t i = picked[k];
    if (k) json += ',';
    json += F("{\"ssid\":");
    appendJsonString(json, WiFi.SSID(i).c_str());
    json += F(",\"rssi\":");
    json += WiFi.RSSI(i);
    json += F(",\"channel\":");
    json += WiFi.channel(i);
    json += F(",\"secure\":");
    json += WiFi.encryptionType(i) == ENC_TYPE_NONE ? F("false") : F("true");
    appendKey(json, "security", securityName(WiFi.encryptionType(i)));
    json += '}';
  }
  json += ']';
  scanJson = json;
  scanned = true;
  scanDoneMs = millis();
  WiFi.scanDelete();
}

void updateWifi() {
  const uint32_t now = millis();

  if (scanning) {
    const int8_t result = WiFi.scanComplete();
    if (result == WIFI_SCAN_RUNNING) return;
    scanning = false;
    if (result >= 0) collectScan(result);
    if (resumeAfterScan) {
      resumeAfterScan = false;
      restoreSavedWifi();
    }
  }

  if (applyPending) {
    if (static_cast<int32_t>(now - applyAtMs) < 0) return;
    applyPending = false;
    trial = true;
    startStation(trialWifi);
    return;
  }

  switch (staState) {
    case StaState::Off:
      break;
    case StaState::Connecting: {
      const wl_status_t st = WiFi.status();
      const uint32_t elapsed = now - staSinceMs;
      if (st == WL_CONNECTED && elapsed > 500) {
        staState = StaState::Connected;
        staSinceMs = now;
        Serial.printf("Wi-Fi: connected to \"%s\" -> http://%s/\n", activeWifi.ssid,
                      WiFi.localIP().toString().c_str());
        if (trial) {
          trial = false;
          if (storeWifi(activeWifi)) {
            attemptResult = "ok";
          } else {
            attemptResult = "failed";
            attemptError = "Connected, but the settings could not be saved.";
          }
        }
        break;
      }
      const bool hardFail = elapsed > 6000 && (st == WL_WRONG_PASSWORD || st == WL_NO_SSID_AVAIL);
      if (hardFail || elapsed > kConnectTimeoutMs) {
        const char *error = connectError();
        Serial.printf("Wi-Fi: %s\n", error);
        if (trial) {
          trial = false;
          attemptResult = "failed";
          attemptError = error;
          restoreSavedWifi();
        } else {
          stopStation(StaState::Retrying);
        }
      }
      break;
    }
    case StaState::Connected:
      if (WiFi.status() != WL_CONNECTED) {
        if (armed && !keepRunning) disarm("Wi-Fi connection lost");
        staState = StaState::Connecting;
        staSinceMs = now;
      }
      break;
    case StaState::Retrying:
      // Reconnect attempts briefly disturb the hotspot, so wait while motors run.
      if (!armed && now - staSinceMs > kRetryMs) restoreSavedWifi();
      break;
  }
}

bool wifiBusy() { return scanning || trial || applyPending; }

void sendWifi() {
  String json;
  json.reserve(700);
  json += F("{\"armed\":");
  json += armed ? F("true") : F("false");
  const char *state = "off";
  if (applyPending || staState == StaState::Connecting) state = "connecting";
  else if (staState == StaState::Connected) state = "connected";
  else if (staState == StaState::Retrying) state = "retrying";
  appendKey(json, "state", state);
  appendKey(json, "ssid", applyPending ? trialWifi.ssid : (staState == StaState::Off ? "" : activeWifi.ssid));
  const bool up = staState == StaState::Connected && !applyPending;
  appendKey(json, "ip", up ? WiFi.localIP().toString() : String());
  appendKey(json, "gateway", up ? WiFi.gatewayIP().toString() : String());
  appendKey(json, "subnet", up ? WiFi.subnetMask().toString() : String());
  appendKey(json, "dns", up ? WiFi.dnsIP().toString() : String());
  json += F(",\"rssi\":");
  json += up ? WiFi.RSSI() : 0;
  json += F(",\"channel\":");
  json += up ? WiFi.channel() : 0;
  appendKey(json, "mac", WiFi.macAddress());
  appendKey(json, "apSsid", kApSsid);
  appendKey(json, "apIp", kApIp.toString());
  json += F(",\"attempt\":");
  json += attemptId;
  appendKey(json, "result", attemptResult);
  appendKey(json, "error", attemptError);
  json += F(",\"saved\":");
  if (hasSavedWifi()) {
    json += F("{\"ssid\":");
    appendJsonString(json, savedWifi.ssid);
    json += F(",\"hasPassword\":");
    json += savedWifi.pass[0] ? F("true") : F("false");
    json += F(",\"static\":");
    json += savedWifi.useStatic ? F("true") : F("false");
    if (savedWifi.useStatic) {
      appendKey(json, "ip", toIp(savedWifi.ip).toString());
      appendKey(json, "gateway", toIp(savedWifi.gateway).toString());
      appendKey(json, "subnet", toIp(savedWifi.subnet).toString());
      appendKey(json, "dns", toIp(savedWifi.dns).toString());
    }
    json += '}';
  } else {
    json += F("null");
  }
  json += '}';
  server.sendHeader(F("Cache-Control"), F("no-store"));
  server.send(200, F("application/json"), json);
}

void handleScan() {
  if (server.method() == HTTP_POST && !scanning) {
    if (armed) return sendError(409, F("Disarm the motors before scanning"));
    if (trial || applyPending) return sendError(409, F("Wait for the current connection attempt"));
    if (staState == StaState::Connecting) {
      stopStation(StaState::Retrying);
      resumeAfterScan = true;
    }
    if (WiFi.scanNetworks(true) == WIFI_SCAN_FAILED) {
      if (resumeAfterScan) {
        resumeAfterScan = false;
        restoreSavedWifi();
      }
      return sendError(503, F("Scan failed, try again"));
    }
    scanning = true;
  }
  String json;
  json.reserve(scanJson.length() + 80);
  json += F("{\"scanning\":");
  json += scanning ? F("true") : F("false");
  json += F(",\"ageMs\":");
  json += scanned ? static_cast<long>(millis() - scanDoneMs) : -1L;
  json += F(",\"networks\":");
  json += scanJson;
  json += '}';
  server.sendHeader(F("Cache-Control"), F("no-store"));
  server.send(200, F("application/json"), json);
}

bool parseIpArg(const char *name, uint8_t *out) {
  const String v = server.arg(name);
  IPAddress ip;
  if (!v.length() || !ip.fromString(v) || !ip.isV4()) return false;
  for (int i = 0; i < 4; i++) out[i] = ip[i];
  return true;
}

const char *validateStatic(const WifiConfig &c) {
  const uint32_t ip = ipNum(c.ip), gw = ipNum(c.gateway), mask = ipNum(c.subnet);
  const uint32_t host = ~mask;
  if (c.subnet[0] != 255 || (host & (host + 1)) != 0 || host < 3) return "Invalid subnet mask";
  if ((ip & mask) != (gw & mask)) return "IP address and gateway must be on the same subnet";
  if (ip == gw) return "IP address must differ from the gateway";
  if ((ip & host) == 0 || (ip & host) == host) return "IP address cannot be the network or broadcast address";
  if ((gw & host) == 0 || (gw & host) == host) return "Invalid gateway address";
  const uint32_t ap = 0xC0A80401;  // 192.168.4.1
  const uint32_t apMask = 0xFFFFFF00;
  if ((ip & mask) == (ap & mask) || (ip & apMask) == (ap & apMask)) {
    return "This range overlaps the DRONE-ESP hotspot (192.168.4.x)";
  }
  return nullptr;
}

bool validPassword(const String &p) {
  if (!p.length()) return true;
  if (p.length() >= 8 && p.length() <= 63) return true;
  if (p.length() != 64) return false;
  for (size_t i = 0; i < p.length(); i++) {
    if (!isxdigit(static_cast<unsigned char>(p[i]))) return false;
  }
  return true;
}

void handleWifiConnect() {
  if (armed) return sendError(409, F("Disarm the motors before changing Wi-Fi"));
  if (scanning) return sendError(409, F("Wait for the scan to finish"));
  if (trial || applyPending) return sendError(409, F("A connection attempt is already running"));

  const String ssid = server.arg(F("ssid"));
  if (!ssid.length() || ssid.length() > 32) return sendError(400, F("Network name must be 1-32 bytes"));
  String pass = server.arg(F("password"));
  if (server.arg(F("keepPassword")) == F("1") && hasSavedWifi() && ssid == savedWifi.ssid) {
    pass = savedWifi.pass;
  }
  if (!validPassword(pass)) return sendError(400, F("Password must be 8-63 characters"));

  WifiConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.magic = kWifiMagic;
  strlcpy(cfg.ssid, ssid.c_str(), sizeof(cfg.ssid));
  strlcpy(cfg.pass, pass.c_str(), sizeof(cfg.pass));
  if (server.arg(F("static")) == F("1")) {
    cfg.useStatic = 1;
    if (!parseIpArg("ip", cfg.ip)) return sendError(400, F("Invalid IP address"));
    if (!parseIpArg("gateway", cfg.gateway)) return sendError(400, F("Invalid gateway"));
    if (!parseIpArg("subnet", cfg.subnet)) return sendError(400, F("Invalid subnet mask"));
    if (server.arg(F("dns")).length()) {
      if (!parseIpArg("dns", cfg.dns)) return sendError(400, F("Invalid DNS address"));
    } else {
      memcpy(cfg.dns, cfg.gateway, 4);
    }
    const char *error = validateStatic(cfg);
    if (error) return sendError(400, error);
  }

  trialWifi = cfg;
  attemptId++;
  attemptResult = "pending";
  attemptError = "";
  // Let this response reach the browser before the link changes.
  applyPending = true;
  applyAtMs = millis() + 400;
  sendWifi();
}

void handleWifiForget() {
  if (armed) return sendError(409, F("Disarm the motors before changing Wi-Fi"));
  if (trial || applyPending) return sendError(409, F("Wait for the current connection attempt"));
  WifiConfig empty;
  memset(&empty, 0, sizeof(empty));
  if (!storeWifi(empty)) return sendError(500, F("Could not clear Wi-Fi settings"));
  resumeAfterScan = false;
  attemptResult = "";
  attemptError = "";
  staState = StaState::Off;
  sendWifi();
  stopStation(StaState::Off);
}

void sendPage(const uint8_t *page, size_t size) {
  server.sendHeader(F("Content-Encoding"), F("gzip"));
  server.sendHeader(F("Cache-Control"), F("no-cache"));
  server.send(200, "text/html; charset=utf-8", page, size);
}

void handleNotFound() {
  if (server.uri().startsWith(F("/api/"))) return sendError(404, F("Not found"));
  server.sendHeader(F("Location"), String(F("http://")) + server.client().localIP().toString() + '/');
  server.send(302);
}

}  // namespace

void setup() {
  // Attach ESCs at minimum throttle before anything else; attach() defaults to 1500 us otherwise.
  for (size_t ch = 0; ch < kNumChannels; ch++) {
    throttleUs[ch] = kEscMinUs;
    escs[ch].attach(kChannels[ch].gpio, kEscMinUs, kEscMaxUs, kEscMinUs);
  }

  Serial.begin(115200);
  Serial.println();
  Serial.printf("Drone ESP8266 booted. Chip ID: %08X\n", ESP.getChipId());

  loadConfig();
  loadWifi();

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.hostname("drone-esp");
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, true);
  WiFi.softAPConfig(kApIp, kApIp, IPAddress(255, 255, 255, 0));
  WiFi.softAP(kApSsid, kApPass);
  stationDisconnectedHandler = WiFi.onSoftAPModeStationDisconnected(
      [](const WiFiEventSoftAPModeStationDisconnected &) { clientDropped = true; });
  Serial.printf("Hotspot \"%s\" (password \"%s\") -> http://%s/\n", kApSsid, kApPass,
                WiFi.softAPIP().toString().c_str());

  staDisconnectedHandler = WiFi.onStationModeDisconnected(
      [](const WiFiEventStationModeDisconnected &e) {
        if (e.reason != WIFI_DISCONNECT_REASON_ASSOC_LEAVE) lastStaReason = e.reason;
      });
  restoreSavedWifi();

  server.on(F("/api/state"), handleState);
  server.on(F("/api/arm"), handleArm);
  server.on(F("/api/set"), handleSet);
  server.on(F("/api/stop"), handleStop);
  server.on(F("/api/rotation"), handleRotation);
  server.on(F("/api/link"), handleLink);
  server.on(F("/api/test"), handleTest);
  server.on(F("/api/keep"), handleKeep);
  server.on(F("/api/wifi"), HTTP_GET, sendWifi);
  server.on(F("/api/wifi/scan"), handleScan);
  server.on(F("/api/wifi/connect"), HTTP_POST, handleWifiConnect);
  server.on(F("/api/wifi/forget"), HTTP_POST, handleWifiForget);
  server.on(F("/"), []() { sendPage(kIndexPage, sizeof(kIndexPage)); });
  server.on(F("/wifi"), []() { sendPage(kWifiPage, sizeof(kWifiPage)); });
  server.onNotFound(handleNotFound);
  server.begin();
}

void loop() {
  server.handleClient();
  updateWifi();

  if (clientDropped) {
    clientDropped = false;
    if (armed && !keepRunning) disarm("client disconnected");
  }
  if (armed && !keepRunning && millis() - lastRequestMs > kFailsafeMs) disarm("failsafe: no signal from UI");
  if (testCh >= 0 && millis() - testStartMs >= kTestMs) {
    writeChannel(testCh, kEscMinUs);
    lastTested = testCh;
    testsDone++;
    testCh = -1;
  }
}
