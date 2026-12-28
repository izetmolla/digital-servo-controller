#include <Arduino.h>
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <LittleFS.h>
#include <Servo.h>

namespace {

constexpr char kApSsid[] = "DRONE-ESP";
constexpr char kApPass[] = "drone1234";  // WPA2 needs at least 8 characters
const IPAddress kApIp(192, 168, 4, 1);

constexpr int kEscMinUs = 1000;  // 0 % throttle: the default for every motor
constexpr int kEscMaxUs = 2000;  // 100 % throttle
// Motors are cut if the UI stops sending requests for this long.
constexpr uint32_t kFailsafeMs = 1000;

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
bool armed = false;
const char *disarmReason = "boot";
uint32_t lastRequestMs = 0;
volatile bool clientDropped = false;

ESP8266WebServer server(80);
WiFiEventHandler stationDisconnectedHandler;

void writeChannel(size_t ch, int us) {
  throttleUs[ch] = constrain(us, kEscMinUs, kEscMaxUs);
  escs[ch].writeMicroseconds(throttleUs[ch]);
}

void disarm(const char *reason) {
  for (size_t ch = 0; ch < kNumChannels; ch++) writeChannel(ch, kEscMinUs);
  if (armed) Serial.printf("DISARMED (%s)\n", reason);
  armed = false;
  disarmReason = reason;
}

void sendState(int code = 200) {
  String json;
  json.reserve(400);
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
  json += F(",\"channels\":[");
  for (size_t ch = 0; ch < kNumChannels; ch++) {
    if (ch) json += ',';
    json += F("{\"label\":\"");
    json += kChannels[ch].label;
    json += F("\",\"gpio\":");
    json += kChannels[ch].gpio;
    json += F(",\"us\":");
    json += throttleUs[ch];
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

void handleArm() {
  lastRequestMs = millis();
  if (server.arg(F("on")) == F("1")) {
    for (size_t ch = 0; ch < kNumChannels; ch++) writeChannel(ch, kEscMinUs);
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

// /api/set?ch=<index|all>&us=<1000..2000>
void handleSet() {
  lastRequestMs = millis();
  if (!armed) return sendError(409, F("Disarmed: arm first"));
  if (!server.hasArg(F("ch")) || !server.hasArg(F("us"))) {
    return sendError(400, F("Expected ch and us"));
  }
  const int us = server.arg(F("us")).toInt();
  const String ch = server.arg(F("ch"));
  if (ch == F("all")) {
    for (size_t i = 0; i < kNumChannels; i++) writeChannel(i, us);
  } else {
    const long index = ch.toInt();
    if (index < 0 || index >= static_cast<long>(kNumChannels) ||
        (index == 0 && ch != F("0"))) {
      return sendError(400, F("Bad channel"));
    }
    writeChannel(index, us);
  }
  sendState();
}

void handleNotFound() {
  if (server.uri() == F("/")) {
    return sendError(500, F("UI missing: upload it with `pio run -t uploadfs`"));
  }
  if (server.uri().startsWith(F("/api/"))) return sendError(404, F("Not found"));
  server.sendHeader(F("Location"), String(F("http://")) + kApIp.toString() + '/');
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

  if (!LittleFS.begin()) Serial.println(F("LittleFS mount failed"));

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(kApIp, kApIp, IPAddress(255, 255, 255, 0));
  WiFi.softAP(kApSsid, kApPass);
  stationDisconnectedHandler = WiFi.onSoftAPModeStationDisconnected(
      [](const WiFiEventSoftAPModeStationDisconnected &) { clientDropped = true; });
  Serial.printf("Hotspot \"%s\" (password \"%s\") -> http://%s/\n", kApSsid, kApPass,
                WiFi.softAPIP().toString().c_str());

  server.on(F("/api/state"), handleState);
  server.on(F("/api/arm"), handleArm);
  server.on(F("/api/set"), handleSet);
  server.on(F("/api/stop"), handleStop);
  server.serveStatic("/", LittleFS, "/index.html");
  server.onNotFound(handleNotFound);
  server.begin();
}

void loop() {
  server.handleClient();

  if (clientDropped) {
    clientDropped = false;
    if (armed) disarm("client disconnected");
  }
  if (armed && millis() - lastRequestMs > kFailsafeMs) disarm("failsafe: no signal from UI");
}
