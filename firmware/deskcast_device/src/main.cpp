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
//     dismiss on timeout / BOOT short press, then ask the host to refresh the
//     covered 96px band (`refresh_rect`).
//
// Wiring: docs/wiring.md (SCK18/MOSI23/MISO19/CS4/DC16/RST17/BL32).
#include <Arduino.h>
#include <WiFi.h>
#include <WebSocketsClient.h>
#include <LovyanGFX.hpp>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Update.h>
#if __has_include("secrets.h")
#include "secrets.h"
#define HAVE_SECRETS_DEFAULTS 1
#endif

#ifndef FW_VERSION
#define FW_VERSION "v0.2.2"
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
      cfg.pin_int = PIN_T_IRQ;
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
  Serial.printf("[TOUCH] calibration saved: %u %u %u %u %u %u %u %u\n",
                params[0], params[1], params[2], params[3], params[4], params[5], params[6], params[7]);
  if (wsConnected) requestRefreshRect(0, 0, SCR_W, SCR_H);
  else drawStatus("Touch OK", "calibrated");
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
    if (toastActive && row * TILE < TOAST_H) {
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
  } else if (type == WStype_DISCONNECTED) {
    wsConnected = false;
    toastActive = false;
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
  if (!portalActive && now - lastTouchPollMs >= 30) {
    lastTouchPollMs = now;
    int32_t tx = 0, ty = 0;
    bool pressed = lcd.getTouch(&tx, &ty) > 0;
    if (pressed && !touchDown) {
      touchDown = true;
      Serial.printf("[TOUCH] tap x=%d y=%d\n", (int)tx, (int)ty);
      if (toastActive) dismissToast("dismissed");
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
      Serial.printf("[DEV] WiFi OK ip=%s rssi=%d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
      if (!portalActive && !wsStarted && cfg.host[0]) {
        drawStatus("WiFi OK", WiFi.localIP().toString().c_str());
        delay(200);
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
    if (!portalActive && cfg.ssid[0] && now - lastStaRetryMs > 10000) {
      lastStaRetryMs = now;
      Serial.printf("[DEV] WiFi retry %s\n", cfg.ssid);
      WiFi.mode(WIFI_STA);
      WiFi.disconnect();
      WiFi.begin(cfg.ssid, cfg.pass);
    }
  }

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
