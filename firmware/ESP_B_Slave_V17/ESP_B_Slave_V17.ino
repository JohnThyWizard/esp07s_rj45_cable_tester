/*
 * =====================================================
 * ESP-07S RJ45 CABLE TESTER — ESP B / SLAVE
 * V17_WIFI_HTTP_ROBUST — NO ESP-NOW
 *
 * Network model:
 *   - ESP B connects to your home Wi-Fi as STA.
 *   - ESP B also keeps its own config/update AP alive.
 *   - ESP A controls ESP B through HTTP API over your LAN.
 *
 * ESP B AP:
 *   SSID: ETH_TESTER_B
 *   PASS: 12345678
 *   IP:   192.168.5.1
 *
 * ESP B update:
 *   /update
 *   user: admin
 *   pass: rj45ota
 *
 * Pin layout V14 / no GPIO16:
 *   Wire 1 -> GPIO4
 *   Wire 2 -> GPIO5
 *   Wire 3 -> GPIO12
 *   Wire 4 -> GPIO13
 *   Wire 5 -> GPIO14
 *   Wire 6 -> GPIO3 / RXD0
 *   Wire 7 -> GPIO0
 *   Wire 8 -> GPIO2
 * =====================================================
 */

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <WiFiUdp.h>
#include <EEPROM.h>

// ---------------- Version ----------------
const char* FW_VERSION = "B_V17_WIFI_HTTP_ROBUST";

// ---------------- AP / Update ----------------
const char* AP_SSID = "ETH_TESTER_B";
const char* AP_PASS = "12345678";
const char* UPDATE_USER = "admin";
const char* UPDATE_PASS = "rj45ota";
IPAddress AP_IP(192, 168, 5, 1);
IPAddress AP_GW(192, 168, 5, 1);
IPAddress AP_MASK(255, 255, 255, 0);

// ---------------- Discovery ----------------
const uint16_t DISCOVERY_PORT = 4210;
WiFiUDP udp;
unsigned long lastBeaconMs = 0;

// ---------------- Web ----------------
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer httpUpdater;

// ---------------- Pins ----------------
const uint8_t WIRE_COUNT = 8;
const uint8_t PINS_B[WIRE_COUNT] = {4, 5, 12, 13, 14, 3, 0, 2};
const uint8_t ALL_MASK = 0xFF;

// ---------------- Probe tuning ----------------
const uint8_t READ_SAMPLES = 5;
const uint8_t LOW_REQUIRED = 4;
const uint16_t PROBE_SETTLE_MS = 8;

// ---------------- Settings ----------------
#define EEPROM_SIZE 512
#define SETTINGS_MAGIC 0xB14B14C1UL
struct Settings {
  uint32_t magic;
  char ssid[33];
  char pass[65];
};
Settings cfg;

void safeCopy(char* dst, size_t n, const String& s) {
  if (n == 0) return;
  size_t len = s.length();
  if (len >= n) len = n - 1;
  memcpy(dst, s.c_str(), len);
  dst[len] = 0;
}

String htmlEscape(const String& in) {
  String s;
  s.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '&') s += F("&amp;");
    else if (c == '<') s += F("&lt;");
    else if (c == '>') s += F("&gt;");
    else if (c == '"') s += F("&quot;");
    else s += c;
  }
  return s;
}

void loadSettings() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(0, cfg);
  if (cfg.magic != SETTINGS_MAGIC) {
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic = SETTINGS_MAGIC;
    EEPROM.put(0, cfg);
    EEPROM.commit();
  }
}

void saveSettings() {
  cfg.magic = SETTINGS_MAGIC;
  EEPROM.put(0, cfg);
  EEPROM.commit();
}

void releaseAllPins() {
  for (uint8_t i = 0; i < WIRE_COUNT; i++) pinMode(PINS_B[i], INPUT);
}

void applyMode(uint8_t driveMask, uint8_t pullMask) {
  releaseAllPins();
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    uint8_t bit = (1 << i);
    if (driveMask & bit) {
      pinMode(PINS_B[i], OUTPUT);
      digitalWrite(PINS_B[i], LOW);
    } else if (pullMask & bit) {
      pinMode(PINS_B[i], INPUT_PULLUP);
    } else {
      pinMode(PINS_B[i], INPUT);
    }
  }
}

uint8_t stableRead() {
  uint8_t lowCounts[WIRE_COUNT];
  memset(lowCounts, 0, sizeof(lowCounts));
  for (uint8_t s = 0; s < READ_SAMPLES; s++) {
    delay(1);
    for (uint8_t i = 0; i < WIRE_COUNT; i++) {
      if (digitalRead(PINS_B[i]) == LOW) lowCounts[i]++;
    }
  }
  uint8_t bm = 0;
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    if (lowCounts[i] >= LOW_REQUIRED) bm |= (1 << i);
  }
  return bm;
}

void connectHomeWiFi() {
  if (strlen(cfg.ssid) == 0) return;
  WiFi.begin(cfg.ssid, cfg.pass);
  Serial.print(F("Connecting STA to "));
  Serial.println(cfg.ssid);
}

String wifiStatusText() {
  if (WiFi.status() == WL_CONNECTED) {
    return "connected: " + WiFi.localIP().toString() + " RSSI " + String(WiFi.RSSI()) + " dBm";
  }
  return "not connected";
}

String pageHeader(const String& title) {
  String s;
  s += F("<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>");
  s += F("<title>"); s += title; s += F("</title>");
  s += F("<style>body{font-family:system-ui,Arial;margin:18px;background:#111;color:#eee}a,button{font-size:16px}.card{background:#1d1d1d;border:1px solid #333;border-radius:14px;padding:14px;margin:12px 0}.btn{display:inline-block;background:#eee;color:#111;padding:10px 14px;border-radius:10px;text-decoration:none;margin:4px;border:0}.small{color:#aaa;font-size:13px}input{box-sizing:border-box}</style>");
  s += F("</head><body>");
  return s;
}

void sendBeacon() {
  if (millis() - lastBeaconMs < 2000UL) return;
  lastBeaconMs = millis();
  if (WiFi.status() != WL_CONNECTED) return;
  String msg = "ETH_TESTER_B," + String(FW_VERSION) + "," + WiFi.localIP().toString();
  IPAddress ip = WiFi.localIP();
  IPAddress mask = WiFi.subnetMask();
  IPAddress directed(ip[0] | (uint8_t)~mask[0], ip[1] | (uint8_t)~mask[1], ip[2] | (uint8_t)~mask[2], ip[3] | (uint8_t)~mask[3]);
  udp.beginPacket(IPAddress(255, 255, 255, 255), DISCOVERY_PORT);
  udp.write((const uint8_t*)msg.c_str(), msg.length());
  udp.endPacket();
  delay(2);
  udp.beginPacket(directed, DISCOVERY_PORT);
  udp.write((const uint8_t*)msg.c_str(), msg.length());
  udp.endPacket();
}

void handleRoot() {
  String s = pageHeader("ESP B V17");
  s += F("<h1>ESP B</h1><div class='small'>RJ45 Cable Tester / Wi-Fi HTTP slave / No ESP-NOW</div>");
  s += F("<div class='card'><b>Version:</b> "); s += FW_VERSION;
  s += F("<br><b>AP:</b> ETH_TESTER_B @ 192.168.5.1");
  s += F("<br><b>STA:</b> "); s += htmlEscape(wifiStatusText());
  s += F("<br><b>MAC:</b> "); s += WiFi.macAddress();
  s += F("</div>");
  s += F("<p><a class='btn' href='/config'>Wi-Fi config</a><a class='btn' href='/update'>Firmware update B</a><a class='btn' href='/api/info'>API info</a></p>");
  s += F("<div class='card small'>ESP A controls this unit through HTTP endpoints such as /api/probe. Keep this AP for recovery/config even if home Wi-Fi is wrong.</div>");
  s += F("</body></html>");
  server.send(200, "text/html", s);
}

void handleConfig() {
  String s = pageHeader("ESP B Config");
  s += F("<h1>ESP B Wi-Fi config</h1>");
  s += F("<div class='card'>STA: "); s += htmlEscape(wifiStatusText()); s += F("</div>");
  s += F("<form method='POST' action='/save' class='card'>");
  s += F("<label>Home Wi-Fi SSID<br><input name='ssid' style='width:100%;font-size:18px' value='"); s += htmlEscape(cfg.ssid); s += F("'></label><br><br>");
  s += F("<label>Home Wi-Fi password<br><input name='pass' type='password' style='width:100%;font-size:18px' value='"); s += htmlEscape(cfg.pass); s += F("'></label><br><br>");
  s += F("<button class='btn' type='submit'>Save and reboot</button><a class='btn' href='/'>Back</a></form>");
  s += F("</body></html>");
  server.send(200, "text/html", s);
}

void handleSave() {
  safeCopy(cfg.ssid, sizeof(cfg.ssid), server.arg("ssid"));
  safeCopy(cfg.pass, sizeof(cfg.pass), server.arg("pass"));
  saveSettings();
  server.send(200, "text/html", "<html><body><h2>Saved. Rebooting...</h2></body></html>");
  delay(400);
  ESP.restart();
}

void sendPlainClose(const String& body) {
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Connection", "close");
  server.send(200, "text/plain", body);
  delay(1);
  yield();
}

void sendJsonClose(const String& body) {
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Connection", "close");
  server.send(200, "application/json", body);
  delay(1);
  yield();
}

void handleApiInfo() {
  String j = "{";
  j += "\"version\":\"" + String(FW_VERSION) + "\",";
  j += "\"ap_ip\":\"" + WiFi.softAPIP().toString() + "\",";
  j += "\"sta_ip\":\"" + (WiFi.status()==WL_CONNECTED ? WiFi.localIP().toString() : String("")) + "\",";
  j += "\"mac\":\"" + WiFi.macAddress() + "\"";
  j += "}";
  sendJsonClose(j);
}

void handleRelease() {
  releaseAllPins();
  sendPlainClose("ok");
}

void handleProbe() {
  uint8_t driveMask = (uint8_t) server.arg("d").toInt();
  uint8_t pullMask  = (uint8_t) server.arg("p").toInt();
  applyMode(driveMask, pullMask);
  delay(PROBE_SETTLE_MS);
  uint8_t bm = stableRead();
  sendPlainClose("bm=" + String(bm));
  releaseAllPins();
}

void setup() {
  Serial.begin(115200);
  delay(100);
  releaseAllPins();
  loadSettings();

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  WiFi.setOutputPower(15.0);
  WiFi.softAPConfig(AP_IP, AP_GW, AP_MASK);
  WiFi.softAP(AP_SSID, AP_PASS, 1, false, 4);
  connectHomeWiFi();

  udp.begin(DISCOVERY_PORT);

  httpUpdater.setup(&server, "/update", UPDATE_USER, UPDATE_PASS);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/config", HTTP_GET, handleConfig);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/api/info", HTTP_GET, handleApiInfo);
  server.on("/api/ping", HTTP_GET, [](){ sendPlainClose("pong"); });
  server.on("/api/release", HTTP_GET, handleRelease);
  server.on("/api/probe", HTTP_GET, handleProbe);
  server.begin();

  Serial.println();
  Serial.println(F("ESP B V17 Wi-Fi HTTP robust ready"));
  Serial.print(F("AP IP: ")); Serial.println(WiFi.softAPIP());
  Serial.print(F("STA MAC: ")); Serial.println(WiFi.macAddress());
}

void loop() {
  server.handleClient();
  sendBeacon();
  static unsigned long lastReconnect = 0;
  if (strlen(cfg.ssid) && WiFi.status() != WL_CONNECTED && millis() - lastReconnect > 15000UL) {
    lastReconnect = millis();
    WiFi.begin(cfg.ssid, cfg.pass);
  }
  delay(1);
}