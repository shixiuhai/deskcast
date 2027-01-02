// DeskCast 设备固件（ESP32 + 3.5 寸 ILI9488 480x320 SPI TFT）。
// 中文注释：本固件不含触摸代码（触摸 UI 已归档到分支 archive/touch-ui-v0.2.3）。
//
// What it does:
//   * 配网：长按 BOOT 2.5 秒开启 SoftAP 热点 DeskCast-XXXX + 网页门户
//     http://192.168.4.1；手机/电脑连接热点后选 WiFi、填主机地址并保存。
//     新配置先暂存在 RAM，STA 真正连上 WiFi 后才写入 NVS，失败/取消保留旧密钥。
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
//   * Device HTTP (STA): GET /config, POST /config (host address update),
//     POST /reboot, POST /ota. WebSocket binary type 0x03 carries whole-frame
//     JPEG (video mode, decoded with LovyanGFX drawJpg); type 0x01 carries
//     RGB565 tiles, with contiguous row runs coalesced into wide pushImage.
//     The touch UI from v0.2.3 is archived in branch archive/touch-ui-v0.2.3
//     and is not part of this lean build.
//
// Wiring: docs/wiring.md (display SCK18/MOSI23/MISO19/CS4/DC16/RST17/BL32;
//         touch pins are wired in hardware but unused by this firmware).
#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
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
#define FW_VERSION "v0.3.5"
#endif

static const int PIN_SCK  = 18;
static const int PIN_MOSI = 23;
static const int PIN_MISO = 19;
static const int PIN_CS   = 4;
static const int PIN_DC   = 16;
static const int PIN_RST  = 17;
static const int PIN_BL   = 32;
static const int PIN_BOOT = 0;

// ILI9488 SPI 写入时钟；40MHz 整屏约 95ms（实测可靠上限）。
// 80MHz 虽把写入降到约 49ms，但本机 GRAM 读回校验 99.989% 像素不一致，禁止默认启用；
// 需要试验时用 -DSPI_WRITE_HZ=... 覆盖并用串口 spitest 自检。
#ifndef SPI_WRITE_HZ
#define SPI_WRITE_HZ 40000000
#endif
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
    setPanel(&_panel);
  }
};

static LGFX lcd;
static WebSocketsClient ws;

// 最多把同一行连续 16 块 16x16 瓦片合并成一次宽 pushImage。
// stageBuf 用固定行跨度（16 块宽）暂存，避免 run 变长时前面瓦片的行错位；
// flush 时再按实际宽度把每行紧凑拷到 runBuf 后整块推送。
static const int MAX_RUN_TILES = 16;
static const int STAGE_STRIDE = MAX_RUN_TILES * TILE;
static uint16_t stageBuf[MAX_RUN_TILES * TILE * TILE] __attribute__((aligned(4)));
static uint16_t runBuf[MAX_RUN_TILES * TILE * TILE] __attribute__((aligned(4)));
static volatile uint32_t rxTiles = 0;
static volatile uint32_t rxMsgs = 0;
static volatile uint16_t lastSeq = 0;
// JPEG 解码+绘制耗时统计（串口 status 可读，用于对比 SPI 频率/优化效果）
static volatile uint32_t jpegDrawLastUs = 0;
static volatile uint32_t jpegDrawMaxUs = 0;
static volatile uint64_t jpegDrawSumUs = 0;
static volatile uint32_t jpegDrawCount = 0;
static volatile bool wsConnected = false;
static bool wsStarted = false;
static unsigned long lastStatusMs = 0;
static volatile bool requestWsReconnect = false;
static unsigned long rebootAtMs = 0;

// --- 持久化配置（NVS 命名空间 deskcast：ssid/pass/host/port/name） ---
struct Config {
  char ssid[33] = {0};
  char pass[65] = {0};
  char host[40] = {0};
  uint16_t port = 8098;
  char name[24] = "DeskCast";
  uint8_t rotation = 0;  // 0/90/180/270 度（横屏 480x320 / 竖屏 320x480）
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

// --- BOOT 长按开启的 SoftAP 配网门户状态 ---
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
static String pendingSsid, pendingPass, pendingHost, pendingName;
static uint16_t pendingPort = 8098;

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
  uint8_t rot = prefs.getUChar("rotation", 0);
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
  cfg.rotation = (rot == 0 || rot == 90 || rot == 180 || rot == 270) ? rot : 0;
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

static void saveHostConfig(const String &host, uint16_t port, const String &name) {
  prefs.begin("deskcast", false);
  prefs.putString("host", host);
  prefs.putUShort("port", port ? port : 8098);
  if (name.length()) prefs.putString("name", name);
  prefs.end();
  strlcpy(cfg.host, host.c_str(), sizeof(cfg.host));
  cfg.port = port ? port : 8098;
  if (name.length()) strlcpy(cfg.name, name.c_str(), sizeof(cfg.name));
}

// --- 屏幕方向（rotation 角度 -> LovyanGFX rotation 索引；面板 320x480 物理分辨率）---
static uint8_t rotationToHw(uint8_t deg) {
  switch (deg) {
    case 90:  return 2;
    case 180: return 3;
    case 270: return 0;
    default:  return 1;  // 0 度 = 横屏 480x320
  }
}

static void saveRotation(uint8_t deg) {
  prefs.begin("deskcast", false);
  prefs.putUChar("rotation", deg);
  prefs.end();
}

static void applyRotation(uint8_t deg, bool persist) {
  if (!(deg == 0 || deg == 90 || deg == 180 || deg == 270)) deg = 0;
  cfg.rotation = deg;
  lcd.setRotation(rotationToHw(deg));
  if (persist) saveRotation(deg);
}

// ============================================================ setup portal
static const char PORTAL_HTML[] = R"HTML(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DeskCast 配网</title>
<style>
:root{--bg:#0b1020;--card:#121a2c;--card2:#0f1626;--line:#22314f;--text:#e6edf7;--muted:#8aa0bf;--accent:#4cc2ff;--ok:#3ddc97;--err:#ff7b72;--btn:#1d5f9e;--btn2:#182234}
@media (prefers-color-scheme:light){:root{--bg:#f3f5f8;--card:#fff;--card2:#f5f7fa;--line:#d5dde7;--text:#1a2535;--muted:#5d6f85;--accent:#0a66b0;--ok:#0e7a52;--err:#b83227;--btn:#1d5f9e;--btn2:#eef2f7}}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--text);font:15px/1.55 -apple-system,BlinkMacSystemFont,"Segoe UI","Noto Sans SC",sans-serif}
.wrap{max-width:460px;margin:0 auto;padding:20px 16px 28px}
header{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-bottom:14px}
.brand{font-size:20px;font-weight:700;letter-spacing:.3px}
.brand small{font-size:12px;font-weight:400;color:var(--muted);margin-left:6px}
.ap{font-size:12px;color:var(--accent);border:1px solid var(--line);background:var(--card);padding:3px 9px;border-radius:999px;white-space:nowrap}
.card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:16px;margin-bottom:12px}
h2{font-size:14px;margin:0 0 10px;color:var(--muted);font-weight:600}
label{display:block;font-size:12px;color:var(--muted);margin:12px 0 5px}
label:first-of-type{margin-top:0}
input,select{width:100%;padding:10px 11px;border-radius:9px;border:1px solid var(--line);background:var(--card2);color:var(--text);font:inherit;outline:none}
input:focus,select:focus{border-color:var(--accent)}
.row{display:flex;gap:8px;align-items:center}
.row > *{min-width:0}
button{cursor:pointer;border:0;border-radius:9px;background:var(--btn);color:#fff;font:inherit;padding:11px 14px}
button:disabled{opacity:.55}
button.sec{background:var(--btn2);color:var(--text);border:1px solid var(--line);white-space:nowrap;padding:10px 12px}
button.block{width:100%;margin-top:16px;font-weight:600}
.pw{position:relative}
.pw input{padding-right:62px}
.pw button{position:absolute;right:4px;top:4px;bottom:4px;padding:0 10px;background:transparent;color:var(--muted);font-size:12px}
.hint{font-size:12px;color:var(--muted);margin-top:6px}
details{margin-top:10px;font-size:13px;color:var(--muted)}
summary{cursor:pointer;color:var(--accent)}
details input{margin-top:8px}
#msg{margin-top:14px;padding:10px 12px;border-radius:9px;border:1px solid var(--line);background:var(--card2);font-size:13px;color:var(--muted);display:none;white-space:pre-wrap}
#msg.show{display:block}
#msg.ok{color:var(--ok);border-color:color-mix(in srgb,var(--ok) 45%,var(--line))}
#msg.err{color:var(--err);border-color:color-mix(in srgb,var(--err) 45%,var(--line))}
.progress{height:5px;border-radius:999px;background:var(--card2);border:1px solid var(--line);overflow:hidden;margin-top:12px;display:none}
.progress.show{display:block}
.progress i{display:block;height:100%;width:35%;background:var(--accent);border-radius:999px;animation:sl 1.1s ease-in-out infinite alternate}
@keyframes sl{from{margin-left:0}to{margin-left:65%}}
.steps{font-size:12px;color:var(--muted);margin:0;padding-left:18px}
.steps li{margin:3px 0}
</style></head><body><div class="wrap">
<header><div class="brand">DeskCast<small>WiFi 配网</small></div><span class="ap" id="ap">DeskCast-XXXX</span></header>

<div class="card">
<h2>1. 选择 2.4GHz WiFi</h2>
<label>网络列表</label>
<div class="row"><select id="ssid"></select><button class="sec" id="btn-scan" type="button">刷新</button></div>
<details><summary>找不到网络？手动输入 WiFi 名称</summary>
<input id="manual-ssid" placeholder="手动输入 SSID（区分大小写）" autocomplete="off">
</details>
<label>WiFi 密码</label>
<div class="pw"><input id="pass" type="password" autocomplete="off" placeholder="开放网络可留空"><button id="btn-eye" type="button">显示</button></div>
<p class="hint">ESP32 仅支持 2.4GHz WiFi；扫描约需 2-4 秒。</p>
</div>

<div class="card">
<h2>2. 主机地址</h2>
<label>主机 IP（运行 DeskCast 主机端的电脑）</label>
<input id="host" placeholder="例如 192.168.1.100" inputmode="decimal" autocomplete="off">
<div class="row" style="gap:10px">
  <div style="flex:2"><label>主机端口</label><input id="port" value="8098" inputmode="numeric"></div>
  <div style="flex:3"><label>设备名称</label><input id="name" value="DeskCast"></div>
</div>
<button class="block" id="btn-save" type="button">保存并连接</button>
<div id="msg"></div>
<div class="progress" id="prog"><i></i></div>
</div>

<div class="card">
<h2>说明</h2>
<ol class="steps">
<li>保存后设备会连接所选 WiFi；成功后会自动关闭热点 <b id="ap2">DeskCast-XXXX</b> 并连回主机。</li>
<li>连接失败只会在后台重试 STA，不会自动再开热点；再次长按 BOOT 2.5 秒可回到本页面。</li>
<li>如果换了电脑/主机 IP：连上后可在主机端 Web 控制台「设备连接」填本设备 IP 一键更新。</li>
</ol>
</div>
</div>
<script>
let cur={};
let scanTimer=null;
let busy=false;
const $=(id)=>document.getElementById(id);
function msg(t,cls){const m=$('msg');m.textContent=t;m.className='show '+(cls||'');}
function setBusy(b){busy=b;$('btn-save').disabled=b;$('btn-scan').disabled=b;$('prog').className='progress'+(b?' show':'');}
async function get(u){const r=await fetch(u,{cache:'no-store'});if(!r.ok)throw new Error('HTTP '+r.status);return r.json();}
function fillNetworks(list,keep){
  const sel=$('ssid');sel.innerHTML='';
  for(const n of list){
    const o=document.createElement('option');o.value=n.ssid;
    const bars=n.rssi>-55?'强':n.rssi>-70?'中':'弱';
    o.textContent=(n.enc?'🔒 ':'')+n.ssid+'  ·  '+n.rssi+' dBm '+bars;
    if(n.ssid===keep)o.selected=true;
    sel.appendChild(o);
  }
  if(!list.length){const o=document.createElement('option');o.value='';o.textContent='(未扫描到网络，点刷新重试)';sel.appendChild(o);}
}
async function scan(msgWhenEmpty){
  if(busy)return;
  const sel=$('ssid');const keep=sel.value||cur.ssid||'';
  $('btn-scan').disabled=true;
  if(msgWhenEmpty){const o=document.createElement('option');o.value='';o.textContent='扫描中… 请稍候';sel.innerHTML='';sel.appendChild(o);}
  try{
    const r=await get('/scan');const list=r.networks||[];
    if(r.scanning && !list.length){
      const o=document.createElement('option');o.value='';o.textContent='扫描中…';sel.innerHTML='';sel.appendChild(o);
      clearTimeout(scanTimer);scanTimer=setTimeout(()=>scan(false),1400);return;
    }
    fillNetworks(list,keep);
  }catch(e){msg('扫描失败：'+e.message,'err');}
  finally{$('btn-scan').disabled=busy;}
}
async function init(){
  try{
    cur=await get('/config');
    const ap=cur.ap||'DeskCast-XXXX';
    $('ap').textContent=ap;$('ap2').textContent=ap;
    $('host').value=cur.host||'';
    $('port').value=cur.port||8098;
    $('name').value=cur.name||'DeskCast';
    await scan(true);
    setInterval(poll,1200);
  }catch(e){msg('读取设备配置失败：'+e.message,'err');}
}
$('btn-scan').addEventListener('click',()=>{msg('正在扫描 2.4G WiFi…');scan(true);});
$('btn-eye').addEventListener('click',()=>{const p=$('pass');const show=p.type==='password';p.type=show?'text':'password';$('btn-eye').textContent=show?'隐藏':'显示';});
$('ssid').addEventListener('change',()=>{const v=$('ssid').value;if(v)msg('已选择 '+v);});
async function save(){
  if(busy)return;
  const manual=$('manual-ssid').value.trim();
  const ssid=manual||$('ssid').value;
  const pass=$('pass').value;
  const host=$('host').value.trim();
  const port=$('port').value.trim()||'8098';
  const name=$('name').value.trim()||'DeskCast';
  if(!ssid){msg('请选择或手动输入 WiFi 名称','err');return;}
  if(!host){msg('请填写主机 IP','err');return;}
  if(!/^[0-9]{1,3}(\.[0-9]{1,3}){3}$/.test(host)&&!/^[A-Za-z0-9.-]+$/.test(host)){msg('主机 IP 格式不对','err');return;}
  setBusy(true);msg('正在保存配置并连接 '+ssid+' …');
  try{
    const fd=new FormData();fd.append('ssid',ssid);fd.append('pass',pass);fd.append('host',host);fd.append('port',port);fd.append('name',name);
    const r=await fetch('/save',{method:'POST',body:fd});const j=await r.json().catch(()=>({}));
    if(!r.ok||j.ok===false){setBusy(false);msg('保存失败：'+(j.error||('HTTP '+r.status)),'err');return;}
    msg('已保存，正在连接 '+ssid+' …');
  }catch(e){setBusy(false);msg('保存失败：'+e.message,'err');}
}
$('btn-save').addEventListener('click',save);
async function poll(){
  if(!$('msg').className.includes('show'))return;
  try{
    const s=await get('/status');
    if(s.state==='connecting'){msg('正在连接 '+(s.ssid_target||'WiFi')+' …（最多 15 秒）');}
    else if(s.state==='connected'){setBusy(false);msg('WiFi 已连接，IP：'+(s.ip||'-')+'\n热点即将关闭，请回到主机端 Web 控制台查看设备状态。','ok');}
    else if(s.state==='failed'){setBusy(false);msg(s.error||'连接失败：请检查密码或信号（仅支持 2.4GHz）','err');}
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

// 配网页面扫描接口：后台异步扫描 2.4G，按 SSID 去重并按信号从强到弱返回。
static void handlePortalScan() {
  // Non-blocking scan: WiFi.scanNetworks(true) runs in the background so the
  // portal stays responsive; results are cached until the next scan finishes.
  int n = WiFi.scanComplete();
  if (n >= 0) {
    int picked[24];
    int pc = 0;
    for (int i = 0; i < n && pc < 24; i++) {
      String ssid = WiFi.SSID(i);
      if (ssid.length() == 0) continue;
      int dup = -1;
      for (int j = 0; j < pc; j++) {
        if (String(WiFi.SSID(picked[j])) == ssid) { dup = j; break; }
      }
      if (dup >= 0) {
        if (WiFi.RSSI(i) > WiFi.RSSI(picked[dup])) picked[dup] = i;
        continue;
      }
      picked[pc++] = i;
    }
    for (int i = 1; i < pc; i++) {
      int key = picked[i];
      int j = i - 1;
      while (j >= 0 && WiFi.RSSI(picked[j]) < WiFi.RSSI(key)) {
        picked[j + 1] = picked[j];
        j--;
      }
      picked[j + 1] = key;
    }
    JsonDocument doc;
    JsonArray arr = doc["networks"].to<JsonArray>();
    for (int j = 0; j < pc; j++) {
      int i = picked[j];
      JsonObject o = arr.add<JsonObject>();
      o["ssid"] = WiFi.SSID(i);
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
  doc["ssid_target"] = (portalState != 0 && portalState != 2 && pendingSsid.length()) ? pendingSsid : String(cfg.ssid);
  doc["ap"] = apSsid;
  String out;
  serializeJson(doc, out);
  portalServer.send(200, "application/json", out);
}

// 配网保存：只暂存 pending 配置并尝试连接；连接成功后由 loop() 写入 NVS。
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
  // Keep the new credentials in RAM until STA actually connects; only then
  // persist to NVS. Failure/cancel leaves the old NVS WiFi intact.
  pendingSsid = ssid;
  pendingPass = pass;
  pendingHost = host;
  pendingPort = (uint16_t)port;
  pendingName = name;
  portalState = 1;
  portalError = "";
  portalConnectMs = millis();
  // Reconfigure STA while keeping the SoftAP alive until connection succeeds.
  WiFi.mode(WIFI_AP_STA);
  WiFi.disconnect(false);
  ws.disconnect();
  wsConnected = false;
  wsStarted = false;
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  WiFi.begin(pendingSsid.c_str(), pendingPass.c_str());
  Serial.printf("[PORTAL] try ssid=%s host=%s:%u (not saved yet)\n", pendingSsid.c_str(), pendingHost.c_str(), pendingPort);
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

// 设备 STA 模式 HTTP 接口：/config（读取/更新主机地址）、/reboot、/ota。
static void setupDeviceHttpRoutes() {
  deviceHttp.on("/", HTTP_GET, []() {
    JsonDocument doc;
    doc["device"] = "DeskCast";
    doc["name"] = cfg.name;
    doc["fw"] = FW_VERSION;
    String out;
    serializeJson(doc, out);
    deviceHttp.send(200, "application/json", out);
  });
  deviceHttp.on("/config", HTTP_GET, []() {
    JsonDocument doc;
    doc["device"] = "DeskCast";
    doc["fw"] = FW_VERSION;
    doc["name"] = cfg.name;
    doc["host"] = cfg.host;
    doc["port"] = cfg.port;
    doc["ip"] = WiFi.localIP().toString();
    doc["ap"] = apSsid;
    doc["rotation"] = cfg.rotation;
    doc["w"] = lcd.width();
    doc["h"] = lcd.height();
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
    String name = String((const char *)(doc["name"] | ""));
    host.trim();
    name.trim();
    bool hasHost = host.length() > 0;
    bool hasPort = !doc["port"].isNull();
    bool hasName = name.length() > 0;
    bool hasRotation = !doc["rotation"].isNull();
    if (!hasHost && !hasPort && !hasName && !hasRotation) {
      deviceHttp.send(400, "application/json", "{\"ok\":false,\"error\":\"no fields\"}");
      return;
    }
    if (hasHost && (host.length() >= (int)sizeof(cfg.host) || host.indexOf(' ') >= 0)) {
      deviceHttp.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid host\"}");
      return;
    }
    if (hasRotation) {
      int r = doc["rotation"].as<int>();
      if (!(r == 0 || r == 90 || r == 180 || r == 270)) {
        deviceHttp.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid rotation\"}");
        return;
      }
    }
    int port = hasPort ? (int)doc["port"] : (int)cfg.port;
    if (port <= 0 || port > 65535) port = 8098;
    if (hasName && name.length() >= (int)sizeof(cfg.name)) name = name.substring(0, sizeof(cfg.name) - 1);
    if (hasHost || hasPort || hasName) {
      String newHost = hasHost ? host : String(cfg.host);
      if (newHost.length() == 0 || newHost.length() >= (int)sizeof(cfg.host) || newHost.indexOf(' ') >= 0) {
        deviceHttp.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid host\"}");
        return;
      }
      String newName = hasName ? name : String(cfg.name);
      saveHostConfig(newHost, (uint16_t)port, newName);
      if (hasHost || hasPort) requestWsReconnect = true;
      Serial.printf("[DEV] HTTP config saved host=%s:%u name=%s\n", cfg.host, cfg.port, cfg.name);
    }
    if (hasRotation) {
      applyRotation((uint8_t)doc["rotation"].as<int>(), true);
      Serial.printf("[DEV] HTTP rotation -> %u (lcd %dx%d)\n", (unsigned)cfg.rotation, (int)lcd.width(), (int)lcd.height());
    }
    JsonDocument out;
    out["ok"] = true;
    out["device"] = "DeskCast";
    out["fw"] = FW_VERSION;
    out["name"] = cfg.name;
    out["host"] = cfg.host;
    out["port"] = cfg.port;
    out["rotation"] = cfg.rotation;
    out["w"] = lcd.width();
    out["h"] = lcd.height();
    String body;
    serializeJson(out, body);
    deviceHttp.send(200, "application/json", body);
  });
  deviceHttp.on("/reboot", HTTP_POST, []() {
    Serial.println("[DEV] HTTP reboot requested");
    deviceHttp.send(200, "application/json", "{\"ok\":true}");
    rebootAtMs = millis() + 400;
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
  Serial.println("[DEV] device HTTP (config/reboot/OTA) listening on :80");
}

static void stopDeviceHttp() {
  if (!deviceHttpActive) return;
  deviceHttp.stop();
  deviceHttpActive = false;
  Serial.println("[DEV] device HTTP stopped");
}

static unsigned long portalConnectedMs = 0;
static void startWs();

// 打开配网热点：暂停主机 WS/设备 HTTP 并断开 STA，避免扫描/网页受推流干扰。
static void startPortal() {
  if (portalActive) return;
  Serial.println("[PORTAL] opening setup portal");
  stopDeviceHttp();  // port 80 is shared with the device HTTP server
  // Drop the host link and STA association while portal is open: this avoids
  // WS traffic competing with scans and makes the portal AP independent.
  ws.disconnect();
  wsConnected = false;
  wsStarted = false;
  WiFi.mode(WIFI_AP_STA);
  WiFi.disconnect(false);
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
  portalState = 0;
  portalError = "";
  portalConnectedMs = 0;
  pendingSsid = "";
  pendingPass = "";
  pendingHost = "";
  pendingPort = 8098;
  pendingName = "";
  WiFi.scanNetworks(true);  // async scan for the portal dropdown
  WiFi.mode(WIFI_AP_STA);
  Serial.printf("[PORTAL] AP=%s ip=%s\n", apSsid.c_str(), WiFi.softAPIP().toString().c_str());
  drawStatus("WiFi setup", apSsid.c_str());
}

// 关闭配网热点：连上 WiFi 则启动 HTTP/WS；否则用 NVS 里保存的旧配置重连。
static void closePortal() {
  if (!portalActive) return;
  dnsServer.stop();
  portalServer.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  portalActive = false;
  portalState = 0;
  Serial.println("[PORTAL] AP closed");
  if (WiFi.status() == WL_CONNECTED) {
    startDeviceHttp();
    startWs();
  } else if (cfg.ssid[0]) {
    WiFi.disconnect();
    WiFi.begin(cfg.ssid, cfg.pass);
    Serial.println("[PORTAL] reconnect saved WiFi");
  }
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
  int sw = lcd.width();
  lcd.fillRect(0, 0, sw, TOAST_H, bg);
  lcd.fillRect(0, TOAST_H - 2, sw, 2, accent);

  lcd.setFont(&fonts::efontCN_16);

  lcd.setTextColor(COL_TOAST_MUTED, bg);
  lcd.setCursor(12, 4);
  lcd.print(toastApp);
  lcd.setCursor(sw - 120, 4);
  lcd.setTextColor(high ? accent : COL_TOAST_MUTED, bg);
  lcd.print(high ? "重要" : "通知");

  // title: draw twice with a 1px offset for a faux-bold look
  lcd.setTextColor(TFT_WHITE, bg);
  String tstr(toastTitle);
  size_t tp = 0;
  String tline = takeLine(tstr, tp, sw - 32);
  if (tp < tstr.length()) tline += "...";
  lcd.setCursor(12, 24);
  lcd.print(tline);
  lcd.setCursor(13, 24);
  lcd.print(tline);

  String bstr(toastBody);
  size_t bp = 0;
  lcd.setTextColor(0xDEDB, bg);
  for (int i = 0; i < 2 && bp < bstr.length(); i++) {
    String bline = takeLine(bstr, bp, sw - 24);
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
    // 浮层期间可能跳过/暂存了整帧更新，关闭后要求主机整屏补发一次，避免残影
    requestRefreshRect(0, 0, lcd.width(), lcd.height());
  }
  Serial.printf("[DEV] toast dismissed (%s)\n", action);
}

// ============================================================ tiles / ws
// 瓦片帧处理：把同一行连续的瓦片合并成一次宽 pushImage（减少 SPI 窗口命令）。
// 注意 runBuf 必须按“行优先”交错拷贝，否则宽图会错位/花屏。
static void handleTiles(const uint8_t *p, size_t len) {
  if (len < 8 || p[0] != 0x01) return;
  if (p[1] != 0) return;  // fmt 0 = RGB565
  uint16_t seq = (uint16_t)p[2] | ((uint16_t)p[3] << 8);
  uint16_t cnt = (uint16_t)p[4] | ((uint16_t)p[5] << 8);
  uint16_t cols = (uint16_t)(lcd.width() / TILE);
  uint16_t rows = (uint16_t)(lcd.height() / TILE);
  size_t off = 8;
  int runRow = -1, runCol = -1, runLen = 0;
  lcd.startWrite();
  for (uint16_t i = 0; i < cnt; i++) {
    if (off + 2 + (size_t)TILE * TILE * 2 > len) break;
    uint16_t idx = (uint16_t)p[off] | ((uint16_t)p[off + 1] << 8);
    off += 2;
    if (idx >= (uint16_t)(cols * rows)) {
      off += (size_t)TILE * TILE * 2;
      continue;
    }
    int row = idx / cols;
    int col = idx % cols;
    if (toastActive && row * TILE < TOAST_H) {
      off += (size_t)TILE * TILE * 2;
      rxTiles++;
      continue;
    }
    bool contiguous = runLen > 0 && row == runRow && col == runCol + runLen && runLen < MAX_RUN_TILES;
    if (!contiguous) {
      if (runLen > 0) {
        int w = runLen * TILE;
        for (int r = 0; r < TILE; r++) {
          memcpy(runBuf + r * w, stageBuf + r * STAGE_STRIDE, w * 2);
        }
        lcd.pushImage(runCol * TILE, runRow * TILE, w, TILE,
                      (const lgfx::rgb565_t *)runBuf);
      }
      runRow = row;
      runCol = col;
      runLen = 0;
    }
    // 按固定行跨度 STAGE_STRIDE 写入第 runLen 块瓦片：每行 16 像素放在
    // 该行偏移 runLen*16 处；run 结束时再紧凑拷贝成实际宽度的图。
    {
      const uint16_t *src = (const uint16_t *)(p + off);
      for (int r = 0; r < TILE; r++) {
        memcpy(stageBuf + r * STAGE_STRIDE + runLen * TILE, src + r * TILE, TILE * 2);
      }
    }
    off += (size_t)TILE * TILE * 2;
    runLen++;
    rxTiles++;
    if (runLen == MAX_RUN_TILES) {
      int w = runLen * TILE;
      for (int r = 0; r < TILE; r++) {
        memcpy(runBuf + r * w, stageBuf + r * STAGE_STRIDE, w * 2);
      }
      lcd.pushImage(runCol * TILE, runRow * TILE, w, TILE,
                    (const lgfx::rgb565_t *)runBuf);
      runLen = 0;
    }
  }
  if (runLen > 0) {
    int w = runLen * TILE;
    for (int r = 0; r < TILE; r++) {
      memcpy(runBuf + r * w, stageBuf + r * STAGE_STRIDE, w * 2);
    }
    lcd.pushImage(runCol * TILE, runRow * TILE, w, TILE,
                  (const lgfx::rgb565_t *)runBuf);
  }
  lcd.endWrite();
  lastSeq = seq;
  rxMsgs++;
}

// 文本 JSON 消息：notify 弹窗、cmd 指令等。
static void handleText(const uint8_t *payload, size_t length) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, (const char *)payload, length);
  const char *typ = doc["type"] | "";
  bool rotationMsg = !err && (strcmp(typ, "hello_ack") == 0
      || (strcmp(typ, "cmd") == 0 && strcmp(doc["name"] | "", "rotation") == 0));
  if (rotationMsg && !doc["rotation"].isNull()) {
    int r = doc["rotation"].as<int>();
    if (r == 0 || r == 90 || r == 180 || r == 270) {
      if (cfg.rotation != (uint8_t)r) {
        applyRotation((uint8_t)r, true);
        Serial.printf("[DEV] rotation -> %d (lcd %dx%d)\n", r, (int)lcd.width(), (int)lcd.height());
      }
    }
  } else if (!err && strcmp(typ, "notify") == 0) {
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
             "{\"type\":\"hello\",\"proto\":2,\"rect\":1,\"fw\":\"" FW_VERSION "\",\"w\":%d,\"h\":%d,\"rotation\":%u,\"fmt\":\"rgb565\","
             "\"heap\":%u,\"rssi\":%d,\"ip\":\"%u.%u.%u.%u\"}",
             (int)lcd.width(), (int)lcd.height(), (unsigned)cfg.rotation,
             (unsigned)ESP.getFreeHeap(), WiFi.RSSI(), ip[0], ip[1], ip[2], ip[3]);
    ws.sendTXT(hello);
    Serial.printf("[DEV] WS connected hello=%s\n", hello);
  } else if (type == WStype_DISCONNECTED) {
    wsConnected = false;
    toastActive = false;
    Serial.println("[DEV] WS disconnected");
  } else if (type == WStype_BIN) {
    // 二进制帧 type=0x03 是视频模式整帧 JPEG；type=0x01 是 RGB565 瓦片。
    if (length > 4 && payload[0] == 0x03) {
      // Video mode JPEG：fmt=0 整屏 [0x03,0,seq(u16)] + JPEG；
      // fmt=1 内容矩形（proto 2）[0x03,1,seq(u16),x,y,w,h(u16 ×4)] + JPEG，
      // 只解码/绘制有效内容区，黑边保持不刷，SPI 写入量按比例减少。
      if (!toastActive) {
        uint8_t fmt = payload[1];
        const uint8_t *jpg = payload + 4;
        size_t jpgLen = length - 4;
        int32_t dx = 0, dy = 0, dw = lcd.width(), dh = lcd.height();
        bool valid = true;
        if (fmt == 1) {
          if (length < 12) {
            valid = false;
          } else {
            dx = (int32_t)payload[4] | ((int32_t)payload[5] << 8);
            dy = (int32_t)payload[6] | ((int32_t)payload[7] << 8);
            dw = (int32_t)payload[8] | ((int32_t)payload[9] << 8);
            dh = (int32_t)payload[10] | ((int32_t)payload[11] << 8);
            jpg = payload + 12;
            jpgLen = length - 12;
            if (dw <= 0 || dh <= 0 || dx < 0 || dy < 0 ||
                dx + dw > (int32_t)lcd.width() || dy + dh > (int32_t)lcd.height()) {
              valid = false;
            }
          }
        } else if (fmt != 0) {
          valid = false;
        }
        if (valid) {
          lcd.startWrite();
          uint32_t tDraw = micros();
          bool ok = lcd.drawJpg(jpg, jpgLen, dx, dy, dw, dh);
          uint32_t drawUs = micros() - tDraw;
          lcd.endWrite();
          jpegDrawLastUs = drawUs;
          if (drawUs > jpegDrawMaxUs) jpegDrawMaxUs = drawUs;
          jpegDrawSumUs += drawUs;
          jpegDrawCount++;
          lastSeq = (uint16_t)payload[2] | ((uint16_t)payload[3] << 8);
          rxMsgs++;
          if (!ok) {
            Serial.println("[DEV] drawJpg failed -> request full refresh");
            requestRefreshRect(0, 0, lcd.width(), lcd.height());
          }
        }
      }
    } else {
      handleTiles(payload, length);
    }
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
// 串口自检：写满屏确定性图案后用 MISO 读回 GRAM 逐像素比对，验证 SPI 时钟下信号完整性。
// 注意会覆盖当前屏幕内容；测试结束后主机会在下一次画面更新时重绘。
static void runSpiTest() {
  const int BAND = 16;
  const int sw = lcd.width();
  const int sh = lcd.height();
  uint16_t *src = (uint16_t *)malloc((size_t)sw * BAND * 2);
  uint16_t *dst = (uint16_t *)malloc((size_t)sw * BAND * 2);
  if (!src || !dst) {
    Serial.printf("[SPITEST] malloc failed heap=%u\n", (unsigned)ESP.getFreeHeap());
    free(src); free(dst);
    return;
  }
  uint32_t total = 0, bad = 0, writeUs = 0;
  int printed = 0;
  uint32_t t0 = micros();
  Serial.printf("[SPITEST] start spi=%uHz %dx%d heap=%u\n",
                (unsigned)SPI_WRITE_HZ, sw, sh, (unsigned)ESP.getFreeHeap());
  for (int y = 0; y < sh; y += BAND) {
    int h = (sh - y < BAND) ? (sh - y) : BAND;
    for (int yy = 0; yy < h; yy++) {
      for (int x = 0; x < sw; x++) {
        int gy = y + yy;
        uint16_t v = (uint16_t)((x * 97 + gy * 53) ^ ((x ^ gy) * 0x5A5A) ^ ((x * gy) >> 3));
        src[yy * sw + x] = v;
      }
    }
    uint32_t tw = micros();
    lcd.startWrite();
    lcd.pushImage(0, y, sw, h, (const lgfx::rgb565_t *)src);
    lcd.endWrite();
    writeUs += micros() - tw;
    memset(dst, 0, (size_t)sw * h * 2);
    lcd.readRect(0, y, sw, h, dst);
    for (int yy = 0; yy < h; yy++) {
      for (int x = 0; x < sw; x++) {
        uint16_t exp = src[yy * sw + x];
        // LovyanGFX 的 ILI9488 SPI 读回路径输出高/低字节与 RGB565 写入顺序相反，比对前交换字节
        uint16_t got = __builtin_bswap16(dst[yy * sw + x]);
        total++;
        if (exp != got) {
          bad++;
          if (printed < 8) {
            Serial.printf("[SPITEST] mismatch (%d,%d) exp=%04X got=%04X raw=%04X\n",
                          x, y + yy, exp, got, dst[yy * sw + x]);
            printed++;
          }
        }
      }
    }
  }
  Serial.printf("[SPITEST] done spi=%uHz pixels=%u bad=%u (%.3f%%) write_ms=%u total_ms=%u heap=%u\n",
                (unsigned)SPI_WRITE_HZ, (unsigned)total, (unsigned)bad,
                total ? 100.0 * bad / total : 0.0,
                (unsigned)(writeUs / 1000), (unsigned)((micros() - t0) / 1000),
                (unsigned)ESP.getFreeHeap());
  free(src); free(dst);
}

static void handleSerialCommand(const String &cmd) {
  if (cmd == "portal") {
    if (!portalActive) startPortal();
  } else if (cmd == "reboot") {
    ESP.restart();
  } else if (cmd == "status") {
    uint32_t drawN = jpegDrawCount;
    Serial.printf("[DEV] status wifi=%d ps=%d ip=%s rssi=%d heap=%u ws=%d portal=%d rxTiles=%u spi=%uHz drawLast=%uus drawAvg=%uus drawMax=%uus drawN=%u\n",
                  WiFi.status(), (int)WiFi.getSleep(), WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                  (unsigned)ESP.getFreeHeap(), wsConnected ? 1 : 0, portalActive ? 1 : 0,
                  (unsigned)rxTiles, (unsigned)SPI_WRITE_HZ,
                  (unsigned)jpegDrawLastUs, drawN ? (unsigned)(jpegDrawSumUs / drawN) : 0u,
                  (unsigned)jpegDrawMaxUs, (unsigned)drawN);
  } else if (cmd == "spitest") {
    runSpiTest();
  } else if (cmd.length()) {
    Serial.printf("[DEV] unknown cmd: %s\n", cmd.c_str());
  }
}

// 开机：初始化屏幕、读取 NVS 配置、连接 WiFi，然后启动 WS 和设备 HTTP。
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("[DEV] DeskCast device firmware start");
  pinMode(PIN_BOOT, INPUT_PULLUP);

  pinMode(PIN_BL, OUTPUT);
  digitalWrite(PIN_BL, HIGH);
  lcd.init();
  lcd.setColorDepth(16);

  // AP SSID suffix from MAC (last two bytes)
  uint64_t chipid = ESP.getEfuseMac();
  char ap[24];
  snprintf(ap, sizeof(ap), "DeskCast-%04X", (uint16_t)(chipid & 0xFFFF));
  apSsid = ap;

  loadConfig();
  applyRotation(cfg.rotation, false);
  drawStatus("WiFi...", cfg.ssid[0] ? cfg.ssid : "hold BOOT");

  if (cfg.ssid[0]) {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    esp_wifi_set_ps(WIFI_PS_NONE);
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

// 主循环：串口命令、配网门户、设备 HTTP、WiFi/WS、BOOT 按键与通知超时。
void loop() {
  // --- 串口调试命令（status / portal / reboot）---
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

  // --- 配网门户处理：连接状态机、15 秒超时、成功后保留 1.8 秒再关热点 ---
  if (portalActive) {
    dnsServer.processNextRequest();
    portalServer.handleClient();

    if (portalState == 1) {  // connecting to STA after /save
      if (WiFi.status() == WL_CONNECTED && WiFi.localIP()[0] != 0) {
        saveConfig(pendingSsid, pendingPass, pendingHost, pendingPort, pendingName);
        portalState = 3;
        portalConnectedMs = millis();
        Serial.printf("[PORTAL] WiFi OK ip=%s rssi=%d saved to NVS ssid=%s host=%s:%u\n",
                      WiFi.localIP().toString().c_str(), WiFi.RSSI(), cfg.ssid, cfg.host, cfg.port);
        drawStatus("WiFi OK", WiFi.localIP().toString().c_str());
      } else if (millis() - portalConnectMs > 15000) {
        portalState = 2;
        portalError = "连接超时：请检查 WiFi 密码或信号（仅支持 2.4GHz）；旧配置保持不变";
        WiFi.disconnect();
        Serial.println("[PORTAL] STA connect timeout");
      }
    } else if (portalState == 3 && portalActive) {
      // Keep the AP + portal page alive briefly so the phone can poll /status
      // and show "WiFi 已连接 / IP" before the hotspot disappears.
      if (WiFi.status() != WL_CONNECTED) {
        portalState = 2;
        portalError = "WiFi 连接中断，请重试";
      } else if (millis() - portalConnectedMs > 1800) {
        closePortal();
      }
    } else if (portalState != 1 && portalActive && (millis() - portalStartMs > 600000)) {
      // Safety: don't leave the setup AP on forever.
      Serial.println("[PORTAL] idle timeout, closing AP");
      closePortal();
    }
  }

  // --- device HTTP server (config/reboot/OTA) ---
  if (deviceHttpActive) deviceHttp.handleClient();
  if (requestWsReconnect) {
    requestWsReconnect = false;
    ws.disconnect();
    wsConnected = false;
    wsStarted = false;
    startWs();
    Serial.printf("[DEV] WS reconnect -> %s:%u\n", cfg.host, cfg.port);
  }
  if (rebootAtMs && (long)(millis() - rebootAtMs) >= 0) {
    rebootAtMs = 0;
    Serial.println("[DEV] rebooting now");
    ESP.restart();
  }

  // --- WiFi 状态维护 + WebSocket 主循环（断线每 10 秒重试 STA）---
  static bool staWasUp = false;
  static unsigned long lastStaRetryMs = 0;
  bool staUp = (WiFi.status() == WL_CONNECTED && WiFi.localIP()[0] != 0);
  if (staUp) {
    if (!staWasUp) {
      staWasUp = true;
      WiFi.setSleep(false);
      esp_wifi_set_ps(WIFI_PS_NONE);
      Serial.printf("[DEV] WiFi OK ip=%s rssi=%d ps=%d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI(), (int)WiFi.getSleep());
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
      WiFi.setSleep(false);
      esp_wifi_set_ps(WIFI_PS_NONE);
      WiFi.begin(cfg.ssid, cfg.pass);
    }
  }

  // --- BOOT 键：短按关闭通知浮层，长按 2.5 秒进入 BOOT 配网热点 ---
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
