/*
 * =====================================================
 * ESP-07S RJ45 CABLE TESTER — ESP A / MASTER
 * V19_WIFI_HTTP_PROGRESS_OLD_GUI — NO ESP-NOW
 *
 * Network model:
 *   - ESP A connects to your home Wi-Fi as STA.
 *   - ESP A also keeps its own config/update AP alive.
 *   - ESP A talks to ESP B using normal HTTP over your LAN.
 *   - ESP B is discovered by UDP beacon or configured manually.
 *
 * ESP A AP:
 *   SSID: ETH_TESTER
 *   PASS: 12345678
 *   IP:   192.168.4.1
 *
 * ESP A update:
 *   /update
 *   user: admin
 *   pass: rj45ota
 *
 * Pin layout V14 / no GPIO16:
 *   Wire 1 -> GPIO3 / RXD0
 *   Wire 2 -> GPIO4
 *   Wire 3 -> GPIO5
 *   Wire 4 -> GPIO12
 *   Wire 5 -> GPIO13
 *   Wire 6 -> GPIO14
 *   Wire 7 -> GPIO0
 *   Wire 8 -> GPIO2
 * =====================================================
 */

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiUdp.h>
#include <EEPROM.h>

// ---------------- Version ----------------
const char* FW_VERSION = "A_V19_WIFI_HTTP_PROGRESS_OLD_GUI_LANG";

// ---------------- AP / Update ----------------
const char* AP_SSID = "ETH_TESTER";
const char* AP_PASS = "12345678";
const char* UPDATE_USER = "admin";
const char* UPDATE_PASS = "rj45ota";
IPAddress AP_IP(192, 168, 4, 1);
IPAddress AP_GW(192, 168, 4, 1);
IPAddress AP_MASK(255, 255, 255, 0);

// ---------------- Discovery ----------------
const uint16_t DISCOVERY_PORT = 4210;
WiFiUDP udp;
String discoveredB = "";
unsigned long lastBeaconMs = 0;

// ---------------- Web ----------------
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer httpUpdater;

// ---------------- Async test worker ----------------
bool testRequested = false;
bool testRunning = false;
bool testDone = false;
String lastTestJson = "";
unsigned long testStartedMs = 0;

// ---------------- Pins ----------------
const uint8_t WIRE_COUNT = 8;
const uint8_t PINS_A[WIRE_COUNT] = {3, 4, 5, 12, 13, 14, 0, 2};
const uint8_t ALL_MASK = 0xFF;

// ---------------- Test tuning ----------------
const uint8_t READ_SAMPLES = 5;
const uint8_t LOW_REQUIRED = 4;
const uint8_t PAIR_PASSES = 1;            // fast mode: one pass per reference
const uint8_t HIT_THRESHOLD = 2;          // still require 2 agreeing references before accepting a mapping
const uint16_t HTTP_TIMEOUT_MS = 700;     // LAN probe should answer quickly; avoid multi-second stalls
const uint8_t HTTP_RETRIES = 2;           // cap worst-case latency per failed probe
const uint16_t HTTP_RETRY_DELAY_MS = 60;
const uint16_t B_API_GAP_MS = 5;
const uint16_t PROBE_SETTLE_MS = 8;

// ---------------- Settings ----------------
#define EEPROM_SIZE 512
#define SETTINGS_MAGIC 0xA14B14C1UL
struct Settings {
  uint32_t magic;
  char ssid[33];
  char pass[65];
  char bhost[64];
};
Settings cfg;

// Forward declarations needed by some Arduino preprocessors
String jsonString(const String& s);
String runCableTestJson();
String testProgressJson();

// ---------------- Result model ----------------
enum Status : uint8_t { ST_UNKNOWN, ST_OK, ST_OPEN, ST_SHORT, ST_CROSS };
struct WireResult {
  Status st;
  int seen;
  String detail;
};

// ---------------- Live test progress for GUI ----------------
String testPhase = "idle";
uint8_t testCurrentWire = 0; // 1..8 while testing, 0 when no specific wire
bool progressKnown[WIRE_COUNT];
bool progressTesting[WIRE_COUNT];
Status progressStatus[WIRE_COUNT];
String progressDetail[WIRE_COUNT];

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
    safeCopy(cfg.bhost, sizeof(cfg.bhost), "");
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
  for (uint8_t i = 0; i < WIRE_COUNT; i++) pinMode(PINS_A[i], INPUT);
}

void applyLocalMode(uint8_t driveMask, uint8_t pullMask) {
  releaseAllPins();
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    uint8_t bit = (1 << i);
    if (driveMask & bit) {
      pinMode(PINS_A[i], OUTPUT);
      digitalWrite(PINS_A[i], LOW);
    } else if (pullMask & bit) {
      pinMode(PINS_A[i], INPUT_PULLUP);
    } else {
      pinMode(PINS_A[i], INPUT);
    }
  }
}

uint8_t stableReadLocal() {
  uint8_t lowCounts[WIRE_COUNT];
  memset(lowCounts, 0, sizeof(lowCounts));
  for (uint8_t s = 0; s < READ_SAMPLES; s++) {
    delay(1);
    for (uint8_t i = 0; i < WIRE_COUNT; i++) {
      if (digitalRead(PINS_A[i]) == LOW) lowCounts[i]++;
    }
  }
  uint8_t bm = 0;
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    if (lowCounts[i] >= LOW_REQUIRED) bm |= (1 << i);
  }
  return bm;
}

uint8_t localProbe(uint8_t driveMask, uint8_t pullMask) {
  applyLocalMode(driveMask, pullMask);
  delay(PROBE_SETTLE_MS);
  return stableReadLocal();
}

int pop8(uint8_t v) {
  int c = 0;
  while (v) { c += (v & 1); v >>= 1; }
  return c;
}

int firstBit(uint8_t v) {
  for (int i = 0; i < 8; i++) if (v & (1 << i)) return i;
  return -1;
}

String bitList(uint8_t bm, char prefix) {
  if (!bm) return "none";
  String s;
  bool first = true;
  for (uint8_t i = 0; i < 8; i++) {
    if (bm & (1 << i)) {
      if (!first) s += ", ";
      s += prefix;
      s += String(i + 1);
      first = false;
    }
  }
  return s;
}

String statusName(Status st) {
  switch (st) {
    case ST_OK: return "OK";
    case ST_OPEN: return "OPEN";
    case ST_SHORT: return "SHORT";
    case ST_CROSS: return "CROSS";
    default: return "UNKNOWN";
  }
}

void resetTestProgress(const String& phase = "starting") {
  testPhase = phase;
  testCurrentWire = 0;
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    progressKnown[i] = false;
    progressTesting[i] = false;
    progressStatus[i] = ST_UNKNOWN;
    progressDetail[i] = "";
  }
}

void setTestPhase(const String& phase, uint8_t currentWire = 0) {
  testPhase = phase;
  testCurrentWire = currentWire;
}

void setWireTesting(uint8_t idx, const String& detail) {
  if (idx >= WIRE_COUNT) return;
  progressTesting[idx] = true;
  progressKnown[idx] = false;
  progressStatus[idx] = ST_UNKNOWN;
  progressDetail[idx] = detail;
  testCurrentWire = idx + 1;
}

void setWireProgressResult(uint8_t idx, Status st, const String& detail) {
  if (idx >= WIRE_COUNT) return;
  progressTesting[idx] = false;
  progressKnown[idx] = true;
  progressStatus[idx] = st;
  progressDetail[idx] = detail;
  testCurrentWire = idx + 1;
}

String makeShortDetail(uint8_t t, const uint8_t shortA[], const uint8_t shortB[]) {
  String d;
  if (shortA[t]) d += "A:" + bitList(shortA[t], 'A');
  if (shortB[t]) { if (d.length()) d += " "; d += "B:" + bitList(shortB[t], 'B'); }
  return d.length() ? d : String("short evidence");
}

String cleanHost(String h) {
  h.trim();
  h.replace("\r", " ");
  h.replace("\n", " ");
  int sp = h.indexOf(' ');
  if (sp >= 0) h = h.substring(0, sp);
  h.trim();
  if (h.startsWith("http://")) h.remove(0, 7);
  if (h.startsWith("https://")) h.remove(0, 8);
  int slash = h.indexOf('/');
  if (slash >= 0) h = h.substring(0, slash);
  h.trim();
  return h;
}

String currentBHost() {
  String manual = cleanHost(String(cfg.bhost));
  if (manual.length()) return manual;
  if (discoveredB.length()) return cleanHost(discoveredB);
  return "";
}

String normalizeHost(String h) {
  return cleanHost(h);
}

bool httpGETOnce(const String& url, String& payload, int timeout = HTTP_TIMEOUT_MS) {
  WiFiClient client;
  client.setNoDelay(true);
  HTTPClient http;
  http.setTimeout(timeout);
  http.setReuse(false);
  if (!http.begin(client, url)) {
    payload = "begin failed";
    return false;
  }
  http.addHeader("Connection", "close");
  int code = http.GET();
  if (code == HTTP_CODE_OK) {
    payload = http.getString();
    http.end();
    return true;
  }
  payload = "HTTP " + String(code);
  http.end();
  return false;
}

bool httpGET(const String& url, String& payload, int timeout = HTTP_TIMEOUT_MS) {
  String last;
  for (uint8_t attempt = 1; attempt <= HTTP_RETRIES; attempt++) {
    server.handleClient();
    yield();
    if (httpGETOnce(url, payload, timeout)) {
      delay(B_API_GAP_MS);
      server.handleClient();
      yield();
      return true;
    }
    last = payload;
    delay(HTTP_RETRY_DELAY_MS + attempt * 25);
    server.handleClient();
    yield();
  }
  payload = last + " after " + String(HTTP_RETRIES) + " retries";
  delay(B_API_GAP_MS);
  server.handleClient();
  yield();
  return false;
}

bool probeB(uint8_t driveMask, uint8_t pullMask, uint8_t& bitmap, String& err) {
  String h = currentBHost();
  if (!h.length()) {
    err = "No B host discovered/configured";
    return false;
  }
  h = normalizeHost(h);
  String url = "http://" + h + "/api/probe?d=" + String(driveMask) + "&p=" + String(pullMask);
  String payload;
  if (!httpGET(url, payload)) {
    err = "B probe failed: " + payload + " url=" + url;
    return false;
  }
  int idx = payload.indexOf("bm=");
  if (idx < 0) {
    err = "Bad B response: " + payload;
    return false;
  }
  bitmap = (uint8_t) payload.substring(idx + 3).toInt();
  return true;
}

void releaseB() {
  String h = currentBHost();
  if (!h.length()) return;
  h = normalizeHost(h);
  String payload;
  httpGET("http://" + h + "/api/release", payload, 400);
}

void pollDiscovery() {
  while (true) {
    int packetSize = udp.parsePacket();
    if (packetSize <= 0) return;
    char buf[128];
    int len = udp.read(buf, sizeof(buf) - 1);
    if (len <= 0) continue;
    buf[len] = 0;
    String msg = String(buf);
    if (msg.startsWith("ETH_TESTER_B,")) {
      int lastComma = msg.lastIndexOf(',');
      String ipFromMsg = lastComma >= 0 ? msg.substring(lastComma + 1) : String("");
      ipFromMsg.trim();
      IPAddress remote = udp.remoteIP();
      // Prefer the packet source IP; fallback to the IP written in the message.
      discoveredB = remote.toString();
      if (discoveredB == "0.0.0.0" && ipFromMsg.length()) discoveredB = ipFromMsg;
      lastBeaconMs = millis();
    }
  }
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
  s += F("<style>body{font-family:system-ui,Arial;margin:18px;background:#111;color:#eee}a,button{font-size:16px}.card{background:#1d1d1d;border:1px solid #333;border-radius:14px;padding:14px;margin:12px 0}.grid{display:grid;grid-template-columns:repeat(4,minmax(70px,1fr));gap:10px}.wire{border-radius:12px;padding:12px;text-align:center;background:#2a2a2a}.OK{background:#143d22}.OPEN{background:#4a2f12}.SHORT,.CROSS{background:#4a1717}.UNKNOWN{background:#333}.small{color:#aaa;font-size:13px}.btn{display:inline-block;background:#eee;color:#111;padding:10px 14px;border-radius:10px;text-decoration:none;margin:4px;border:0}.log{white-space:pre-wrap;background:#050505;color:#0f0;padding:10px;border-radius:10px;max-height:300px;overflow:auto}</style>");
  s += F("</head><body>");
  return s;
}


const char INDEX_HTML[] PROGMEM = R"rawhtml(
<!DOCTYPE html>
<html lang="el">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>RJ45 Tester</title>
<style>
  :root {
    --bg: #0f1117; --panel: #1a1d27; --border: #2a2d3a;
    --pass: #22c55e; --fail: #ef4444; --warn: #f59e0b;
    --short: #a855f7; --unknown:#64748b;
    --text: #e2e8f0; --muted: #64748b; --accent: #3b82f6;
    --font: 'Courier New', monospace;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body { background: var(--bg); color: var(--text); font-family: var(--font); min-height: 100vh; display: flex; flex-direction: column; align-items: center; padding: 24px 16px; }
  h1 { font-size: 1.1rem; letter-spacing: 0.2em; text-transform: uppercase; color: var(--accent); margin-bottom: 4px; text-align:center; }
  .subtitle { color: var(--muted); font-size: 0.75rem; margin-bottom: 18px; text-align:center; }
  .panel { background: var(--panel); border: 1px solid var(--border); border-radius: 8px; padding: 22px; width: 100%; max-width: 540px; margin-bottom: 16px; }
  .connectors { display: flex; justify-content: space-between; align-items: center; margin-bottom: 22px; }
  .rj45 { width: 80px; text-align: center; font-size: 0.65rem; color: var(--muted); text-transform: uppercase; letter-spacing: 0.1em; }
  .rj45-body { width: 68px; height: 44px; border: 2px solid var(--border); border-radius: 4px 4px 8px 8px; margin: 4px auto; display: flex; align-items: flex-end; justify-content: center; padding-bottom: 4px; gap: 3px; }
  .rj45-pin { width: 5px; height: 18px; border-radius: 2px 2px 0 0; background: var(--muted); }
  .rj45-status { display: inline-block; width: 7px; height: 7px; border-radius: 50%; background: var(--muted); margin-left: 4px; vertical-align: middle; }
  .rj45-status.ok  { background: var(--pass); box-shadow: 0 0 5px var(--pass); }
  .rj45-status.err { background: var(--fail); }
  .wire-list { flex: 1; padding: 0 12px; }
  .wire-row { display: flex; align-items: center; margin-bottom: 8px; gap: 6px; }
  .wire-num { font-size: 0.65rem; color: var(--muted); width: 14px; text-align: right; flex-shrink: 0; }
  .wire-line { flex: 1; height: 3px; border-radius: 2px; background: var(--border); transition: background 0.4s ease; }
  .wire-line.pass  { background: var(--pass);  box-shadow: 0 0 6px var(--pass); }
  .wire-line.fail  { background: var(--fail);  box-shadow: 0 0 6px var(--fail); }
  .wire-line.unknown { background: var(--unknown); box-shadow: 0 0 5px var(--unknown); }
  .wire-line.short { background: var(--short); box-shadow: 0 0 6px var(--short); }
  .wire-label { font-size: 0.6rem; width: 48px; flex-shrink: 0; color: var(--muted); }
  .color-dot { width: 8px; height: 8px; border-radius: 50%; flex-shrink: 0; border: 1px solid rgba(255,255,255,0.15); }
  .status-bar { display: flex; align-items: center; gap: 10px; margin-bottom: 16px; padding: 10px 14px; background: rgba(0,0,0,0.3); border-radius: 6px; font-size: 0.8rem; }
  .led { width: 10px; height: 10px; border-radius: 50%; background: var(--muted); flex-shrink: 0; }
  .led.ok   { background: var(--pass);  box-shadow: 0 0 8px var(--pass); }
  .led.err  { background: var(--fail);  box-shadow: 0 0 8px var(--fail); }
  .led.busy { background: var(--warn);  animation: pulse 0.8s infinite; }
  @keyframes pulse { 0%,100%{opacity:1}50%{opacity:0.3} }
  .summary { display: flex; gap: 8px; margin-bottom: 18px; flex-wrap: wrap; }
  .badge { padding: 4px 10px; border-radius: 4px; font-size: 0.72rem; }
  .badge.pass  { background: rgba(34,197,94,0.15);  color: var(--pass);  border: 1px solid rgba(34,197,94,0.3); }
  .badge.fail  { background: rgba(239,68,68,0.15);  color: var(--fail);  border: 1px solid rgba(239,68,68,0.3); }
  .badge.unknown { background: rgba(100,116,139,0.15); color: var(--muted); border: 1px solid var(--border); }
  .badge.short { background: rgba(168,85,247,0.15); color: var(--short); border: 1px solid rgba(168,85,247,0.3); }
  .badge.none  { background: rgba(100,116,139,0.15); color: var(--muted); border: 1px solid var(--border); }
  .actions { display:grid; grid-template-columns:1fr; gap:8px; }
  button, .btn { width: 100%; padding: 12px; background: var(--accent); color: #fff; border: none; border-radius: 6px; font-family: var(--font); font-size: 0.82rem; letter-spacing: 0.08em; text-transform: uppercase; cursor: pointer; text-align:center; text-decoration:none; display:block; }
  .btn.secondary, button.secondary { background: transparent; border: 1px solid var(--border); color: var(--muted); }
  button:hover, .btn:hover { opacity: 0.85; }
  button:disabled { opacity: 0.4; cursor: not-allowed; }
  .error-box { margin-top: 12px; padding: 8px 12px; background: rgba(239,68,68,0.1); border: 1px solid rgba(239,68,68,0.3); border-radius: 4px; font-size: 0.72rem; color: var(--fail); display: none; }
  .hostbar { background:#0a0c12;border:1px solid var(--border);border-radius:6px;padding:10px;margin-bottom:14px;font-size:0.70rem;color:var(--muted);line-height:1.7; }
  .hostbar input { width: 100%; margin-top:6px; padding:8px; border-radius:6px; border:1px solid var(--border); background:#111827; color:var(--text); font-family:var(--font); }
  .hostbar button { margin-top:6px; padding:8px; font-size:0.68rem; }
  .langrow { display:flex; align-items:center; gap:8px; margin-top:8px; }
  .langrow select { flex:1; padding:7px; border-radius:6px; border:1px solid var(--border); background:#111827; color:var(--text); font-family:var(--font); font-size:0.70rem; }
  footer { margin-top: 16px; font-size: 0.65rem; color: var(--muted); text-align: center; line-height: 1.8; }
</style>
</head>
<body>
<h1>&#9654; RJ45 Cable Tester</h1>
<p class="subtitle">Wireless &nbsp;/&nbsp; ESP-07S &nbsp;/&nbsp; Home Wi-Fi HTTP &nbsp;/&nbsp; No ESP-NOW</p>
<div class="panel">
  <div class="status-bar">
    <div class="led" id="led"></div>
    <span id="status-text">Έτοιμο — πάτα TEST</span>
  </div>
  <div class="hostbar">
    <div><b>ESP A STA:</b> <span id="aSta">loading...</span></div>
    <div><b>ESP B host:</b> <span id="bHost">loading...</span> <span id="b-dot" class="rj45-status"></span></div>
    <form method="POST" action="/savehost">
      <input name="bhost" id="bhostInput" placeholder="π.χ. 192.168.1.112" autocomplete="off">
      <button class="secondary" type="submit" id="saveHostBtn">Save B IP / host</button>
    </form>
    <div class="langrow">
      <b id="langLabel">Γλώσσα:</b>
      <select id="langSelect" onchange="setLang(this.value)">
        <option value="el">Ελληνικά</option>
        <option value="en">English</option>
      </select>
    </div>
  </div>
  <div class="summary" id="summary" data-state="initial"><span class="badge none">— καμία δοκιμή ακόμα —</span></div>
  <div class="connectors">
    <div class="rj45"><div class="rj45-body"><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div></div>ESP A</div>
    <div class="wire-list" id="wire-list"></div>
    <div class="rj45"><div class="rj45-body"><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div><div class="rj45-pin"></div></div>ESP B</div>
  </div>
  <div class="actions">
    <button id="testBtn" onclick="runTest()">&#9654; Test Cable</button>
    <a class="btn secondary" href="/config" id="configBtn">Wi-Fi / B config</a>
    <a class="btn secondary" href="/update" id="updateBtn">Firmware update A</a>
  </div>
  <div class="error-box" id="errBox"></div>
  <div id="logbox" style="margin-top:12px;background:#0a0c12;border:1px solid #2a2d3a;border-radius:6px;padding:10px;font-size:0.65rem;color:#64748b;height:150px;overflow-y:auto;display:none;"></div>
  <button onclick="toggleLog()" class="secondary" style="margin-top:8px;font-size:0.65rem;padding:7px 10px;letter-spacing:0.05em;" id="logBtn">▶ εμφάνιση log</button>
</div>
<footer>
  ESP A @ 192.168.4.1 &nbsp;|&nbsp; Home Wi-Fi HTTP<br>
  EIA-568B &nbsp;|&nbsp; No external GND &nbsp;|&nbsp; V19 progress HTTP + old GUI<br>
  <span style="color:#a855f7">&#9632;</span> short/wrong &nbsp;
  <span style="color:#ef4444">&#9632;</span> open &nbsp;
  <span style="color:#64748b">&#9632;</span> unknown &nbsp;
  <span style="color:#22c55e">&#9632;</span> ok
</footer>
<script>
const WIRES = [
  {name:"W/Orange",css:"#f97316"},{name:"Orange",css:"#ea580c"},
  {name:"W/Green",css:"#22c55e"},{name:"Blue",css:"#3b82f6"},
  {name:"W/Blue",css:"#93c5fd"},{name:"Green",css:"#16a34a"},
  {name:"W/Brown",css:"#d97706"},{name:"Brown",css:"#92400e"},
];
const TXT = {
  el: {
    languageLabel: 'Γλώσσα:',
    bhostPlaceholder: 'π.χ. 192.168.1.112',
    saveHost: 'Save B IP / host',
    testCable: 'Test Cable',
    wifiConfig: 'Wi-Fi / B config',
    updateA: 'Firmware update A',
    ready: 'Έτοιμο — πάτα TEST',
    noTest: '— καμία δοκιμή ακόμα —',
    runningBadge: 'Τρέχει…',
    showLog: '▶ εμφάνιση log',
    hideLog: '▼ απόκρυψη log',
    testRunning: 'Δοκιμή σε εξέλιξη',
    testRunningOnA: 'Δοκιμή σε εξέλιξη στο ESP A…',
    allOk: 'Όλα καλά — το καλώδιο είναι εντάξει!',
    problemsFound: 'Βρέθηκαν προβλήματα!',
    errorPrefix: 'Σφάλμα: ',
    testError: 'Σφάλμα δοκιμής',
    failureCheck: 'Αποτυχία — έλεγξε B IP / Wi-Fi',
    checked: 'checked',
    startLog: 'Starting test on ESP A...',
    acceptedLog: 'ESP A accepted test job. Live results will appear wire by wire.',
    waitingLog: 'Waiting for ESP A test result...',
    timeoutWaiting: 'timeout waiting for ESP A test result',
    notConnected: 'not connected',
    notSetDiscovered: 'not set/discovered',
    couldNotStart: 'could not start test',
    testing: 'testing',
    finalLog: '--- final log ---',
    open: 'open',
    unknown: 'unknown',
    wrongShort: 'wrong/short'
  },
  en: {
    languageLabel: 'Language:',
    bhostPlaceholder: 'e.g. 192.168.1.112',
    saveHost: 'Save B IP / host',
    testCable: 'Test Cable',
    wifiConfig: 'Wi-Fi / B config',
    updateA: 'Firmware update A',
    ready: 'Ready — press TEST',
    noTest: '— no test yet —',
    runningBadge: 'Running…',
    showLog: '▶ show log',
    hideLog: '▼ hide log',
    testRunning: 'Test running',
    testRunningOnA: 'Test running on ESP A…',
    allOk: 'All good — the cable is OK!',
    problemsFound: 'Problems found!',
    errorPrefix: 'Error: ',
    testError: 'Test error',
    failureCheck: 'Failed — check B IP / Wi-Fi',
    checked: 'checked',
    startLog: 'Starting test on ESP A...',
    acceptedLog: 'ESP A accepted test job. Live results will appear wire by wire.',
    waitingLog: 'Waiting for ESP A test result...',
    timeoutWaiting: 'timeout waiting for ESP A test result',
    notConnected: 'not connected',
    notSetDiscovered: 'not set/discovered',
    couldNotStart: 'could not start test',
    testing: 'testing',
    finalLog: '--- final log ---',
    open: 'open',
    unknown: 'unknown',
    wrongShort: 'wrong/short'
  }
};
let uiLang = localStorage.getItem('rj45_lang') || 'el';
function t(k){return (TXT[uiLang] && TXT[uiLang][k]) || TXT.el[k] || k;}
function setLang(v){uiLang=(v==='en')?'en':'el';localStorage.setItem('rj45_lang',uiLang);applyLanguage();if(!testActive){setStatus(t('ready'),'ok');}}
function applyLanguage(){
  document.documentElement.lang = uiLang;
  const sel=document.getElementById('langSelect'); if(sel) sel.value=uiLang;
  const langLabel=document.getElementById('langLabel'); if(langLabel) langLabel.textContent=t('languageLabel');
  const bhostInput=document.getElementById('bhostInput'); if(bhostInput) bhostInput.placeholder=t('bhostPlaceholder');
  const saveHostBtn=document.getElementById('saveHostBtn'); if(saveHostBtn) saveHostBtn.textContent=t('saveHost');
  const testBtn=document.getElementById('testBtn'); if(testBtn) testBtn.innerHTML='&#9654; '+t('testCable');
  const configBtn=document.getElementById('configBtn'); if(configBtn) configBtn.textContent=t('wifiConfig');
  const updateBtn=document.getElementById('updateBtn'); if(updateBtn) updateBtn.textContent=t('updateA');
  const logBtn=document.getElementById('logBtn'); if(logBtn) logBtn.textContent=logVisible?t('hideLog'):t('showLog');
  const summary=document.getElementById('summary'); if(summary && summary.dataset.state==='initial') summary.innerHTML='<span class="badge none">'+t('noTest')+'</span>';
}

let testActive = false;
let logVisible = false;
let pollCount = 0;
let lastWireText = Array(8).fill('');
const logbox = document.getElementById('logbox');
function esc(s){return String(s||'').replace(/[&<>]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[c]));}
function buildWires(){const list=document.getElementById('wire-list');list.innerHTML='';for(let i=0;i<8;i++){const w=WIRES[i];list.innerHTML += `<div class="wire-row"><span class="wire-num">${i+1}</span><div class="color-dot" style="background:${w.css}"></div><div class="wire-line" id="wire-${i}"></div><span class="wire-label" id="lbl-${i}">—</span></div>`;}}
function setStatus(msg, mode){document.getElementById('status-text').textContent=msg;document.getElementById('led').className='led'+(mode?' '+mode:'');}
function toggleLog(){logVisible=!logVisible;logbox.style.display=logVisible?'block':'none';document.getElementById('logBtn').textContent=logVisible?t('hideLog'):t('showLog');}
function appendLog(msg){const line=document.createElement('div'); const m=String(msg); const color=m.includes('OK')?'#22c55e':(m.includes('SHORT')||m.includes('CROSS')?'#a855f7':(m.includes('OPEN')||m.includes('ERROR')||m.includes('failed')?'#ef4444':'#64748b')); line.style.color=color; line.textContent=m; logbox.appendChild(line); logbox.scrollTop=logbox.scrollHeight;}
function resetVisuals(){document.getElementById('summary').dataset.state='running';document.getElementById('errBox').style.display='none';logbox.innerHTML='';lastWireText=Array(8).fill('');for(let i=0;i<8;i++){document.getElementById('wire-'+i).className='wire-line';document.getElementById('lbl-'+i).textContent='—';document.getElementById('lbl-'+i).style.color='var(--muted)';}document.getElementById('summary').innerHTML='<span class="badge none">'+t('runningBadge')+'</span>';}
function classifyStatus(st){if(st==='OK')return{cls:'pass',label:'OK'};if(st==='SHORT')return{cls:'short',label:'SHORT'};if(st==='CROSS'||st==='CROSSED')return{cls:'short',label:'CROSS'};if(st==='UNKNOWN')return{cls:'unknown',label:'UNKNOWN'};return{cls:'fail',label:'OPEN'};}
function setWireVisual(w, logIt=true){const idx=Number(w.wire)-1;if(idx<0||idx>7)return;const c=classifyStatus(w.status);const line=document.getElementById('wire-'+idx);const label=document.getElementById('lbl-'+idx);line.className='wire-line '+c.cls;label.textContent=c.label;label.style.color=c.cls==='pass'?'var(--pass)':(c.cls==='short'?'var(--short)':(c.cls==='unknown'?'var(--unknown)':'var(--fail)'));const txt=`${w.status}|${w.detail||''}`;if(logIt && lastWireText[idx]!==txt){appendLog(`Wire ${w.wire}: ${c.label} ${w.detail||''}`);lastWireText[idx]=txt;}}
function markTesting(wire, detail){const idx=Number(wire)-1;if(idx<0||idx>7)return;const line=document.getElementById('wire-'+idx);const label=document.getElementById('lbl-'+idx);line.className='wire-line unknown';label.textContent='TEST';label.style.color='var(--warn)';const txt=`TEST|${detail||''}`;if(lastWireText[idx]!==txt){appendLog(`Wire ${wire}: testing ${detail||''}`);lastWireText[idx]=txt;}}
function updateSummary(progress){document.getElementById('summary').dataset.state='running';let counts={OK:0,OPEN:0,SHORT:0,CROSS:0,UNKNOWN:0};let done=0;(progress||[]).forEach(w=>{if(w.known){counts[w.status]=(counts[w.status]||0)+1;done++;}});let html=`<span class="badge none">${done}/8 ${t('checked')}</span>`;if(counts.OK)html+=`<span class="badge pass">✓ ${counts.OK} OK</span>`;if(counts.OPEN)html+=`<span class="badge fail">✗ ${counts.OPEN} ${t('open')}</span>`;if(counts.UNKNOWN)html+=`<span class="badge unknown">? ${counts.UNKNOWN} ${t('unknown')}</span>`;if((counts.SHORT||0)+(counts.CROSS||0))html+=`<span class="badge short">⚡ ${(counts.SHORT||0)+(counts.CROSS||0)} ${t('wrongShort')}</span>`;document.getElementById('summary').innerHTML=html;}
function renderProgress(j){const p=j.progress||[];p.forEach(w=>{if(w.known){setWireVisual(w,true);}else if(w.testing){markTesting(w.wire,w.detail);}});updateSummary(p);const sec=((j.elapsed_ms||0)/1000).toFixed(1);setStatus(`${t('testRunning')} — ${j.phase||t('testing')} — ${sec}s`,'busy');}
function updateWire(w){setWireVisual(w,true);}
function render(j){document.getElementById('summary').dataset.state='done';let counts={OK:0,OPEN:0,SHORT:0,CROSS:0,UNKNOWN:0};(j.wires||[]).forEach(w=>{counts[w.status]=(counts[w.status]||0)+1;updateWire(w);});let html=`<span class="badge pass">✓ ${counts.OK||0} OK</span>`; if(counts.OPEN)html+=`<span class="badge fail">✗ ${counts.OPEN} ${t('open')}</span>`; if(counts.UNKNOWN)html+=`<span class="badge unknown">? ${counts.UNKNOWN} ${t('unknown')}</span>`; if((counts.SHORT||0)+(counts.CROSS||0))html+=`<span class="badge short">⚡ ${(counts.SHORT||0)+(counts.CROSS||0)} ${t('wrongShort')}</span>`;document.getElementById('summary').innerHTML=html; if(j.log){appendLog(t('finalLog'));String(j.log).split('\n').filter(Boolean).forEach(appendLog);} setStatus(j.ok?t('allOk'):t('problemsFound'),j.ok?'ok':'err');document.getElementById('testBtn').disabled=false;testActive=false;loadStatus();}
function showError(text){document.getElementById('summary').dataset.state='error';const errBox=document.getElementById('errBox');errBox.textContent=t('errorPrefix')+text;errBox.style.display='block';document.getElementById('summary').innerHTML='<span class="badge fail">'+t('testError')+'</span>';setStatus(t('failureCheck'),'err');document.getElementById('testBtn').disabled=false;testActive=false;}
async function pollTest(){
  if(!testActive)return;
  try{
    let r=await fetch('/api/teststatus?ts='+Date.now(),{cache:'no-store'});
    let j=await r.json();
    if(j.running){renderProgress(j);}
    if(j.done && j.result){render(j.result);return;}
    if(j.error){showError(j.error);return;}
  }catch(e){
    if((pollCount%4)===0) appendLog(t('waitingLog'));
  }
  pollCount++;
  if(pollCount>240){showError(t('timeoutWaiting'));return;}
  setTimeout(pollTest,350);
}
async function runTest(){
  if(testActive)return;
  testActive=true;pollCount=0;
  document.getElementById('testBtn').disabled=true;
  resetVisuals();
  setStatus(t('testRunningOnA'),'busy');
  appendLog(t('startLog'));
  try{
    let r=await fetch('/api/teststart?ts='+Date.now(),{cache:'no-store'});
    let j=await r.json();
    if(!j.started){showError(j.error||t('couldNotStart'));return;}
    appendLog(t('acceptedLog'));
    setTimeout(pollTest,250);
  }catch(e){showError(e.message||String(e));}
}
async function loadStatus(){try{let r=await fetch('/api/info',{cache:'no-store'});let j=await r.json();document.getElementById('aSta').textContent=j.sta_ip?j.sta_ip:t('notConnected');document.getElementById('bHost').textContent=j.b_host||t('notSetDiscovered');document.getElementById('bhostInput').value=j.b_host||'';checkB(j.b_host);}catch(e){}}
async function checkB(h){const dot=document.getElementById('b-dot'); if(!h){dot.className='rj45-status err';return;} try{let r=await fetch('/api/bping',{cache:'no-store'});let j=await r.json();dot.className='rj45-status '+(j.ok?'ok':'err');}catch(e){dot.className='rj45-status err';}}
buildWires();applyLanguage();setStatus(t('ready'),'ok');loadStatus();setInterval(loadStatus,5000);
</script>
</body>
</html>
)rawhtml";

void handleRoot() {
  server.send_P(200, "text/html", INDEX_HTML);
}

void handleConfig() {
  String s = pageHeader("ESP A Config");
  s += F("<h1>ESP A config</h1>");
  s += F("<div class='card'>STA: "); s += htmlEscape(wifiStatusText()); s += F("<br>Detected B: "); s += htmlEscape(discoveredB.length()?discoveredB:"none"); s += F("</div>");
  s += F("<form method='POST' action='/save' class='card'>");
  s += F("<label>Home Wi-Fi SSID<br><input name='ssid' style='width:100%;font-size:18px' value='"); s += htmlEscape(cfg.ssid); s += F("'></label><br><br>");
  s += F("<label>Home Wi-Fi password<br><input name='pass' type='password' style='width:100%;font-size:18px' value='"); s += htmlEscape(cfg.pass); s += F("'></label><br><br>");
  s += F("<label>ESP B IP/host override<br><input name='bhost' style='width:100%;font-size:18px' placeholder='leave blank for UDP discovery' value='"); s += htmlEscape(cfg.bhost); s += F("'></label><br><br>");
  s += F("<button class='btn' type='submit'>Save and reboot</button><a class='btn' href='/'>Back</a></form>");
  s += F("<div class='card small'>Tip: leave B host blank if A receives B UDP beacon. If your repeater isolates broadcasts, set B's router IP manually.</div>");
  s += F("</body></html>");
  server.send(200, "text/html", s);
}

void handleSave() {
  safeCopy(cfg.ssid, sizeof(cfg.ssid), server.arg("ssid"));
  safeCopy(cfg.pass, sizeof(cfg.pass), server.arg("pass"));
  safeCopy(cfg.bhost, sizeof(cfg.bhost), cleanHost(server.arg("bhost")));
  saveSettings();
  server.send(200, "text/html", "<html><body><h2>Saved. Rebooting...</h2></body></html>");
  delay(400);
  ESP.restart();
}


void handleSaveHost() {
  safeCopy(cfg.bhost, sizeof(cfg.bhost), cleanHost(server.arg("bhost")));
  saveSettings();
  server.sendHeader("Location", "/", true);
  server.send(302, "text/plain", "Saved B host");
}


void handleApiBPing() {
  String h = currentBHost();
  String payload;
  bool ok = false;
  if (h.length()) {
    h = normalizeHost(h);
    ok = httpGET("http://" + h + "/api/info", payload, 700);
  }
  String j = "{";
  j += "\"ok\":" + String(ok ? "true" : "false") + ",";
  j += "\"b_host\":" + jsonString(currentBHost()) + ",";
  j += "\"response\":" + jsonString(payload);
  j += "}";
  server.send(200, "application/json", j);
}

void handleApiInfo() {
  String j = "{";
  j += "\"version\":" + jsonString(String(FW_VERSION)) + ",";
  j += "\"ap_ip\":" + jsonString(AP_IP.toString()) + ",";
  j += "\"sta_ip\":" + jsonString(WiFi.status()==WL_CONNECTED ? WiFi.localIP().toString() : String("")) + ",";
  j += "\"b_host\":" + jsonString(currentBHost()) + ",";
  j += "\"detected_b\":" + jsonString(discoveredB) + ",";
  j += "\"sta_status\":" + jsonString(wifiStatusText());
  j += "}";
  server.send(200, "application/json", j);
}

String runCableTestJson() {
  resetTestProgress("starting");
  String log;
  WireResult res[WIRE_COUNT];
  for (uint8_t i = 0; i < WIRE_COUNT; i++) { res[i].st = ST_UNKNOWN; res[i].seen = -1; res[i].detail = "not tested"; }

  uint8_t shortA[WIRE_COUNT];
  uint8_t shortB[WIRE_COUNT];
  memset(shortA, 0, sizeof(shortA));
  memset(shortB, 0, sizeof(shortB));

  log += "Starting Wi-Fi HTTP cable scan V19 progress async worker...\n";
  setTestPhase("checking B host");
  log += "B host: " + currentBHost() + "\n";
  if (!currentBHost().length()) {
    log += "ERROR: No ESP B discovered/configured.\n";
    setTestPhase("no ESP B host");
    for (uint8_t i=0;i<WIRE_COUNT;i++) setWireProgressResult(i, ST_UNKNOWN, "no B host");
    String out = "{\"ok\":false,\"log\":";
    out += jsonString(log);
    out += ",\"wires\":[";
    for (uint8_t i=0;i<8;i++){ if(i)out+=","; out += "{\"wire\":"+String(i+1)+",\"status\":\"UNKNOWN\",\"detail\":\"no B host\"}"; }
    out += "]}";
    return out;
  }

  setTestPhase("preparing pins");
  releaseAllPins();
  releaseB();

  log += "Local short scan on ESP A...\n";
  setTestPhase("checking ESP A shorts");
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    setTestPhase("checking ESP A shorts", i + 1);
    setWireTesting(i, "ESP A short scan");
    uint8_t bm = localProbe(1 << i, ALL_MASK & ~(1 << i));
    bm &= ~(1 << i);
    if (bm) {
      shortA[i] |= bm;
      for (uint8_t j = 0; j < WIRE_COUNT; j++) if (bm & (1 << j)) shortA[j] |= (1 << i);
      log += "ESP A local short: wire " + String(i+1) + " touches " + bitList(bm, 'A') + "\n";
    }
    delay(2);
    server.handleClient();
    yield();
  }
  releaseAllPins();

  log += "Local short scan on ESP B...\n";
  setTestPhase("checking ESP B shorts");
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    setTestPhase("checking ESP B shorts", i + 1);
    setWireTesting(i, "ESP B short scan");
    uint8_t bm = 0;
    String err;
    if (!probeB(1 << i, ALL_MASK & ~(1 << i), bm, err)) {
      log += "ERROR: " + err + "\n";
      setTestPhase("B short scan error", i + 1);
      break;
    }
    bm &= ~(1 << i);
    if (bm) {
      shortB[i] |= bm;
      for (uint8_t j = 0; j < WIRE_COUNT; j++) if (bm & (1 << j)) shortB[j] |= (1 << i);
      log += "ESP B local short: wire " + String(i+1) + " touches " + bitList(bm, 'B') + "\n";
    }
    delay(2);
    server.handleClient();
    yield();
  }
  releaseB();

  bool shortKnown[WIRE_COUNT];
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    shortKnown[i] = (shortA[i] || shortB[i]);
    if (shortKnown[i]) {
      setWireProgressResult(i, ST_SHORT, makeShortDetail(i, shortA, shortB));
    } else {
      progressTesting[i] = false;
      progressKnown[i] = false;
      progressDetail[i] = "waiting for mapping";
    }
  }

  uint8_t hits[WIRE_COUNT][WIRE_COUNT];
  memset(hits, 0, sizeof(hits));
  uint8_t multi[WIRE_COUNT];
  memset(multi, 0, sizeof(multi));

  log += "Continuity/mapping scan (fast safe voting)...\n";
  setTestPhase("continuity mapping");
  for (uint8_t t = 0; t < WIRE_COUNT; t++) {
    setTestPhase("continuity mapping", t + 1);
    if (shortKnown[t]) {
      log += "Wire " + String(t+1) + ": skipping mapping because it is already shorted.\n";
      server.handleClient();
      yield();
      continue;
    }

    log += "Wire " + String(t+1) + "...\n";
    setWireTesting(t, "mapping");
    bool mapped = false;

    for (uint8_t r = 0; r < WIRE_COUNT && !mapped; r++) {
      if (r == t) continue;
      if (shortKnown[r]) continue; // never use a shorted wire as reference

      for (uint8_t pass = 0; pass < PAIR_PASSES && !mapped; pass++) {
        applyLocalMode((1 << r) | (1 << t), 0);
        uint8_t bm = 0;
        String err;

        if (!probeB(1 << r, ALL_MASK & ~(1 << r), bm, err)) {
          log += "ERROR: " + err + "\n";
          setTestPhase("mapping error", t + 1);
          releaseAllPins();
          releaseB();
          goto classify;
        }

        bm &= ~(1 << r); // ignore the B-side reference pin
        uint8_t c = pop8(bm);

        if (c == 1) {
          int k = firstBit(bm);
          hits[t][k]++;
          log += "  ref " + String(r+1) + " saw B" + String(k+1) + " hit " + String(hits[t][k]) + "/" + String(HIT_THRESHOLD) + "\n";

          // Do NOT accept the very first single hit. A crossed pair can create a false single hit
          // when the chosen B reference is actually the target of the tested A wire.
          // Requiring two agreeing references keeps straight cables fast while protecting CROSS detection.
          if (hits[t][k] >= HIT_THRESHOLD) {
            mapped = true;
            String d = (k == t) ?
              String("seen B") + String(k + 1) + " hits=" + String(hits[t][k]) :
              String("expected B") + String(t + 1) + " seen B" + String(k + 1) + " hits=" + String(hits[t][k]);
            setWireProgressResult(t, (k == t) ? ST_OK : ST_CROSS, d);
            log += "Wire " + String(t+1) + " mapped to B" + String(k+1) + " with safe voting.\n";
            server.handleClient();
            yield();
          }
        } else if (c > 1) {
          multi[t]++;
          log += "  ref " + String(r+1) + " ambiguous: " + bitList(bm, 'B') + "\n";
        }

        releaseAllPins();
        // ESP B releases its pins at the end of /api/probe, so do not add an extra
        // /api/release HTTP request after every successful probe.
        delay(2);
        server.handleClient();
        yield();
      }
    }

    if (!mapped) {
      log += "Wire " + String(t+1) + ": no 2-reference consensus; classify will decide OPEN/UNKNOWN.\n";
      setWireTesting(t, "final open check");
      server.handleClient();
      yield();
    }
  }

classify:
  setTestPhase("classifying results");
  releaseAllPins();
  releaseB();

  bool connectedEvidence[WIRE_COUNT];
  memset(connectedEvidence, 0, sizeof(connectedEvidence));

  for (uint8_t t = 0; t < WIRE_COUNT; t++) {
    if (shortKnown[t]) {
      res[t].st = ST_SHORT;
      res[t].seen = -1;
      res[t].detail = makeShortDetail(t, shortA, shortB);
      setWireProgressResult(t, ST_SHORT, res[t].detail);
      server.handleClient();
      yield();
      continue;
    }
    int best = -1;
    uint8_t bestCount = 0;
    for (uint8_t k = 0; k < WIRE_COUNT; k++) {
      if (hits[t][k] > bestCount) { bestCount = hits[t][k]; best = k; }
    }
    if (best >= 0 && bestCount >= HIT_THRESHOLD) {
      connectedEvidence[t] = true;
      res[t].seen = best;
      if (best == t) {
        res[t].st = ST_OK;
        res[t].detail = "seen B" + String(best + 1) + " hits=" + String(bestCount);
      } else {
        res[t].st = ST_CROSS;
        res[t].detail = "expected B" + String(t + 1) + " seen B" + String(best + 1) + " hits=" + String(bestCount);
      }
      setWireProgressResult(t, res[t].st, res[t].detail);
      server.handleClient();
      yield();
    }
  }

  uint8_t usableRefs = 0;
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    if (res[i].st == ST_OK || res[i].st == ST_CROSS) usableRefs++;
  }

  for (uint8_t t = 0; t < WIRE_COUNT; t++) {
    if (res[t].st == ST_OK || res[t].st == ST_CROSS || res[t].st == ST_SHORT) continue;
    uint8_t refsExcludingSelf = usableRefs;
    if (res[t].st == ST_OK || res[t].st == ST_CROSS) refsExcludingSelf--;
    if (refsExcludingSelf >= 1) {
      res[t].st = ST_OPEN;
      res[t].detail = "tested with clean reference(s), no continuity";
    } else {
      res[t].st = ST_UNKNOWN;
      res[t].detail = "not enough clean reference wires";
    }
    setWireProgressResult(t, res[t].st, res[t].detail);
    server.handleClient();
    yield();
  }

  bool ok = true;
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    if (res[i].st != ST_OK) ok = false;
    log += "Wire " + String(i+1) + ": " + statusName(res[i].st) + " " + res[i].detail + "\n";
  }
  log += "Cable scan V19 complete.\n";
  setTestPhase("complete");

  String out = "{";
  out += "\"ok\":" + String(ok ? "true" : "false") + ",";
  out += "\"version\":\"" + String(FW_VERSION) + "\",";
  out += "\"b_host\":" + jsonString(currentBHost()) + ",";
  out += "\"log\":" + jsonString(log) + ",";
  out += "\"wires\":[";
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    if (i) out += ",";
    out += "{";
    out += "\"wire\":" + String(i + 1) + ",";
    out += "\"status\":" + jsonString(statusName(res[i].st)) + ",";
    out += "\"detail\":" + jsonString(res[i].detail);
    out += "}";
  }
  out += "]}";
  return out;
}

String jsonString(const String& s) {
  String out = "\"";
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "";
    else if ((uint8_t)c < 32) out += " ";
    else out += c;
  }
  out += "\"";
  return out;
}

String testProgressJson() {
  String j = "[";
  for (uint8_t i = 0; i < WIRE_COUNT; i++) {
    if (i) j += ",";
    j += "{";
    j += "\"wire\":" + String(i + 1) + ",";
    j += "\"known\":" + String(progressKnown[i] ? "true" : "false") + ",";
    j += "\"testing\":" + String(progressTesting[i] ? "true" : "false") + ",";
    j += "\"status\":" + jsonString(statusName(progressStatus[i])) + ",";
    j += "\"detail\":" + jsonString(progressDetail[i]);
    j += "}";
  }
  j += "]";
  return j;
}

void handleApiTestStart() {
  server.sendHeader("Cache-Control", "no-store");
  if (testRunning || testRequested) {
    server.send(200, "application/json", "{\"started\":true,\"already_running\":true}");
    return;
  }
  testDone = false;
  lastTestJson = "";
  resetTestProgress("queued");
  testRequested = true;
  server.send(200, "application/json", "{\"started\":true}");
}

void handleApiTestStatus() {
  server.sendHeader("Cache-Control", "no-store");
  if (testRunning || testRequested) {
    String j = "{";
    j += "\"running\":true,";
    j += "\"done\":false,";
    j += "\"elapsed_ms\":" + String(testStartedMs ? (millis() - testStartedMs) : 0) + ",";
    j += "\"phase\":" + jsonString(testPhase) + ",";
    j += "\"current_wire\":" + String(testCurrentWire) + ",";
    j += "\"progress\":" + testProgressJson();
    j += "}";
    server.send(200, "application/json", j);
    return;
  }
  if (testDone && lastTestJson.length()) {
    String j = "{\"running\":false,\"done\":true,\"result\":";
    j += lastTestJson;
    j += "}";
    server.send(200, "application/json", j);
    return;
  }
  server.send(200, "application/json", "{\"running\":false,\"done\":false}");
}

void handleApiTest() {
  // Backwards-compatible blocking endpoint. Prefer /api/teststart + /api/teststatus from the GUI.
  server.sendHeader("Cache-Control", "no-store");
  String json = runCableTestJson();
  server.send(200, "application/json", json);
}

void serviceTestWorker() {
  if (!testRequested || testRunning) return;
  testRequested = false;
  testRunning = true;
  testDone = false;
  testStartedMs = millis();
  resetTestProgress("starting");
  lastTestJson = runCableTestJson();
  testRunning = false;
  testDone = true;
}

void setup() {
  Serial.begin(115200);
  delay(100);
  releaseAllPins();
  loadSettings();

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  WiFi.setOutputPower(17.0);
  WiFi.softAPConfig(AP_IP, AP_GW, AP_MASK);
  WiFi.softAP(AP_SSID, AP_PASS, 1, false, 4);
  connectHomeWiFi();

  udp.begin(DISCOVERY_PORT);

  httpUpdater.setup(&server, "/update", UPDATE_USER, UPDATE_PASS);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/config", HTTP_GET, handleConfig);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/savehost", HTTP_POST, handleSaveHost);
  server.on("/api/info", HTTP_GET, handleApiInfo);
  server.on("/api/bping", HTTP_GET, handleApiBPing);
  server.on("/api/teststart", HTTP_GET, handleApiTestStart);
  server.on("/api/teststatus", HTTP_GET, handleApiTestStatus);
  server.on("/api/test", HTTP_GET, handleApiTest);
  server.begin();

  Serial.println();
  Serial.println(F("ESP A V19 Wi-Fi HTTP progress old-GUI ready"));
  Serial.print(F("AP IP: ")); Serial.println(WiFi.softAPIP());
  Serial.print(F("STA MAC: ")); Serial.println(WiFi.macAddress());
}

void loop() {
  server.handleClient();
  serviceTestWorker();
  pollDiscovery();
  // Non-blocking reconnect if home Wi-Fi drops.
  static unsigned long lastReconnect = 0;
  if (strlen(cfg.ssid) && WiFi.status() != WL_CONNECTED && millis() - lastReconnect > 15000UL) {
    lastReconnect = millis();
    WiFi.begin(cfg.ssid, cfg.pass);
  }
  delay(1);
}