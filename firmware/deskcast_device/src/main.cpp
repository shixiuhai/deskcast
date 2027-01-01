// DeskCast device firmware (ESP32 + 3.5" ILI9488 480x320 SPI TFT).
//
// What it does:
//   * WiFi configuration: NVS stored; first boot / failure / BOOT long-press
//     starts a SoftAP + captive portal (http://192.168.4.1) to configure
//     2.4GHz WiFi and host address. After STA connects successfully the AP is
//     closed. WiFi and host config can also be seeded via include/secrets.h
//     (local only, gitignored).
//   * Connect to the DeskCast host WebSocket (/ws/device), receive 16x16
//     RGB565 tile deltas and draw them directly with LovyanGFX (no full
//     framebuffer; classic ESP32 has no PSRAM).
//   * Show `notify` JSON messages as a top overlay (Chinese via efontCN_16),
//     dismiss on timeout / BOOT short press / touch tap, then ask the host to
//     refresh the covered 96px band (`refresh_rect`).
//   * Touch UI (v0.2.3): persistent top-right "WiFi 设置" button opens status
//     (IP / host / WS / NTP time), WiFi scan list + on-screen keyboard to switch
//     networks, connection progress/result screen; corner button overlay skips
//     its 96x32 tile region while projection is running.
//
// Wiring: docs/wiring.md (display SCK18/MOSI23/MISO19/CS4/DC16/RST17/BL32,
//         touch HSPI SCLK25/MOSI26/MISO34/CS33/IRQ35).
#include <Arduino.h>
#include <WiFi.h>
#include <WebSocketsClient.h>
#include <LovyanGFX.hpp>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Update.h>
#include <time.h>
#if __has_include("secrets.h")
#include "secrets.h"
#define HAVE_SECRETS_DEFAULTS 1
#endif

#ifndef FW_VERSION
#define FW_VERSION "v0.2.3"
#endif

static const int PIN_SCK  = 18;
static const int PIN_MOSI = 23;
static const int PIN_MISO = 19;
static const int PIN_CS   = 4;
static const int PIN_DC   = 16;
static const int PIN_RST  = 17;
static const int PIN_BL   = 32;
static const int PIN_BOOT = 0;

// XPT2046 resistive touch on its own HSPI bus (display keeps VSPI untouched).
static const int PIN_T_CLK = 25;
static const int PIN_T_DIN = 26;
static const int PIN_T_DO  = 34;  // input-only GPIO, fine for MISO
static const int PIN_T_CS  = 33;
static const int PIN_T_IRQ = 35;  // input-only; active low; optional

static const uint32_t SPI_WRITE_HZ = 27000000;
static const int SCR_W = 480;
static const int SCR_H = 320;
static const int TILE  = 16;
static const int COLS  = SCR_W / TILE;
static const int ROWS  = SCR_H / TILE;

// Notification toast: top band, exactly 6 tile rows (96 px), full width.
static const int TOAST_H = 96;
static const uint16_t COL_TOAST_BG     = 0x10C5;  // (16,26,46)
static const uint16_t COL_TOAST_BG_HI  = 0x3062;  // (52,14,18)
static const uint16_t COL_TOAST_ACCENT = 0x4E1F;  // cyan (76,194,255)
static const uint16_t COL_TOAST_ACC_HI = 0xFACB;  // red  (255,90,90)
static const uint16_t COL_TOAST_MUTED  = 0x9CF3;

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ILI9488 _panel;
  lgfx::Bus_SPI _bus;
  lgfx::Touch_XPT2046 _touch;
 public:
  LGFX() {
    {
      auto cfg = _bus.config();
      cfg.spi_host = VSPI_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = SPI_WRITE_HZ;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = PIN_SCK;
      cfg.pin_mosi = PIN_MOSI;
      cfg.pin_miso = PIN_MISO;
      cfg.pin_dc = PIN_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs = PIN_CS;
      cfg.pin_rst = PIN_RST;
      cfg.pin_busy = -1;
      cfg.panel_width = 320;
      cfg.panel_height = 480;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable = true;
      cfg.invert = false;
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = true;
      _panel.config(cfg);
    }
    {
      // Touch is wired to free GPIOs on HSPI (not shared with the display bus).
      auto cfg = _touch.config();
      cfg.spi_host = HSPI_HOST;
      cfg.freq = 1000000;
      cfg.pin_sclk = PIN_T_CLK;
      cfg.pin_mosi = PIN_T_DIN;
      cfg.pin_miso = PIN_T_DO;
      cfg.pin_cs = PIN_T_CS;
      // Always poll via SPI: GPIO35 has no pull-up and T_IRQ is optional, so a
      // floating IRQ pin would randomly block getTouchRaw(). Polling costs ~0.5ms
      // per call and keeps touch deterministic whether T_IRQ is wired or not.
      cfg.pin_int = -1;
      cfg.bus_shared = false;
      cfg.offset_rotation = 0;
      _touch.config(cfg);
      _panel.setTouch(&_touch);
    }
    setPanel(&_panel);
  }
};

static LGFX lcd;
static WebSocketsClient ws;

static uint16_t tileBuf[TILE * TILE] __attribute__((aligned(4)));
static volatile uint32_t rxTiles = 0;
static volatile uint32_t rxMsgs = 0;
static volatile uint16_t lastSeq = 0;
static volatile bool wsConnected = false;
static bool wsStarted = false;
static unsigned long lastStatusMs = 0;
static volatile bool requestTouchCalibration = false;
static volatile bool requestWsReconnect = false;
static bool touchCalibrated = false;

enum UiMode : uint8_t { UI_NONE = 0, UI_STATUS, UI_WIFI_LIST, UI_WIFI_PASS, UI_WIFI_CONNECT, UI_WIFI_RESULT };
static UiMode uiMode = UI_NONE;
static bool uiIdleShown = false;

// --- persistent config (NVS namespace "deskcast") ---
struct Config {
  char ssid[33] = {0};
  char pass[65] = {0};
  char host[40] = {0};
  uint16_t port = 8098;
  char name[24] = "DeskCast";
};
static Config cfg;
static Preferences prefs;

// --- notification overlay state ---
static bool toastActive = false;
static unsigned long toastUntilMs = 0;
static char toastId[24] = {0};
static char toastApp[32] = {0};
static char toastTitle[96] = {0};
static char toastBody[256] = {0};

// --- SoftAP setup portal state ---
static WebServer portalServer(80);
static DNSServer dnsServer;
static bool portalActive = false;
static bool portalRoutesReady = false;
static String apSsid;
static int portalState = 0;  // 0 idle, 1 connecting, 2 failed, 3 connected
static String portalError;
static unsigned long portalConnectMs = 0;
static unsigned long portalStartMs = 0;
static String scanCache;  // last completed WiFi scan result (JSON)

static void drawStatus(const char *line1, const char *line2 = nullptr) {
  lcd.fillScreen(TFT_BLACK);
  lcd.setTextColor(TFT_WHITE, TFT_BLACK);
  lcd.setTextSize(3);
  lcd.setCursor(16, 100);
  lcd.print(line1);
  if (line2) {
    lcd.setTextSize(2);
    lcd.setTextColor(TFT_GREEN, TFT_BLACK);
    lcd.setCursor(16, 160);
    lcd.print(line2);
  }
}

// ============================================================ config (NVS)
static void loadConfig() {
  prefs.begin("deskcast", true);
  String s = prefs.getString("ssid", "");
  String p = prefs.getString("pass", "");
  String h = prefs.getString("host", "");
  uint16_t po = prefs.getUShort("port", 8098);
  String nm = prefs.getString("name", "");
  prefs.end();

#ifdef HAVE_SECRETS_DEFAULTS
  // Compile-time defaults only fill gaps; NVS (set via portal) always wins.
  if (s.length() == 0) { s = WIFI_SSID; p = WIFI_PASS; h = HOST_IP; po = HOST_PORT; }
#endif
  strlcpy(cfg.ssid, s.c_str(), sizeof(cfg.ssid));
  strlcpy(cfg.pass, p.c_str(), sizeof(cfg.pass));
  strlcpy(cfg.host, h.c_str(), sizeof(cfg.host));
  cfg.port = po ? po : 8098;
  if (nm.length()) strlcpy(cfg.name, nm.c_str(), sizeof(cfg.name));
}

static void saveConfig(const String &ssid, const String &pass, const String &host,
                       uint16_t port, const String &name) {
  prefs.begin("deskcast", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.putString("host", host);
  prefs.putUShort("port", port);
  if (name.length()) prefs.putString("name", name);
  prefs.end();
  strlcpy(cfg.ssid, ssid.c_str(), sizeof(cfg.ssid));
  strlcpy(cfg.pass, pass.c_str(), sizeof(cfg.pass));
  strlcpy(cfg.host, host.c_str(), sizeof(cfg.host));
  cfg.port = port ? port : 8098;
  if (name.length()) strlcpy(cfg.name, name.c_str(), sizeof(cfg.name));
}

static void saveWifiConfig(const String &ssid, const String &pass) {
  prefs.begin("deskcast", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
  strlcpy(cfg.ssid, ssid.c_str(), sizeof(cfg.ssid));
  strlcpy(cfg.pass, pass.c_str(), sizeof(cfg.pass));
}

static void saveHostConfig(const String &host, uint16_t port) {
  prefs.begin("deskcast", false);
  prefs.putString("host", host);
  prefs.putUShort("port", port ? port : 8098);
  prefs.end();
  strlcpy(cfg.host, host.c_str(), sizeof(cfg.host));
  cfg.port = port ? port : 8098;
}

// ============================================================ setup portal
static const char PORTAL_HTML[] = R"HTML(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DeskCast 配网</title>
<style>
body{margin:0;background:#0b1020;color:#e6edf7;font:15px/1.5 -apple-system,"Noto Sans SC",sans-serif}
.wrap{max-width:420px;margin:0 auto;padding:22px 18px}
h1{font-size:20px;margin:6px 0 4px}
p{color:#8aa0bf;font-size:13px;margin:4px 0 16px}
label{display:block;font-size:12px;color:#8aa0bf;margin:12px 0 4px}
input,select{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #2a3b5c;background:#121a2c;color:#e6edf7;font:inherit}
.row{display:flex;gap:8px}
button{margin-top:16px;width:100%;padding:11px;border:0;border-radius:8px;background:#2f7dd1;color:#fff;font-size:15px}
button.sec{width:auto;margin:0;padding:10px 12px;background:#182234;color:#a9c3e0}
#msg{margin-top:14px;font-size:13px;white-space:pre-wrap;color:#9fe3c0}
.err{color:#ff9c8c!important}
.card{background:#121a2c;border:1px solid #22314f;border-radius:12px;padding:14px}
</style></head><body><div class="wrap">
<h1>DeskCast 配网</h1>
<p>手机连接热点 <b id="ap"></b>，选择 2.4G WiFi 并填写主机地址。保存后设备会连接 WiFi，成功后自动关闭热点。</p>
<div class="card">
<label>WiFi（仅 2.4GHz）</label>
<div class="row"><select id="ssid"></select><button class="sec" onclick="scan()">刷新</button></div>
<label>WiFi 密码</label><input id="pass" type="password" autocomplete="off">
<label>主机 IP（运行 DeskCast 主机端的电脑）</label><input id="host" placeholder="192.168.1.100">
<label>主机端口</label><input id="port" value="8098">
<button onclick="save()">保存并连接</button>
<div id="msg"></div>
</div></div>
<script>
let cur={};
async function get(u){const r=await fetch(u);return r.json();}
function msg(t,err){const m=document.getElementById('msg');m.textContent=t;m.className=err?'err':'';}
let scanTimer=null;
async function scan(){
  const sel=document.getElementById('ssid');
  try{
    const r=await get('/scan'); const list=r.networks||[];
    if(r.scanning && !list.length){
      const o=document.createElement('option'); o.textContent='扫描中…'; sel.innerHTML=''; sel.appendChild(o);
      clearTimeout(scanTimer); scanTimer=setTimeout(scan,1500); return;
    }
    const keep=sel.value||cur.ssid||'';
    sel.innerHTML='';
    for(const n of list){
      const o=document.createElement('option'); o.value=n.ssid;
      o.textContent=n.ssid+'  ('+n.rssi+' dBm'+(n.enc?' 🔒':'')+')';
      if(n.ssid===keep) o.selected=true;
      sel.appendChild(o);
    }
    if(!list.length){ const o=document.createElement('option'); o.textContent='(未扫描到网络，点刷新重试)'; sel.appendChild(o); }
  }catch(e){ msg('扫描失败: '+e, true); }
}
async function init(){
  try{
    cur=await get('/config');
    document.getElementById('ap').textContent=cur.ap||'DeskCast-xxxx';
    document.getElementById('host').value=cur.host||'';
    document.getElementById('port').value=cur.port||8098;
    await scan();
    setInterval(poll,1200);
  }catch(e){}
}
async function save(){
  const ssid=document.getElementById('ssid').value;
  const pass=document.getElementById('pass').value;
  const host=document.getElementById('host').value.trim();
  const port=document.getElementById('port').value.trim();
  if(!ssid||!host){ msg('请选择 WiFi 并填写主机 IP', true); return; }
  const fd=new FormData(); fd.append('ssid',ssid); fd.append('pass',pass); fd.append('host',host); fd.append('port',port);
  try{ await fetch('/save',{method:'POST',body:fd}); msg('已保存，正在连接 WiFi…'); }
  catch(e){ msg('保存失败: '+e, true); }
}
async function poll(){
  try{
    const s=await get('/status');
    if(s.state==='connecting') msg('正在连接 '+s.ssid_target+' …');
    else if(s.state==='connected') msg('已连接 WiFi，IP：'+s.ip+'，正在关闭热点并连接主机…');
    else if(s.state==='failed') msg(s.error||'连接失败，请检查后重试', true);
  }catch(e){}
}
init();
</script></body></html>)HTML";

static String portalStateName() {
  switch (portalState) {
    case 1: return "connecting";
    case 2: return "failed";
    case 3: return "connected";
    default: return "idle";
  }
}

static void handlePortalRoot() {
  portalServer.send(200, "text/html", String(PORTAL_HTML));
}

static void handlePortalScan() {
  // Non-blocking scan: WiFi.scanNetworks(true) runs in the background so the
  // portal stays responsive; results are cached until the next scan finishes.
  int n = WiFi.scanComplete();
  if (n >= 0) {
    JsonDocument doc;
    JsonArray arr = doc["networks"].to<JsonArray>();
    for (int i = 0; i < n && i < 24; i++) {
      String ssid = WiFi.SSID(i);
      if (ssid.length() == 0) continue;
      JsonObject o = arr.add<JsonObject>();
      o["ssid"] = ssid;
      o["rssi"] = WiFi.RSSI(i);
      o["enc"] = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
    }
    WiFi.scanDelete();
    doc["scanning"] = false;
    serializeJson(doc, scanCache);
    WiFi.scanNetworks(true);  // refresh in background for the next request
    portalServer.send(200, "application/json", scanCache);
    return;
  }
  if (n == WIFI_SCAN_RUNNING) {
    if (scanCache.length()) {
      portalServer.send(200, "application/json", scanCache);
    } else {
      portalServer.send(200, "application/json", "{\"networks\":[],\"scanning\":true}");
    }
    return;
  }
  // -2 = failed or not started yet: kick off a new scan
  WiFi.scanNetworks(true);
  portalServer.send(200, "application/json", "{\"networks\":[],\"scanning\":true}");
}

static void handlePortalConfig() {
  JsonDocument doc;
  doc["ssid"] = cfg.ssid;
  doc["host"] = cfg.host;
  doc["port"] = cfg.port;
  doc["ap"] = apSsid;
  String out;
  serializeJson(doc, out);
  portalServer.send(200, "application/json", out);
}

static void handlePortalStatus() {
  JsonDocument doc;
  doc["state"] = portalStateName();
  doc["error"] = portalError;
  doc["ip"] = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : String("");
  doc["ssid_target"] = cfg.ssid;
  doc["ap"] = apSsid;
  String out;
  serializeJson(doc, out);
  portalServer.send(200, "application/json", out);
}

static void handlePortalSave() {
  String ssid = portalServer.arg("ssid");
  String pass = portalServer.arg("pass");
  String host = portalServer.arg("host");
  String name = portalServer.arg("name");
  int port = portalServer.arg("port").toInt();
  if (port <= 0 || port > 65535) port = 8098;
  ssid.trim(); host.trim();
  if (ssid.length() == 0 || host.length() == 0) {
    portalServer.send(400, "application/json", "{\"ok\":false,\"error\":\"ssid/host required\"}");
    return;
  }
  if (name.length() == 0) name = "DeskCast";
  saveConfig(ssid, pass, host, (uint16_t)port, name);
  portalState = 1;
  portalError = "";
  portalConnectMs = millis();
  // Reconfigure STA while keeping the SoftAP alive until connection succeeds.
  WiFi.mode(WIFI_AP_STA);
  WiFi.disconnect();
  ws.disconnect();
  wsConnected = false;
  wsStarted = false;
  WiFi.begin(cfg.ssid, cfg.pass);
  Serial.printf("[PORTAL] save ssid=%s host=%s:%u\n", cfg.ssid, cfg.host, cfg.port);
  portalServer.send(200, "application/json", "{\"ok\":true}");
}

static void handlePortalNotFound() {
  // Captive portal: redirect any unknown probe to the setup page.
  portalServer.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
  portalServer.send(302, "text/plain", "");
}

// --- device HTTP server on STA interface (firmware info + OTA) ---
static WebServer deviceHttp(80);
static bool deviceHttpActive = false;
static bool deviceHttpRoutesReady = false;

static void setupDeviceHttpRoutes() {
  deviceHttp.on("/", HTTP_GET, []() {
    String s = String("{\"device\":\"DeskCast\",\"fw\":\"") + FW_VERSION + "\"}";
    deviceHttp.send(200, "application/json", s);
  });
  deviceHttp.on("/config", HTTP_GET, []() {
    JsonDocument doc;
    doc["device"] = "DeskCast";
    doc["fw"] = FW_VERSION;
    doc["name"] = cfg.name;
    doc["host"] = cfg.host;
    doc["port"] = cfg.port;
    doc["ip"] = WiFi.localIP().toString();
    String out;
    serializeJson(doc, out);
    deviceHttp.send(200, "application/json", out);
  });
  deviceHttp.on("/config", HTTP_POST, []() {
    if (!deviceHttp.hasArg("plain")) {
      deviceHttp.send(400, "application/json", "{\"ok\":false,\"error\":\"json required\"}");
      return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, deviceHttp.arg("plain"))) {
      deviceHttp.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid json\"}");
      return;
    }
    String host = String((const char *)(doc["host"] | ""));
    int port = doc["port"].isNull() ? 8098 : (int)doc["port"];
    host.trim();
    if (host.length() == 0 || host.length() >= (int)sizeof(cfg.host) || host.indexOf(' ') >= 0) {
      deviceHttp.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid host\"}");
      return;
    }
    if (port <= 0 || port > 65535) port = 8098;
    saveHostConfig(host, (uint16_t)port);
    requestWsReconnect = true;
    Serial.printf("[DEV] HTTP config saved host=%s:%u\n", cfg.host, cfg.port);
    JsonDocument out;
    out["ok"] = true;
    out["device"] = "DeskCast";
    out["fw"] = FW_VERSION;
    out["host"] = cfg.host;
    out["port"] = cfg.port;
    String body;
    serializeJson(out, body);
    deviceHttp.send(200, "application/json", body);
  });
  deviceHttp.on("/ota", HTTP_POST, []() {
    bool ok = !Update.hasError();
    if (ok) {
      Serial.println("[OTA] upload ok, restarting");
      deviceHttp.send(200, "application/json", "{\"ok\":true}");
      delay(200);
      ESP.restart();
    } else {
      deviceHttp.send(500, "application/json", "{\"ok\":false}");
    }
  }, []() {
    HTTPUpload &up = deviceHttp.upload();
    if (up.status == UPLOAD_FILE_START) {
      Serial.printf("[OTA] start %s\n", up.filename.c_str());
      if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
    } else if (up.status == UPLOAD_FILE_WRITE) {
      if (Update.write(up.buf, up.currentSize) != up.currentSize) Update.printError(Serial);
    } else if (up.status == UPLOAD_FILE_END) {
      if (Update.end(true)) Serial.printf("[OTA] received %u bytes\n", up.totalSize);
      else Update.printError(Serial);
    }
  });
}

static void startDeviceHttp() {
  if (deviceHttpActive) return;
  if (!deviceHttpRoutesReady) {
    setupDeviceHttpRoutes();
    deviceHttpRoutesReady = true;
  }
  deviceHttp.begin();
  deviceHttpActive = true;
  Serial.println("[DEV] device HTTP (OTA) listening on :80");
}

static void stopDeviceHttp() {
  if (!deviceHttpActive) return;
  deviceHttp.stop();
  deviceHttpActive = false;
  Serial.println("[DEV] device HTTP stopped");
}

static void startPortal() {
  if (portalActive) return;
  uiMode = UI_NONE;
  uiIdleShown = false;
  stopDeviceHttp();  // port 80 is shared with the device HTTP server
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apSsid.c_str());
  delay(100);
  if (!portalRoutesReady) {
    portalServer.on("/", HTTP_GET, handlePortalRoot);
    portalServer.on("/scan", HTTP_GET, handlePortalScan);
    portalServer.on("/config", HTTP_GET, handlePortalConfig);
    portalServer.on("/status", HTTP_GET, handlePortalStatus);
    portalServer.on("/save", HTTP_POST, handlePortalSave);
    portalServer.onNotFound(handlePortalNotFound);
    portalRoutesReady = true;
  }
  dnsServer.start(53, "*", WiFi.softAPIP());
  portalServer.begin();
  portalActive = true;
  portalStartMs = millis();
  scanCache = "";
  WiFi.scanNetworks(true);  // async scan for the portal dropdown
  if (portalState == 1) portalState = 0;  // stale connecting state
  Serial.printf("[PORTAL] AP=%s ip=%s\n", apSsid.c_str(), WiFi.softAPIP().toString().c_str());
  drawStatus("WiFi setup", apSsid.c_str());
}

static void closePortal() {
  if (!portalActive) return;
  uiIdleShown = false;
  dnsServer.stop();
  portalServer.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  portalActive = false;
  Serial.println("[PORTAL] AP closed");
  if (WiFi.status() == WL_CONNECTED) startDeviceHttp();
}

static void requestRefreshRect(int x, int y, int w, int h) {
  if (!wsConnected) return;
  char req[128];
  snprintf(req, sizeof(req),
           "{\"type\":\"refresh_rect\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}", x, y, w, h);
  ws.sendTXT(req);
}

static void wsEvent(WStype_t type, uint8_t *payload, size_t length);  // defined below

static void startWs() {
  if (cfg.host[0] == 0) return;
  ws.disconnect();
  ws.begin(cfg.host, cfg.port, "/ws/device");
  ws.onEvent(wsEvent);  // declared below; forward declaration needed
  ws.setReconnectInterval(3000);
  wsStarted = true;
  Serial.printf("[DEV] WS connecting to %s:%u\n", cfg.host, cfg.port);
}

// ============================================================ text / toast
static String utf8Next(const String &s, size_t &pos) {
  if (pos >= s.length()) return "";
  uint8_t c = (uint8_t)s[pos];
  size_t len = 1;
  if ((c & 0xE0) == 0xC0) len = 2;
  else if ((c & 0xF0) == 0xE0) len = 3;
  else if ((c & 0xF8) == 0xF0) len = 4;
  if (pos + len > s.length()) len = 1;
  String out = s.substring(pos, pos + len);
  pos += len;
  return out;
}

static String takeLine(const String &text, size_t &pos, int maxW) {
  String line;
  while (pos < text.length()) {
    size_t p0 = pos;
    String ch = utf8Next(text, pos);
    if (ch == "\n") break;
    String trial = line + ch;
    if (line.length() > 0 && lcd.textWidth(trial.c_str()) > maxW) {
      pos = p0;
      break;
    }
    line = trial;
  }
  return line;
}


// ============================================================ touch UI (status / WiFi)
// Top-right corner button is an overlay: while visible, tiles overlapping it are
// skipped (like the toast band). While a UI screen is open all tiles are skipped
// and a full refresh is requested after closing, so projection resumes cleanly.
static void dismissToast(const char *action);

static constexpr uint16_t uiRgb(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
static const uint16_t COL_UI_BG     = uiRgb(11, 16, 32);
static const uint16_t COL_UI_PANEL  = uiRgb(18, 26, 44);
static const uint16_t COL_UI_PANEL2 = uiRgb(28, 40, 64);
static const uint16_t COL_UI_BTN    = uiRgb(31, 79, 145);
static const uint16_t COL_UI_BORDER = uiRgb(50, 76, 118);
static const uint16_t COL_UI_TEXT   = uiRgb(230, 237, 247);
static const uint16_t COL_UI_MUTED  = uiRgb(138, 160, 191);
static const uint16_t COL_UI_ACCENT = uiRgb(76, 194, 255);
static const uint16_t COL_UI_OK     = uiRgb(61, 220, 151);
static const uint16_t COL_UI_WARN   = uiRgb(255, 180, 84);
static const uint16_t COL_UI_ERR    = uiRgb(255, 107, 107);

static const int UI_BTN_X = 384, UI_BTN_Y = 0, UI_BTN_W = 96, UI_BTN_H = 32;

static const int WIFI_SCAN_MAX = 24;
static const int WIFI_ROWS_PER_PAGE = 6;

struct WifiEntry {
  String ssid;
  int8_t rssi;
  uint8_t enc;
};
static WifiEntry wifiEntries[WIFI_SCAN_MAX];
static int wifiEntryCount = 0;
static int wifiListPage = 0;
static bool wifiScanRunning = false;
static unsigned long wifiScanStartMs = 0;

static String uiSsid;
static String uiPass;
static bool uiPassShow = false;
static bool uiKbForSsid = false;
static bool uiKbShift = false;
static bool uiKbSymbols = false;

static unsigned long wifiConnStartMs = 0;
static unsigned long uiConnLastSec = 0xFFFFFFFF;
static bool uiResultSuccess = false;
static String uiResultMsg;
static unsigned long uiResultUntilMs = 0;
static unsigned long uiResultLastSec = 0xFFFFFFFF;
static unsigned long uiIdleSecond = 0xFFFFFFFF;

static void drawWifiList();
static void drawKeyboard();
static void uiDrawResult();
static void uiDrawResultDynamic();
static void uiDrawConnecting();
static void uiDrawConnectingSec();

static const int KB_TOP = 72;
static const int KB_ROW_H = 39;
static const int KB_KEY_H = 36;
static const int CTRL_Y = 272;
static const int CTRL_H = 38;

static const char *const KB_LETTERS[5][10] = {
  {"q", "w", "e", "r", "t", "y", "u", "i", "o", "p"},
  {"a", "s", "d", "f", "g", "h", "j", "k", "l", "-"},
  {"z", "x", "c", "v", "b", "n", "m", ".", "_", "@"},
  {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
  {"#", "$", "%", "&", "*", "+", "=", "?", "!", "~"}
};
static const char *const KB_SYMBOLS[5][10] = {
  {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
  {"!", "@", "#", "$", "%", "^", "&", "*", "(", ")"},
  {"-", "_", "=", "+", "[", "]", "{", "}", ";", ":"},
  {",", ".", "/", "\\", "|", "?", "~", "\"", "'", "`"},
  {"<", ">", "$", "%", "&", "*", "+", "=", "?", "!"}
};

static bool uiHit(int tx, int ty, int x, int y, int w, int h) {
  return tx >= x && tx < x + w && ty >= y && ty < y + h;
}

static bool uiStaUp() {
  return WiFi.status() == WL_CONNECTED && WiFi.localIP()[0] != 0;
}

static bool uiFontReady() {
  lcd.setFont(&fonts::efontCN_16);
  lcd.setTextSize(1);
  lcd.setTextWrap(false);
  return true;
}

static bool uiClock(struct tm &out) {
  time_t nowSec = time(nullptr);
  if (nowSec < 1700000000) return false;
  localtime_r(&nowSec, &out);
  return true;
}

static String uiTimeText(bool withDate) {
  struct tm tm;
  if (!uiClock(tm)) return "NTP 同步中...";
  char buf[32];
  if (withDate) strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
  else strftime(buf, sizeof(buf), "%m-%d %H:%M", &tm);
  return String(buf);
}

static void uiPopLastUtf8(String &s) {
  while (s.length() > 0) {
    uint8_t c = (uint8_t)s.charAt(s.length() - 1);
    s.remove(s.length() - 1);
    if ((c & 0xC0) != 0x80) break;
  }
}

// Clip text to maxW pixels using the current font; appends ".." when cut.
static String uiClip(const String &text, int maxW) {
  String out;
  size_t pos = 0;
  while (pos < text.length()) {
    size_t p0 = pos;
    String ch = utf8Next(text, pos);
    String trial = out + ch;
    if (lcd.textWidth(trial.c_str()) > maxW) {
      pos = p0;
      break;
    }
    out = trial;
  }
  if (pos < text.length()) {
    while (out.length() > 0 && lcd.textWidth((out + "..").c_str()) > maxW) uiPopLastUtf8(out);
    out += "..";
  }
  return out;
}

// Keep the tail visible (for text fields); prefix ".." when cut.
static String uiClipTail(const String &text, int maxW) {
  if (lcd.textWidth(text.c_str()) <= maxW) return text;
  const String dots = "..";
  int maxContentW = maxW - lcd.textWidth(dots.c_str());
  int start = 0;
  while (start < (int)text.length()) {
    String sub = text.substring(start);
    if (lcd.textWidth(sub.c_str()) <= maxContentW) break;
    size_t p = start;
    utf8Next(text, p);
    start = (int)p;
  }
  return dots + text.substring(start);
}

static void uiButton(int x, int y, int w, int h, const String &label, uint16_t bg, uint16_t fg) {
  lcd.fillRect(x, y, w, h, bg);
  lcd.drawRect(x, y, w, h, COL_UI_BORDER);
  lcd.setFont(&fonts::efontCN_16);
  lcd.setTextSize(1);
  int tw = lcd.textWidth(label.c_str());
  lcd.setTextColor(fg, bg);
  lcd.setCursor(x + (w - tw) / 2, y + (h - 16) / 2 + 1);
  lcd.print(label);
}

static void uiKV(int x, int y, int labelW, const String &label, const String &value,
                 uint16_t valueColor, uint16_t bg) {
  lcd.setFont(&fonts::efontCN_16);
  lcd.setTextSize(1);
  lcd.setTextWrap(false);
  lcd.setTextColor(COL_UI_MUTED, bg);
  lcd.setCursor(x, y);
  lcd.print(label);
  lcd.setTextColor(valueColor, bg);
  lcd.setCursor(x + labelW, y);
  lcd.print(uiClip(value, SCR_W - (x + labelW) - 10));
}

static bool uiCornerVisible() {
  return uiMode == UI_NONE && !toastActive && !portalActive;
}

static void drawCornerButton() {
  if (!uiCornerVisible()) return;
  lcd.startWrite();
  lcd.fillRect(UI_BTN_X, UI_BTN_Y, UI_BTN_W, UI_BTN_H, COL_UI_PANEL);
  lcd.fillRect(UI_BTN_X, UI_BTN_Y + UI_BTN_H - 2, UI_BTN_W, 2, COL_UI_ACCENT);
  lcd.setFont(&fonts::efontCN_16);
  lcd.setTextSize(1);
  lcd.setTextWrap(false);
  String label = "WiFi 设置";
  int tw = lcd.textWidth(label.c_str());
  lcd.setTextColor(COL_UI_TEXT, COL_UI_PANEL);
  lcd.setCursor(UI_BTN_X + (UI_BTN_W - tw) / 2, UI_BTN_Y + 7);
  lcd.print(label);
  lcd.endWrite();
}

static bool uiTileBlocked(int col, int row) {
  if (uiMode != UI_NONE) return true;
  int x = col * TILE, y = row * TILE;
  if (toastActive && y < TOAST_H) return true;
  if (uiCornerVisible() && x + TILE > UI_BTN_X && y < UI_BTN_H) return true;
  return false;
}

// ---------------------------------------------------------------- idle screen
static void uiDrawIdleStatus(bool full) {
  lcd.startWrite();
  uiFontReady();
  if (full) {
    lcd.fillScreen(COL_UI_BG);
    lcd.fillRect(0, 0, SCR_W, 36, COL_UI_PANEL);
    lcd.setTextColor(COL_UI_TEXT, COL_UI_PANEL);
    lcd.setCursor(12, 10);
    lcd.print("DeskCast");
    lcd.setCursor(13, 10);
    lcd.print("DeskCast");
    lcd.setTextColor(COL_UI_MUTED, COL_UI_PANEL);
    lcd.setCursor(92, 10);
    lcd.print(FW_VERSION);
    lcd.setTextColor(COL_UI_MUTED, COL_UI_BG);
    lcd.setCursor(16, 204);
    lcd.print("点右上角「WiFi 设置」切换网络/查看状态");
    lcd.setCursor(16, 232);
    lcd.print("长按 BOOT 2.5 秒可打开网页配网");
    lcd.setCursor(16, 260);
    lcd.print("WiFi 仅支持 2.4GHz");
    drawCornerButton();
  }
  for (int i = 0; i < 4; i++) {
    lcd.fillRect(8, 49 + i * 30, SCR_W - 16, 22, COL_UI_BG);
  }
  bool staUp = uiStaUp();
  String hostLine = String(cfg.host) + ":" + String(cfg.port);
  if (staUp) hostLine += wsConnected ? "  WS 已连接" : "  WS 连接中";
  else hostLine += "  等待 WiFi";
  uiKV(14, 52, 70, "时间", uiTimeText(true), COL_UI_TEXT, COL_UI_BG);
  uiKV(14, 82, 70, "WiFi",
       staUp ? String(cfg.ssid) + "  " + String(WiFi.RSSI()) + " dBm"
             : String("未连接（") + cfg.ssid + "）",
       staUp ? COL_UI_OK : COL_UI_WARN, COL_UI_BG);
  uiKV(14, 112, 70, "IP", staUp ? WiFi.localIP().toString() : String("-"),
       staUp ? COL_UI_ACCENT : COL_UI_MUTED, COL_UI_BG);
  uiKV(14, 142, 70, "主机", hostLine, wsConnected ? COL_UI_OK : COL_UI_MUTED, COL_UI_BG);
  lcd.endWrite();
}

// --------------------------------------------------------------- status menu
static void uiDrawStatusMenu() {
  lcd.startWrite();
  uiFontReady();
  lcd.fillScreen(COL_UI_BG);
  lcd.fillRect(0, 0, SCR_W, 38, COL_UI_PANEL);
  lcd.setTextColor(COL_UI_TEXT, COL_UI_PANEL);
  lcd.setCursor(14, 11);
  lcd.print("设备状态");
  String tm = uiTimeText(false);
  int tw = lcd.textWidth(tm.c_str());
  lcd.setTextColor(COL_UI_MUTED, COL_UI_PANEL);
  lcd.setCursor(SCR_W - 14 - tw, 11);
  lcd.print(tm);
  bool staUp = uiStaUp();
  String hostLine = String(cfg.host) + ":" + String(cfg.port) + "  WS " +
                    (wsConnected ? "已连接" : (staUp ? "连接中" : "未连接"));
  uiKV(14, 52, 70, "WiFi",
       staUp ? String(cfg.ssid) + "  (" + String(WiFi.RSSI()) + " dBm)" : String("未连接"),
       staUp ? COL_UI_OK : COL_UI_WARN, COL_UI_BG);
  uiKV(14, 80, 70, "IP", staUp ? WiFi.localIP().toString() : String("-"),
       staUp ? COL_UI_ACCENT : COL_UI_MUTED, COL_UI_BG);
  uiKV(14, 108, 70, "主机", hostLine, wsConnected ? COL_UI_OK : COL_UI_WARN, COL_UI_BG);
  uiKV(14, 136, 70, "时间", uiTimeText(true), COL_UI_TEXT, COL_UI_BG);
  uiKV(14, 164, 70, "固件",
       String(FW_VERSION) + "  内存 " + String(ESP.getFreeHeap() / 1024) + "KB  触摸 " +
       (touchCalibrated ? "已校准" : "未校准"),
       COL_UI_TEXT, COL_UI_BG);
  lcd.setTextColor(COL_UI_MUTED, COL_UI_BG);
  lcd.setCursor(14, 194);
  lcd.print("点下方按钮切换网络或重新校准触摸");
  uiButton(12, 224, 224, 42, "切换 WiFi", COL_UI_BTN, COL_UI_TEXT);
  uiButton(244, 224, 224, 42, "触摸校准", COL_UI_PANEL2, COL_UI_TEXT);
  uiButton(12, 274, 456, 38, "关闭返回", COL_UI_PANEL2, COL_UI_TEXT);
  lcd.endWrite();
}

// -------------------------------------------------------------- WiFi list UI
static int wifiPages() {
  if (wifiEntryCount <= 0) return 1;
  return (wifiEntryCount + WIFI_ROWS_PER_PAGE - 1) / WIFI_ROWS_PER_PAGE;
}

static void uiRestoreWifiAfterScan();

static void uiRestoreWifiAfterScan() {
  if (uiMode == UI_WIFI_CONNECT || uiMode == UI_WIFI_RESULT || uiMode == UI_WIFI_PASS) return;
  if (uiStaUp() || cfg.ssid[0] == 0) return;
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  WiFi.begin(cfg.ssid, cfg.pass);
  Serial.println("[UI] reconnect saved WiFi after scan");
}

// Synchronous scan while STA is disconnected: the async path is unreliable
// on this core when the connection/WS is active (long scan + dropped link).
// The list screen is drawn first so the user sees "正在扫描" during the ~3s.
static void uiStartWifiScan() {
  wifiEntryCount = 0;
  wifiListPage = 0;
  wifiScanRunning = true;
  wifiScanStartMs = millis();
  drawWifiList();
  if (WiFi.status() == WL_CONNECTED || wsStarted || deviceHttpActive) {
    stopDeviceHttp();
    ws.disconnect();
    wsConnected = false;
    wsStarted = false;
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    unsigned long t0 = millis();
    while (WiFi.status() == WL_CONNECTED && millis() - t0 < 200) delay(5);
  }
  WiFi.scanDelete();
  Serial.println("[UI] WiFi scan started");
  int16_t n = WiFi.scanNetworks(false, false, false, 150);
  wifiEntryCount = 0;
  if (n > 0) {
    for (int i = 0; i < n; i++) {
      String ssid = WiFi.SSID(i);
      if (ssid.length() == 0) continue;
      int8_t rssi = (int8_t)WiFi.RSSI(i);
      uint8_t enc = (uint8_t)WiFi.encryptionType(i);
      int found = -1;
      for (int j = 0; j < wifiEntryCount; j++) {
        if (wifiEntries[j].ssid == ssid) { found = j; break; }
      }
      if (found >= 0) {
        if (rssi > wifiEntries[found].rssi) {
          wifiEntries[found].rssi = rssi;
          wifiEntries[found].enc = enc;
        }
        continue;
      }
      if (wifiEntryCount >= WIFI_SCAN_MAX) continue;
      wifiEntries[wifiEntryCount].ssid = ssid;
      wifiEntries[wifiEntryCount].rssi = rssi;
      wifiEntries[wifiEntryCount].enc = enc;
      wifiEntryCount++;
    }
    for (int i = 1; i < wifiEntryCount; i++) {
      WifiEntry key = wifiEntries[i];
      int j = i - 1;
      while (j >= 0 && wifiEntries[j].rssi < key.rssi) {
        wifiEntries[j + 1] = wifiEntries[j];
        j--;
      }
      wifiEntries[j + 1] = key;
    }
  }
  wifiScanRunning = false;
  WiFi.scanDelete();
  Serial.printf("[UI] WiFi scan done: raw=%d networks=%d (%lu ms)\n", n, wifiEntryCount,
                (unsigned long)(millis() - wifiScanStartMs));
  drawWifiList();
  uiRestoreWifiAfterScan();
}

static void drawWifiList() {
  lcd.startWrite();
  uiFontReady();
  lcd.fillScreen(COL_UI_BG);
  lcd.fillRect(0, 0, SCR_W, 44, COL_UI_PANEL);
  lcd.setTextColor(COL_UI_TEXT, COL_UI_PANEL);
  lcd.setCursor(12, 12);
  String title = "选择 WiFi";
  if (wifiEntryCount > 0) title += "  " + String(wifiListPage + 1) + "/" + String(wifiPages());
  lcd.print(title);
  uiButton(324, 6, 70, 32, "刷新", COL_UI_BTN, COL_UI_TEXT);
  uiButton(402, 6, 70, 32, "关闭", COL_UI_PANEL2, COL_UI_TEXT);

  if (wifiScanRunning) {
    lcd.setTextColor(COL_UI_ACCENT, COL_UI_BG);
    lcd.setCursor(24, 126);
    lcd.print("正在扫描 2.4G WiFi...");
    lcd.setTextColor(COL_UI_MUTED, COL_UI_BG);
    lcd.setCursor(24, 156);
    lcd.print("请稍候（约 2-4 秒）");
  } else if (wifiEntryCount == 0) {
    lcd.setTextColor(COL_UI_WARN, COL_UI_BG);
    lcd.setCursor(24, 126);
    lcd.print("没有找到 2.4G WiFi");
    lcd.setTextColor(COL_UI_MUTED, COL_UI_BG);
    lcd.setCursor(24, 156);
    lcd.print("点「刷新」重试，或「手动输入」");
  } else {
    bool connected = uiStaUp();
    int start = wifiListPage * WIFI_ROWS_PER_PAGE;
    for (int i = 0; i < WIFI_ROWS_PER_PAGE && start + i < wifiEntryCount; i++) {
      int idx = start + i;
      int y = 54 + i * 38;
      bool cur = connected && wifiEntries[idx].ssid == String(cfg.ssid);
      uint16_t bg = cur ? COL_UI_PANEL2 : COL_UI_PANEL;
      lcd.fillRect(8, y, 34, 6, bg);
      lcd.drawRect(8, y, 34, 6, cur ? COL_UI_OK : COL_UI_BORDER);
      lcd.setTextColor(COL_UI_TEXT, bg);
      lcd.setCursor(16, y + 9);
      lcd.print(uiClip(wifiEntries[idx].ssid, 270));
      lcd.setTextColor(COL_UI_MUTED, bg);
      lcd.setCursor(300, y + 9);
      lcd.print(String(wifiEntries[idx].rssi) + "dBm");
      lcd.setTextColor(cur ? COL_UI_OK : COL_UI_MUTED, bg);
      lcd.setCursor(402, y + 9);
      lcd.print(cur ? "当前" : (wifiEntries[idx].enc == WIFI_AUTH_OPEN ? "开放" : "加密"));
    }
  }
  uiButton(8, 284, 96, 32, "上一页", COL_UI_PANEL2, COL_UI_TEXT);
  uiButton(108, 284, 96, 32, "下一页", COL_UI_PANEL2, COL_UI_TEXT);
  uiButton(212, 284, 120, 32, "手动输入", COL_UI_BTN, COL_UI_TEXT);
  uiButton(340, 284, 132, 32, "返回", COL_UI_PANEL2, COL_UI_TEXT);
  lcd.endWrite();
}

// ------------------------------------------------------------ password keyboard
static void uiDrawKeyLabel(int r, int c, bool withBg) {
  int x = c * 48 + 1;
  int y = KB_TOP + r * KB_ROW_H + 1;
  const char *const (*rows)[10] = uiKbSymbols ? KB_SYMBOLS : KB_LETTERS;
  String label = rows[r][c];
  if (!uiKbSymbols && r < 3 && uiKbShift) label.toUpperCase();
  if (withBg) {
    lcd.fillRect(x, y, KB_KEY_H - 2, 4, COL_UI_BTN);
    lcd.drawRect(x, y, KB_KEY_H - 2, 4, COL_UI_BORDER);
  } else {
    // Clear only the glyph area; key background/border stay untouched.
    lcd.fillRect(x + 8, y + 7, 30, 20, COL_UI_BTN);
  }
  int tw = lcd.textWidth(label.c_str());
  lcd.setTextColor(COL_UI_TEXT, COL_UI_BTN);
  lcd.setCursor(x + (46 - tw) / 2, y + (KB_KEY_H - 2 - 16) / 2 + 1);
  lcd.print(label);
}

static void uiDrawKeyboardField() {
  lcd.startWrite();
  lcd.fillRect(8, 464, 30, 5, COL_UI_PANEL2);
  lcd.drawRect(8, 464, 30, 5, COL_UI_BORDER);
  String &target = uiKbForSsid ? uiSsid : uiPass;
  String shown;
  if (uiKbForSsid || uiPassShow) {
    shown = target;
  } else {
    for (size_t i = 0; i < target.length(); i++) shown += '*';
  }
  shown += "|";
  lcd.setTextColor(COL_UI_TEXT, COL_UI_PANEL2);
  lcd.setCursor(14, 45);
  lcd.print(uiClipTail(shown, 448));
  lcd.endWrite();
}

static void uiDrawKeyboardControls() {
  uiButton(2, CTRL_Y, 68, CTRL_H, "取消", COL_UI_PANEL2, COL_UI_TEXT);
  uiButton(72, CTRL_Y, 72, CTRL_H, uiKbSymbols ? "ABC" : "123",
           uiKbSymbols ? COL_UI_BTN : COL_UI_PANEL2, COL_UI_TEXT);
  uiButton(146, CTRL_Y, 72, CTRL_H, "Shift", uiKbShift ? COL_UI_OK : COL_UI_PANEL2,
           uiKbShift ? COL_UI_BG : COL_UI_TEXT);
  uiButton(220, CTRL_Y, 126, CTRL_H, "空格", COL_UI_BTN, COL_UI_TEXT);
  uiButton(348, CTRL_Y, 62, CTRL_H, "删除", COL_UI_PANEL2, COL_UI_TEXT);
  uiButton(412, CTRL_Y, 66, CTRL_H, "确定", COL_UI_ACCENT, COL_UI_BG);
}

static void drawKeyboard() {
  uiFontReady();
  lcd.startWrite();
  lcd.fillScreen(COL_UI_BG);
  lcd.fillRect(0, 0, SCR_W, 34, COL_UI_PANEL);
  lcd.setTextColor(COL_UI_TEXT, COL_UI_PANEL);
  lcd.setCursor(12, 9);
  if (uiKbForSsid) lcd.print("输入 WiFi 名称");
  else lcd.print(uiClip(String("密码: ") + uiSsid, 300));
  if (!uiKbForSsid) uiButton(398, 4, 74, 26, uiPassShow ? "隐藏" : "显示", COL_UI_PANEL2, COL_UI_TEXT);
  uiDrawKeyboardField();
  for (int r = 0; r < 5; r++) {
    for (int c = 0; c < 10; c++) uiDrawKeyLabel(r, c, true);
  }
  uiDrawKeyboardControls();
  lcd.endWrite();
}

// Shift changes only letter rows 0..2; 123/ABC changes every key label.
static void uiRedrawKeyboardLayout() {
  lcd.startWrite();
  if (uiKbSymbols) {
    for (int r = 0; r < 5; r++) {
      for (int c = 0; c < 10; c++) uiDrawKeyLabel(r, c, false);
    }
  } else {
    for (int r = 0; r < 3; r++) {
      for (int c = 0; c < 10; c++) uiDrawKeyLabel(r, c, false);
    }
  }
  uiButton(72, CTRL_Y, 72, CTRL_H, uiKbSymbols ? "ABC" : "123",
           uiKbSymbols ? COL_UI_BTN : COL_UI_PANEL2, COL_UI_TEXT);
  uiButton(146, CTRL_Y, 72, CTRL_H, "Shift", uiKbShift ? COL_UI_OK : COL_UI_PANEL2,
           uiKbShift ? COL_UI_BG : COL_UI_TEXT);
  lcd.endWrite();
}

static void uiRedrawKeyboardShowField() {
  lcd.startWrite();
  lcd.fillRect(396, 2, 80, 30, COL_UI_PANEL);
  if (!uiKbForSsid) uiButton(398, 4, 74, 26, uiPassShow ? "隐藏" : "显示", COL_UI_PANEL2, COL_UI_TEXT);
  uiDrawKeyboardField();
  lcd.endWrite();
}

// -------------------------------------------------------------- connect screen
static void uiDrawConnecting() {
  lcd.startWrite();
  uiFontReady();
  lcd.fillScreen(COL_UI_BG);
  lcd.fillRect(0, 0, SCR_W, 40, COL_UI_PANEL);
  lcd.setTextColor(COL_UI_TEXT, COL_UI_PANEL);
  lcd.setCursor(14, 12);
  lcd.print("连接 WiFi");
  uiKV(14, 72, 70, "网络", uiSsid, COL_UI_TEXT, COL_UI_BG);
  uiKV(14, 108, 70, "状态", "正在连接...", COL_UI_ACCENT, COL_UI_BG);
  lcd.setTextColor(COL_UI_MUTED, COL_UI_BG);
  lcd.setCursor(14, 184);
  lcd.print("仅支持 2.4GHz WiFi，最多等待 15 秒");
  uiButton(170, 244, 140, 46, "取消", COL_UI_PANEL2, COL_UI_TEXT);
  uiConnLastSec = 0xFFFFFFFF;
  lcd.endWrite();
}

static void uiDrawConnectingSec() {
  lcd.startWrite();
  uiFontReady();
  lcd.fillRect(0, 139, SCR_W, 24, COL_UI_BG);
  unsigned long sec = (millis() - wifiConnStartMs) / 1000;
  lcd.setTextColor(COL_UI_MUTED, COL_UI_BG);
  lcd.setCursor(14, 142);
  lcd.print("已等待");
  lcd.setTextColor(COL_UI_ACCENT, COL_UI_BG);
  lcd.setCursor(84, 142);
  lcd.print(String(sec) + " 秒...");
  lcd.endWrite();
}

static void uiStartWifiConnect() {
  Serial.printf("[UI] WiFi connect ssid=%s\n", uiSsid.c_str());
  stopDeviceHttp();
  ws.disconnect();
  wsConnected = false;
  wsStarted = false;
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(30);
  WiFi.begin(uiSsid.c_str(), uiPass.c_str());
  wifiConnStartMs = millis();
  uiMode = UI_WIFI_CONNECT;
  uiConnLastSec = 0xFFFFFFFF;
  uiDrawConnecting();
  uiDrawConnectingSec();
}

// --------------------------------------------------------------- result screen
static void uiFieldRow(int y, const String &label, const String &value, uint16_t vcol, bool erase) {
  lcd.setFont(&fonts::efontCN_16);
  lcd.setTextSize(1);
  lcd.setTextWrap(false);
  if (erase) lcd.fillRect(0, y - 3, SCR_W, 22, COL_UI_BG);
  lcd.setTextColor(COL_UI_MUTED, COL_UI_BG);
  lcd.setCursor(16, y);
  lcd.print(label);
  lcd.setTextColor(vcol, COL_UI_BG);
  lcd.setCursor(88, y);
  lcd.print(uiClip(value, SCR_W - 88 - 12));
}

static void uiDrawResultDynamic() {
  lcd.startWrite();
  bool staUp = uiStaUp();
  String hostLine = String(cfg.host) + ":" + String(cfg.port) + "  WS " +
                    (wsConnected ? "已连接" : (staUp ? "连接中" : "未连接"));
  uiFieldRow(152, "主机", hostLine, wsConnected ? COL_UI_OK : COL_UI_WARN, true);
  uiFieldRow(182, "时间", uiTimeText(true), COL_UI_TEXT, true);
  lcd.endWrite();
}

static void uiDrawResult() {
  lcd.startWrite();
  uiFontReady();
  lcd.fillScreen(COL_UI_BG);
  lcd.fillRect(0, 0, SCR_W, 44, COL_UI_PANEL);
  lcd.setTextColor(uiResultSuccess ? COL_UI_OK : COL_UI_ERR, COL_UI_PANEL);
  lcd.setCursor(16, 13);
  lcd.print(uiResultSuccess ? "WiFi 已连接" : "WiFi 连接失败");
  if (uiResultSuccess) {
    bool staUp = uiStaUp();
    uiFieldRow(62, "网络", uiSsid, COL_UI_TEXT, false);
    uiFieldRow(92, "IP", staUp ? WiFi.localIP().toString() : String("-"), COL_UI_ACCENT, false);
    uiFieldRow(122, "信号", staUp ? String(WiFi.RSSI()) + " dBm" : String("-"), COL_UI_TEXT, false);
    lcd.setFont(&fonts::efontCN_16);
    lcd.setTextSize(1);
    lcd.setTextWrap(false);
    lcd.setTextColor(COL_UI_MUTED, COL_UI_BG);
    lcd.setCursor(16, 218);
    lcd.print(String("固件 ") + FW_VERSION + " · 点「完成」返回投屏");
    uiButton(130, 248, 220, 46, "完成", COL_UI_ACCENT, COL_UI_BG);
    uiDrawResultDynamic();
    uiResultLastSec = 0xFFFFFFFF;
  } else {
    uiFieldRow(62, "网络", uiSsid, COL_UI_TEXT, false);
    lcd.setFont(&fonts::efontCN_16);
    lcd.setTextSize(1);
    lcd.setTextWrap(false);
    lcd.setTextColor(COL_UI_ERR, COL_UI_BG);
    lcd.setCursor(16, 104);
    lcd.print(uiClip(uiResultMsg, 448));
    lcd.setTextColor(COL_UI_MUTED, COL_UI_BG);
    lcd.setCursor(16, 158);
    lcd.print("旧网络配置保持不变，关闭后会自动重试旧网络");
    lcd.setCursor(16, 190);
    lcd.print(String("固件 ") + FW_VERSION);
    uiButton(12, 246, 140, 44, "重试", COL_UI_ACCENT, COL_UI_BG);
    uiButton(168, 246, 144, 44, "其他 WiFi", COL_UI_BTN, COL_UI_TEXT);
    uiButton(328, 246, 140, 44, "关闭", COL_UI_PANEL2, COL_UI_TEXT);
  }
  lcd.endWrite();
}

static void uiClose() {
  uiMode = UI_NONE;
  uiIdleShown = false;
  wifiScanRunning = false;
  WiFi.scanDelete();
  Serial.println("[UI] closed");
  if (wsConnected) {
    requestRefreshRect(0, 0, SCR_W, SCR_H);
    drawCornerButton();
  } else if (!wifiScanRunning && !uiStaUp() && cfg.ssid[0]) {
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    WiFi.begin(cfg.ssid, cfg.pass);
    Serial.println("[UI] reconnect saved WiFi");
  }
}

// ------------------------------------------------------------------ tap routes
static void uiHandleStatusTap(int tx, int ty) {
  if (uiHit(tx, ty, 12, 224, 224, 42)) {
    uiMode = UI_WIFI_LIST;
    uiStartWifiScan();
  } else if (uiHit(tx, ty, 244, 224, 224, 42)) {
    uiMode = UI_NONE;
    uiIdleShown = false;
    requestTouchCalibration = true;
    Serial.println("[UI] touch calibration requested");
  } else if (uiHit(tx, ty, 12, 274, 456, 38)) {
    uiClose();
  }
}

static void uiOpenWifiPassword() {
  uiPass = "";
  uiPassShow = false;
  uiKbForSsid = false;
  uiKbShift = false;
  uiKbSymbols = false;
  uiMode = UI_WIFI_PASS;
  drawKeyboard();
}

static void uiHandleWifiListTap(int tx, int ty) {
  if (uiHit(tx, ty, 324, 6, 70, 32)) {
    uiStartWifiScan();
    return;
  }
  if (uiHit(tx, ty, 402, 6, 70, 32)) {
    uiClose();
    return;
  }
  if (wifiScanRunning) {
    if (uiHit(tx, ty, 340, 284, 132, 32)) uiClose();
    return;
  }
  if (uiHit(tx, ty, 8, 284, 96, 32)) {
    if (wifiListPage > 0) wifiListPage--;
    drawWifiList();
    return;
  }
  if (uiHit(tx, ty, 108, 284, 96, 32)) {
    if (wifiListPage + 1 < wifiPages()) wifiListPage++;
    drawWifiList();
    return;
  }
  if (uiHit(tx, ty, 212, 284, 120, 32)) {
    uiSsid = "";
    uiKbForSsid = true;
    uiKbShift = false;
    uiKbSymbols = false;
    uiMode = UI_WIFI_PASS;
    drawKeyboard();
    return;
  }
  if (uiHit(tx, ty, 340, 284, 132, 32)) {
    uiClose();
    return;
  }
  int start = wifiListPage * WIFI_ROWS_PER_PAGE;
  for (int i = 0; i < WIFI_ROWS_PER_PAGE && start + i < wifiEntryCount; i++) {
    int y = 54 + i * 38;
    if (uiHit(tx, ty, 8, y, 464, 34)) {
      uiSsid = wifiEntries[start + i].ssid;
      Serial.printf("[UI] WiFi selected ssid=%s\n", uiSsid.c_str());
      if (wifiEntries[start + i].enc == WIFI_AUTH_OPEN) {
        uiPass = "";
        uiStartWifiConnect();
      } else {
        uiOpenWifiPassword();
      }
      return;
    }
  }
}

static void uiHandleKeyboardTap(int tx, int ty) {
  String &target = uiKbForSsid ? uiSsid : uiPass;
  size_t maxLen = uiKbForSsid ? 32 : 63;
  if (!uiKbForSsid && uiHit(tx, ty, 398, 4, 74, 26)) {
    uiPassShow = !uiPassShow;
    uiRedrawKeyboardShowField();
    return;
  }
  if (uiHit(tx, ty, 2, CTRL_Y, 68, CTRL_H)) {
    uiMode = UI_WIFI_LIST;
    drawWifiList();
    return;
  }
  if (uiHit(tx, ty, 72, CTRL_Y, 72, CTRL_H)) {
    uiKbSymbols = !uiKbSymbols;
    uiRedrawKeyboardLayout();
    return;
  }
  if (uiHit(tx, ty, 146, CTRL_Y, 72, CTRL_H)) {
    uiKbShift = !uiKbShift;
    uiRedrawKeyboardLayout();
    return;
  }
  if (uiHit(tx, ty, 220, CTRL_Y, 126, CTRL_H)) {
    if (target.length() < maxLen) target += " ";
    uiDrawKeyboardField();
    return;
  }
  if (uiHit(tx, ty, 348, CTRL_Y, 62, CTRL_H)) {
    if (target.length() > 0) target.remove(target.length() - 1);
    uiDrawKeyboardField();
    return;
  }
  if (uiHit(tx, ty, 412, CTRL_Y, 66, CTRL_H)) {
    if (uiKbForSsid) {
      uiSsid.trim();
      if (uiSsid.length() == 0) return;
      uiOpenWifiPassword();
    } else {
      uiStartWifiConnect();
    }
    return;
  }
  if (ty >= KB_TOP && ty < KB_TOP + 5 * KB_ROW_H) {
    int r = (ty - KB_TOP) / KB_ROW_H;
    int c = tx / 48;
    if (r < 0 || r >= 5 || c < 0 || c >= 10) return;
    const char *const (*rows)[10] = uiKbSymbols ? KB_SYMBOLS : KB_LETTERS;
    String k = rows[r][c];
    if (!uiKbSymbols && r < 3 && uiKbShift) k.toUpperCase();
    if (target.length() + k.length() <= maxLen) {
      target += k;
      uiDrawKeyboardField();
    }
  }
}

static void uiHandleConnectTap(int tx, int ty) {
  if (uiHit(tx, ty, 170, 244, 140, 46)) {
    WiFi.disconnect();
    Serial.println("[UI] WiFi connect cancelled");
    uiMode = UI_WIFI_LIST;
    uiStartWifiScan();
  }
}

static void uiHandleResultTap(int tx, int ty) {
  if (uiResultSuccess) {
    if (uiHit(tx, ty, 130, 248, 220, 46)) uiClose();
    return;
  }
  if (uiHit(tx, ty, 12, 246, 140, 44)) {
    Serial.println("[UI] WiFi retry");
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    WiFi.begin(uiSsid.c_str(), uiPass.c_str());
    wifiConnStartMs = millis();
    uiMode = UI_WIFI_CONNECT;
    uiDrawConnecting();
    uiDrawConnectingSec();
  } else if (uiHit(tx, ty, 168, 246, 144, 44)) {
    uiMode = UI_WIFI_LIST;
    uiStartWifiScan();
  } else if (uiHit(tx, ty, 328, 246, 140, 44)) {
    uiClose();
  }
}

static void uiHandleTap(int tx, int ty) {
  if (uiMode == UI_STATUS) uiHandleStatusTap(tx, ty);
  else if (uiMode == UI_WIFI_LIST) uiHandleWifiListTap(tx, ty);
  else if (uiMode == UI_WIFI_PASS) uiHandleKeyboardTap(tx, ty);
  else if (uiMode == UI_WIFI_CONNECT) uiHandleConnectTap(tx, ty);
  else if (uiMode == UI_WIFI_RESULT) uiHandleResultTap(tx, ty);
}

static void handleTouchTap(int tx, int ty) {
  if (uiMode != UI_NONE) {
    uiHandleTap(tx, ty);
    return;
  }
  if (toastActive) {
    dismissToast("dismissed");
    return;
  }
  if (uiCornerVisible() && uiHit(tx, ty, UI_BTN_X - 28, UI_BTN_Y, UI_BTN_W + 28, UI_BTN_H + 20)) {
    Serial.println("[UI] open status menu");
    uiMode = UI_STATUS;
    uiIdleShown = false;
    uiDrawStatusMenu();
  }
}

static void handleTouchTapTimed(int tx, int ty) {
  unsigned long t0 = millis();
  handleTouchTap(tx, ty);
  unsigned long dt = millis() - t0;
  if (dt >= 5) Serial.printf("[UI] redraw %lu ms\n", dt);
}

// ---------------------------------------------------------------- periodic UI
static void uiTick(unsigned long now, bool staUp) {
  if (uiMode == UI_WIFI_CONNECT) {
    if (staUp) {
      saveWifiConfig(uiSsid, uiPass);
      Serial.printf("[UI] WiFi connected ssid=%s ip=%s\n", uiSsid.c_str(),
                    WiFi.localIP().toString().c_str());
      uiResultSuccess = true;
      uiResultMsg = "";
      uiMode = UI_WIFI_RESULT;
      uiResultUntilMs = now + 5000;
      uiDrawResult();
    } else if (now - wifiConnStartMs > 15000) {
      WiFi.disconnect();
      Serial.println("[UI] WiFi connect timeout");
      uiResultSuccess = false;
      uiResultMsg = "连接超时：检查密码或信号（仅支持 2.4GHz）";
      uiMode = UI_WIFI_RESULT;
      uiDrawResult();
    } else {
      unsigned long sec = (now - wifiConnStartMs) / 1000;
      if (sec != uiConnLastSec) {
        uiConnLastSec = sec;
        uiDrawConnectingSec();
      }
    }
  } else if (uiMode == UI_WIFI_RESULT) {
    if (uiResultSuccess) {
      unsigned long sec = now / 1000;
      if (sec != uiResultLastSec) {
        uiResultLastSec = sec;
        uiDrawResultDynamic();
      }
      if ((long)(now - uiResultUntilMs) >= 0) uiClose();
    }
  } else if (uiMode == UI_NONE) {
    bool idle = !portalActive && !toastActive && !wsConnected;
    if (idle) {
      if (!uiIdleShown) {
        uiDrawIdleStatus(true);
        uiIdleShown = true;
        uiIdleSecond = now / 1000;
      } else if (now / 1000 != uiIdleSecond) {
        uiIdleSecond = now / 1000;
        uiDrawIdleStatus(false);
      }
    } else {
      uiIdleShown = false;
    }
  }
}

static void showToast(const char *id, const char *app, const char *title,
                      const char *body, const char *priority, int ttlMs) {
  strlcpy(toastId, id, sizeof(toastId));
  strlcpy(toastApp, app, sizeof(toastApp));
  strlcpy(toastTitle, title, sizeof(toastTitle));
  strlcpy(toastBody, body, sizeof(toastBody));

  const bool high = (strcmp(priority, "high") == 0);
  const uint16_t bg = high ? COL_TOAST_BG_HI : COL_TOAST_BG;
  const uint16_t accent = high ? COL_TOAST_ACC_HI : COL_TOAST_ACCENT;

  lcd.setTextWrap(false);
  lcd.fillRect(0, 0, SCR_W, TOAST_H, bg);
  lcd.fillRect(0, TOAST_H - 2, SCR_W, 2, accent);

  lcd.setFont(&fonts::efontCN_16);

  lcd.setTextColor(COL_TOAST_MUTED, bg);
  lcd.setCursor(12, 4);
  lcd.print(toastApp);
  lcd.setCursor(360, 4);
  lcd.setTextColor(high ? accent : COL_TOAST_MUTED, bg);
  lcd.print(high ? "重要" : "通知");

  // title: draw twice with a 1px offset for a faux-bold look
  lcd.setTextColor(TFT_WHITE, bg);
  String tstr(toastTitle);
  size_t tp = 0;
  String tline = takeLine(tstr, tp, 448);
  if (tp < tstr.length()) tline += "...";
  lcd.setCursor(12, 24);
  lcd.print(tline);
  lcd.setCursor(13, 24);
  lcd.print(tline);

  String bstr(toastBody);
  size_t bp = 0;
  lcd.setTextColor(0xDEDB, bg);
  for (int i = 0; i < 2 && bp < bstr.length(); i++) {
    String bline = takeLine(bstr, bp, 456);
    if (bline.length() == 0) break;
    lcd.setCursor(12, 46 + i * 20);
    lcd.print(bline);
  }

  toastActive = true;
  toastUntilMs = millis() + (unsigned long)ttlMs;
  Serial.printf("[DEV] toast shown: app=%s title=%s high=%d ttl=%d heap=%u\n",
                toastApp, toastTitle, high ? 1 : 0, ttlMs, (unsigned)ESP.getFreeHeap());
}

static void dismissToast(const char *action) {
  if (!toastActive) return;
  toastActive = false;
  if (wsConnected) {
    char ack[96];
    snprintf(ack, sizeof(ack), "{\"type\":\"notify_ack\",\"id\":\"%s\",\"action\":\"%s\"}", toastId, action);
    ws.sendTXT(ack);
    requestRefreshRect(0, 0, SCR_W, TOAST_H);
  }
  Serial.printf("[DEV] toast dismissed (%s)\n", action);
  drawCornerButton();
}

// ============================================================ touch
// Calibration: LovyanGFX draws 4 corner markers; tap them in order. The 8
// uint16 values are stored in NVS ("deskcast"/"tcal") and restored on boot.
static void loadTouchCalibration() {
  uint16_t params[8] = {0};
  prefs.begin("deskcast", true);
  size_t len = prefs.getBytes("tcal", params, sizeof(params));
  prefs.end();
  if (len == sizeof(params)) {
    lcd.setTouchCalibrate(params);
    touchCalibrated = true;
    Serial.println("[TOUCH] calibration loaded from NVS");
  } else {
    Serial.println("[TOUCH] not calibrated yet (use Web '触摸校准' or serial 'cal')");
  }
}

static void runTouchCalibration() {
  uint16_t params[8] = {0};
  Serial.println("[TOUCH] calibration start: tap the 4 markers");
  lcd.fillScreen(TFT_BLACK);
  lcd.setTextWrap(false);
  lcd.setFont(&fonts::efontCN_16);
  lcd.setTextColor(TFT_WHITE, TFT_BLACK);
  lcd.setCursor(8, 4);
  lcd.print("触摸校准：依次点四个角点");
  lcd.setCursor(8, 24);
  lcd.print("按箭头提示点完自动保存");
  lcd.calibrateTouch(params, TFT_WHITE, TFT_BLACK, 20);
  prefs.begin("deskcast", false);
  prefs.putBytes("tcal", params, sizeof(params));
  prefs.end();
  lcd.setTouchCalibrate(params);
  touchCalibrated = true;
  Serial.printf("[TOUCH] calibration saved: %u %u %u %u %u %u %u %u\n",
                params[0], params[1], params[2], params[3], params[4], params[5], params[6], params[7]);
  if (wsConnected) requestRefreshRect(0, 0, SCR_W, SCR_H);
  else drawStatus("Touch OK", "calibrated");
  uiIdleShown = false;
  drawCornerButton();
}

// ============================================================ tiles / ws
static void handleTiles(const uint8_t *p, size_t len) {
  if (len < 8 || p[0] != 0x01) return;
  if (p[1] != 0) return;  // fmt 0 = RGB565
  uint16_t seq = (uint16_t)p[2] | ((uint16_t)p[3] << 8);
  uint16_t cnt = (uint16_t)p[4] | ((uint16_t)p[5] << 8);
  size_t off = 8;
  for (uint16_t i = 0; i < cnt; i++) {
    if (off + 2 + (size_t)TILE * TILE * 2 > len) break;
    uint16_t idx = (uint16_t)p[off] | ((uint16_t)p[off + 1] << 8);
    off += 2;
    if (idx >= (uint16_t)(COLS * ROWS)) {
      off += (size_t)TILE * TILE * 2;
      continue;
    }
    int row = idx / COLS;
    int col = idx % COLS;
    if (uiTileBlocked(col, row)) {
      off += (size_t)TILE * TILE * 2;
      rxTiles++;
      continue;
    }
    memcpy(tileBuf, p + off, TILE * TILE * 2);
    off += (size_t)TILE * TILE * 2;
    lcd.pushImage(col * TILE, row * TILE, TILE, TILE, (const lgfx::rgb565_t *)tileBuf);
    rxTiles++;
  }
  lastSeq = seq;
  rxMsgs++;
}

static void handleText(const uint8_t *payload, size_t length) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, (const char *)payload, length);
  if (!err && strcmp(doc["type"] | "", "notify") == 0) {
    const char *id = doc["id"] | "";
    if (uiMode != UI_NONE) {
      char busyAck[96];
      snprintf(busyAck, sizeof(busyAck), "{\"type\":\"notify_ack\",\"id\":\"%s\",\"action\":\"busy\"}", id);
      ws.sendTXT(busyAck);
      Serial.println("[UI] notify ignored while UI open");
      return;
    }
    const char *app = doc["app"] | "DeskCast";
    const char *title = doc["title"] | "";
    const char *body = doc["body"] | "";
    const char *prio = doc["priority"] | "normal";
    int ttl = doc["ttl"] | 8000;
    if (ttl < 1500) ttl = 1500;
    if (ttl > 30000) ttl = 30000;
    showToast(id, app, title, body, prio, ttl);
    char ack[96];
    snprintf(ack, sizeof(ack), "{\"type\":\"notify_ack\",\"id\":\"%s\",\"action\":\"shown\"}", toastId);
    ws.sendTXT(ack);
  } else if (!err && strcmp(doc["type"] | "", "cmd") == 0) {
    const char *name = doc["name"] | "";
    Serial.printf("[DEV] cmd %s\n", name);
    if (strcmp(name, "touch_cal") == 0) requestTouchCalibration = true;
  } else {
    Serial.printf("[DEV] TEXT %.*s\n", (int)length, (char *)payload);
  }
}

static void wsEvent(WStype_t type, uint8_t *payload, size_t length) {
  if (type == WStype_CONNECTED) {
    wsConnected = true;
    IPAddress ip = WiFi.localIP();
    char hello[220];
    snprintf(hello, sizeof(hello),
             "{\"type\":\"hello\",\"proto\":1,\"fw\":\"" FW_VERSION "\",\"w\":%d,\"h\":%d,\"fmt\":\"rgb565\","
             "\"heap\":%u,\"rssi\":%d,\"ip\":\"%u.%u.%u.%u\"}",
             SCR_W, SCR_H, (unsigned)ESP.getFreeHeap(), WiFi.RSSI(), ip[0], ip[1], ip[2], ip[3]);
    ws.sendTXT(hello);
    Serial.printf("[DEV] WS connected hello=%s\n", hello);
    drawCornerButton();
  } else if (type == WStype_DISCONNECTED) {
    wsConnected = false;
    toastActive = false;
    uiIdleShown = false;
    Serial.println("[DEV] WS disconnected");
  } else if (type == WStype_BIN) {
    handleTiles(payload, length);
    if (rxMsgs <= 3 || rxMsgs % 200 == 0) {
      Serial.printf("[DEV] BIN len=%u tiles=%u msgs=%u seq=%u heap=%u\n",
                    (unsigned)length, (unsigned)rxTiles, (unsigned)rxMsgs, (unsigned)lastSeq,
                    (unsigned)ESP.getFreeHeap());
    }
  } else if (type == WStype_TEXT) {
    handleText(payload, length);
  } else if (type == WStype_ERROR) {
    Serial.println("[DEV] WS error");
  }
}

// ============================================================ setup / loop
static void handleSerialCommand(const String &cmd) {
  if (cmd == "portal") {
    if (!portalActive) startPortal();
  } else if (cmd == "reboot") {
    ESP.restart();
  } else if (cmd == "cal") {
    requestTouchCalibration = true;
    Serial.println("[TOUCH] calibration requested");
  } else if (cmd == "time") {
    Serial.printf("[UI] time=%s touch=%d ui=%d\n", uiTimeText(true).c_str(),
                  touchCalibrated ? 1 : 0, (int)uiMode);
  } else if (cmd.startsWith("tap ")) {
    int x = 0, y = 0;
    if (sscanf(cmd.c_str() + 4, "%d %d", &x, &y) == 2) {
      Serial.printf("[TOUCH] sim tap x=%d y=%d\n", x, y);
      handleTouchTapTimed(x, y);
    }
  } else if (cmd == "status") {
    Serial.printf("[DEV] status wifi=%d ip=%s rssi=%d heap=%u ws=%d portal=%d rxTiles=%u\n",
                  WiFi.status(), WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                  (unsigned)ESP.getFreeHeap(), wsConnected ? 1 : 0, portalActive ? 1 : 0,
                  (unsigned)rxTiles);
  } else if (cmd.length()) {
    Serial.printf("[DEV] unknown cmd: %s\n", cmd.c_str());
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("[DEV] DeskCast device firmware start");
  pinMode(PIN_BOOT, INPUT_PULLUP);

  pinMode(PIN_BL, OUTPUT);
  digitalWrite(PIN_BL, HIGH);
  lcd.init();
  lcd.setRotation(1);
  lcd.setColorDepth(16);
  loadTouchCalibration();

  // AP SSID suffix from MAC (last two bytes)
  uint64_t chipid = ESP.getEfuseMac();
  char ap[24];
  snprintf(ap, sizeof(ap), "DeskCast-%04X", (uint16_t)(chipid & 0xFFFF));
  apSsid = ap;

  loadConfig();
  drawStatus("WiFi...", cfg.ssid[0] ? cfg.ssid : "hold BOOT");

  if (cfg.ssid[0]) {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(cfg.ssid, cfg.pass);
    unsigned long t0 = millis();
    Serial.printf("[DEV] connecting to %s", cfg.ssid);
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 12000) {
      delay(200);
      Serial.print(".");
    }
    Serial.println();
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("[DEV] WiFi OK ip=%s rssi=%d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    drawStatus("WiFi OK", WiFi.localIP().toString().c_str());
    delay(300);
    drawStatus("WS connect", cfg.host);
    startWs();
    startDeviceHttp();
  } else {
    // Setup portal is only opened explicitly (BOOT long-press / debug command).
    // A failed connection just keeps retrying STA in the background.
    Serial.println("[DEV] WiFi not connected; hold BOOT 2.5s to open setup portal");
    drawStatus(cfg.ssid[0] ? "WiFi FAIL" : "WiFi setup", "hold BOOT 2.5s");
  }
  drawCornerButton();
}

void loop() {
  // --- serial debug commands ---
  static String serialCmd;
  while (Serial.available()) {
    char ch = (char)Serial.read();
    if (ch == '\n' || ch == '\r') {
      serialCmd.trim();
      handleSerialCommand(serialCmd);
      serialCmd = "";
    } else if (serialCmd.length() < 64) {
      serialCmd += ch;
    }
  }

  unsigned long now = millis();  // read after serial commands so unsigned diffs never underflow

  // --- setup portal housekeeping ---
  if (portalActive) {
    dnsServer.processNextRequest();
    portalServer.handleClient();

    if (portalState == 1) {  // connecting to STA after /save
      if (WiFi.status() == WL_CONNECTED && WiFi.localIP()[0] != 0) {
        portalState = 3;
        Serial.printf("[PORTAL] WiFi OK ip=%s rssi=%d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
        closePortal();
        drawStatus("WiFi OK", WiFi.localIP().toString().c_str());
        delay(200);
        startWs();
      } else if (millis() - portalConnectMs > 15000) {
        portalState = 2;
        portalError = "连接超时：请检查 WiFi 密码或信号（仅支持 2.4GHz）";
        WiFi.disconnect();
        Serial.println("[PORTAL] STA connect timeout");
      }
    } else if (portalState != 1 && portalActive && (millis() - portalStartMs > 600000)) {
      // Safety: don't leave the setup AP on forever. Exit and ask host to repaint.
      Serial.println("[PORTAL] idle timeout, closing AP");
      closePortal();
      if (wsConnected) requestRefreshRect(0, 0, SCR_W, SCR_H);
      else if (WiFi.status() == WL_CONNECTED) startWs();
    }
  }

  // --- device HTTP server (config + OTA) ---
  if (deviceHttpActive) deviceHttp.handleClient();
  if (requestWsReconnect) {
    requestWsReconnect = false;
    ws.disconnect();
    wsConnected = false;
    wsStarted = false;
    startWs();
    Serial.printf("[DEV] WS reconnect -> %s:%u\n", cfg.host, cfg.port);
  }

  // --- touch calibration request (from Web console cmd or serial "cal") ---
  if (requestTouchCalibration) {
    requestTouchCalibration = false;
    runTouchCalibration();
  }

  // --- touch input: tap dismisses an active toast ---
  static bool touchDown = false;
  static unsigned long lastTouchPollMs = 0;
  if (!portalActive && now - lastTouchPollMs >= 15) {
    lastTouchPollMs = now;
    int32_t tx = 0, ty = 0;
    bool pressed = lcd.getTouch(&tx, &ty) > 0;
    if (pressed && !touchDown) {
      touchDown = true;
      Serial.printf("[TOUCH] tap x=%d y=%d\n", (int)tx, (int)ty);
      handleTouchTapTimed((int)tx, (int)ty);
    } else if (!pressed && touchDown) {
      touchDown = false;
    }
  }

  // --- WiFi state / websocket ---
  static bool staWasUp = false;
  static unsigned long lastStaRetryMs = 0;
  bool staUp = (WiFi.status() == WL_CONNECTED && WiFi.localIP()[0] != 0);
  if (staUp) {
    if (!staWasUp) {
      staWasUp = true;
      uiIdleShown = false;
      Serial.printf("[DEV] WiFi OK ip=%s rssi=%d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
      configTime(8 * 3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org", "pool.ntp.org");
      if (!portalActive && !wsStarted && cfg.host[0]) {
        if (uiMode == UI_NONE) {
          drawStatus("WiFi OK", WiFi.localIP().toString().c_str());
          delay(200);
        }
        startWs();
        startDeviceHttp();
      }
    }
    if (wsStarted) ws.loop();
  } else {
    if (staWasUp) {
      staWasUp = false;
      Serial.println("[DEV] WiFi lost");
      stopDeviceHttp();
      if (wsStarted) {
        ws.disconnect();
        wsConnected = false;
        wsStarted = false;
      }
    }
    if (!portalActive && uiMode == UI_NONE && !wifiScanRunning && cfg.ssid[0] && now - lastStaRetryMs > 10000) {
      lastStaRetryMs = now;
      Serial.printf("[DEV] WiFi retry %s\n", cfg.ssid);
      WiFi.mode(WIFI_STA);
      WiFi.disconnect();
      WiFi.begin(cfg.ssid, cfg.pass);
    }
  }
  uiTick(now, staUp);

  // --- BOOT key: short = dismiss toast, long (2.5s) = open setup portal ---
  static bool bootWasDown = false;
  static bool bootLongDone = false;
  static unsigned long bootDownMs = 0;
  bool boot = digitalRead(PIN_BOOT);
  if (boot == LOW && !bootWasDown) {
    bootWasDown = true;
    bootLongDone = false;
    bootDownMs = now;
  } else if (boot == LOW && bootWasDown && !bootLongDone && now - bootDownMs > 2500) {
    bootLongDone = true;
    if (!portalActive) {
      Serial.println("[DEV] BOOT long press -> WiFi setup portal");
      startPortal();
    }
  } else if (boot == HIGH && bootWasDown) {
    bootWasDown = false;
    unsigned long dur = now - bootDownMs;
    if (!bootLongDone && dur > 40 && toastActive) dismissToast("dismissed");
  }

  if (toastActive && (long)(now - toastUntilMs) >= 0) {
    dismissToast("timeout");
  }

  // --- periodic status to host ---
  if (now - lastStatusMs > 5000) {
    lastStatusMs = now;
    Serial.printf("[DEV] status wifi=%d rssi=%d heap=%u ws=%d portal=%d rxTiles=%u rxMsgs=%u seq=%u\n",
                  WiFi.status(), WiFi.RSSI(), (unsigned)ESP.getFreeHeap(), wsConnected ? 1 : 0,
                  portalActive ? 1 : 0, (unsigned)rxTiles, (unsigned)rxMsgs, (unsigned)lastSeq);
    if (wsConnected) {
      char st[128];
      snprintf(st, sizeof(st),
               "{\"type\":\"status\",\"heap\":%u,\"rssi\":%d,\"rx_tiles\":%u,\"seq\":%u}",
               (unsigned)ESP.getFreeHeap(), WiFi.RSSI(), (unsigned)rxTiles, lastSeq);
      ws.sendTXT(st);
    }
  }
  delay(1);
}
