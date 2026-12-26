// ESP32-C3 Air101-LCD 0.96 英寸 160x80 天气显示器
// 天气来自 Open-Meteo 免费接口；位置固定为北京市石景山区（不依赖公网 IP 定位）。
// 三页：当前天气 / 详细数据 / 未来三天；左右键翻页，SELECT 立即刷新。
// 保留原 WiFi 配网流程（上电连接失败自动进入配网；也可在网页上主动进入配网）。

#include <Arduino.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <math.h>
#include "qrcode.h"
#include "cn_font.h"

#define SCREEN_W 160
#define SCREEN_H 80

// 参考 Air101-LCD-ESP32-C3: GPIO11 在这块板上常高, 改用 GPIO0 调背光
#define BACKLIGHT_PIN 0

// rotation(3) 横屏下的方向键映射(与参考项目 rotation(2) 竖屏不同):
// 屏幕旋转 90° 后, 原来的上/右/下/左按钮分别对应横屏的右/下/左/上。
// 注意 IO9=RIGHT 兼 BOOT, IO8=UP 是 strapping 脚, 上电/进下载时别按着
#define BTN_SELECT 4
#define BTN_UP 13
#define BTN_DOWN 8
#define BTN_LEFT 9
#define BTN_RIGHT 5

#define WIFI_CONNECT_TIMEOUT_MS 12000
#define WEATHER_FETCH_INTERVAL_MS 300000UL
#define WEATHER_RETRY_INTERVAL_MS 30000UL
#define WIFI_RECONNECT_INTERVAL_MS 5000UL
#define WIFI_LOST_TO_PROVISION_MS 60000UL

// Open-Meteo geocoding 对中文地名支持不好；此坐标取自 OpenStreetMap/Nominatim 的
// 石景山区行政边界中心。Open-Meteo 会返回网格点 (~39.8946, 116.2343) 的预报。
static const char WEATHER_URL[] =
  "http://api.open-meteo.com/v1/forecast?latitude=39.9046&longitude=116.2168"
  "&current=temperature_2m,relative_humidity_2m,apparent_temperature,is_day,"
  "precipitation,weather_code,wind_speed_10m,wind_direction_10m"
  "&daily=weather_code,temperature_2m_max,temperature_2m_min,"
  "precipitation_probability_max&timezone=auto&forecast_days=3";

TFT_eSPI tft = TFT_eSPI();
TFT_eSprite canvas = TFT_eSprite(&tft);

// 照片拟合结论: 这块 ST7735S 收到 12800 像素流后按 159 列栅格回绕扫描并整体 180° 显示,
// 即显示 (gx,gy) 处的内容来自流索引 k = 159*(AY-gy) + (AX-gx), 导致每行左移 1px 成菱形。
// pushCanvas() 先按逆映射重排到 pushBuf 再推送, 同时抵消 180° 翻转与 1px/行 斜切。
#define PANEL_AX 159
#define PANEL_AY 77
static uint16_t pushBuf[SCREEN_W * SCREEN_H];

static void pushCanvas() {
  const uint16_t *src = (const uint16_t *)canvas.getPointer();
  for (int gy = 0; gy <= PANEL_AY; gy++) {
    int k = 159 * (PANEL_AY - gy) + (PANEL_AX - 1);
    const uint16_t *s = src + gy * SCREEN_W + 1;
    for (int gx = 1; gx < SCREEN_W; gx++) pushBuf[k--] = *s++;
  }
  tft.setSwapBytes(false);
  tft.pushImage(0, 0, SCREEN_W, SCREEN_H, pushBuf);
}

// 深蓝夜色底的高对比 RGB565 配色
static const uint16_t COL_BG = 0x0883;
static const uint16_t COL_TEXT = 0xEF9F;
static const uint16_t COL_DIM = 0x9517;
static const uint16_t COL_LINE = 0x21C9;
static const uint16_t COL_CYAN = 0x5EBF;
static const uint16_t COL_GREEN = 0x6F36;
static const uint16_t COL_RED = 0xFB0C;
static const uint16_t COL_YELLOW = 0xFE89;
static const uint16_t COL_CLOUD = 0xD6FD;
static const uint16_t COL_SUN = 0xFE28;
static const uint16_t COL_MOON = 0xFF76;
static const uint16_t COL_RAIN = 0x7E1F;
static const uint16_t COL_SNOW = 0xDF9F;
static const uint16_t COL_FOG = 0xAE5A;
static const uint16_t COL_BOLT = 0xFF0B;

enum Mode { MODE_BOOT_CONNECT, MODE_BOOT_OK_WAIT, MODE_PROVISION, MODE_WEATHER };
enum ProvState { PROV_IDLE, PROV_CONNECTING, PROV_OK, PROV_FAIL };

static Mode mode = MODE_BOOT_CONNECT;
static ProvState provState = PROV_IDLE;

static WebServer server(80);
static DNSServer dnsServer;
static Preferences prefs;
static char apSsid[16];
static String savedSsid, savedPass;
static String pendingSsid, pendingPass;
static bool connectRequested = false;
static String attemptSsid, attemptPass;
static String failMsg;
static String connectedIp;
static uint32_t attemptStart = 0;
static uint32_t successAt = 0;
static bool provisionRequested = false;

static QRCode qr;
static uint8_t qrData[512];

struct DayWeather {
  char date[11];
  int code;
  int tmax;
  int tmin;
  int precipProb;
};

struct WeatherInfo {
  bool valid;
  float temp;
  float feels;
  float humidity;
  float precip;
  float windSpeed;
  int windDir;
  int code;
  bool isDay;
  int dayCount;
  DayWeather days[3];
  int baseMinute;
  uint32_t fetchedMs;
};
static WeatherInfo weather = {};
static String weatherError;
static int page = 0;
static bool requestFetch = false;
static bool weatherRefreshing = false;
static uint32_t nextFetchAt = 0;
static bool wasConnected = false;
static uint32_t wifiLostAt = 0;
static uint32_t lastReconnectAttempt = 0;

static char noticeText[20] = "";
static uint16_t noticeColor = COL_GREEN;
static uint32_t noticeUntil = 0;

struct BtnState {
  uint8_t pin;
  bool down;
  bool fired;
  uint32_t changedAt;
};
static BtnState btnSelect = { BTN_SELECT, false, false, 0 };
static BtnState btnLeft = { BTN_LEFT, false, false, 0 };
static BtnState btnRight = { BTN_RIGHT, false, false, 0 };

static const char WEATHER_HTML[] PROGMEM = R"rawliteral(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>北京市石景山区天气</title>
<style>
body{font-family:-apple-system,system-ui,sans-serif;margin:0;padding:16px;background:#0b1424;color:#e7eef8}
main{max-width:520px;margin:0 auto}
h1{font-size:21px;margin:2px 0 14px}
.card{background:#132238;border-radius:12px;padding:14px;margin-bottom:12px;box-shadow:0 1px 3px rgba(0,0,0,.25)}
.screen-wrap{text-align:center}
#screen{width:320px;max-width:100%;height:160px;image-rendering:pixelated;border-radius:8px;background:#000}
.big{font-size:42px;font-weight:700;line-height:1.15;color:#eef6ff}
.deg{font-size:20px;color:#9fb4cb;margin-left:4px}
#desc{font-size:19px;color:#73d8ff;margin:2px 0 6px}
.hint{font-size:12px;color:#9cb0c8;line-height:1.65}
.t{font-size:16px;font-weight:600;margin-bottom:8px}
.row{display:flex;align-items:center;gap:12px;padding:8px 0;border-bottom:1px solid #26354a}
.row:last-child{border-bottom:0}
.day{width:42px;color:#9cb0c8}
.cond{flex:1}
.range{font-variant-numeric:tabular-nums;color:#eef6ff}
.actions{display:flex;gap:8px;flex-wrap:wrap;margin:10px 0 10px}
button{flex:1 1 30%;padding:11px 8px;border:0;border-radius:9px;background:#1e6fbf;color:#fff;font-size:15px}
button.ghost{background:#27384f;flex:0 0 auto;margin-top:8px}
button:disabled{opacity:.55}
a{color:#73d8ff}
</style></head><body><main>
<h1>北京市石景山区天气</h1>
<div class="card"><div class="hint" style="text-align:center;margin-bottom:6px">设备屏幕</div>
<div class="screen-wrap"><img id="screen" src="/screen.bmp" alt="设备屏幕"></div></div>
<div class="card">
<div class="big"><span id="temp">--</span><span class="deg">°C</span></div>
<div id="desc">正在读取天气…</div>
<div id="sub" class="hint"></div>
</div>
<div class="card"><div class="t">未来三天</div><div id="daily" class="hint">加载中…</div></div>
<div class="actions">
<button onclick="goPage(0)">当前</button>
<button onclick="goPage(1)">详情</button>
<button onclick="goPage(2)">预报</button>
<button onclick="refresh()">刷新</button>
</div>
<button class="ghost" onclick="provision()">WiFi 配网</button>
<p id="status" class="hint">数据来源 Open-Meteo</p>
<p class="hint">设备 IP：<span id="ip">-</span> · <a href="/api/weather">JSON</a></p>
</main>
<script>
var $=function(id){return document.getElementById(id);};
var dayNames=['今天','明天','后天'];
function show(d){
  if(!d.valid){
    $('temp').textContent='--'; $('desc').textContent=d.error||'暂无天气数据'; $('sub').textContent='';
    $('daily').innerHTML='<div class="hint">等待联网刷新…</div>';
    $('status').textContent='当前无数据：'+(d.error||'尚未获取'); return;
  }
  var c=d.current;
  $('temp').textContent=c.temperature.toFixed(1);
  $('desc').textContent=c.description;
  $('sub').textContent='体感 '+c.feels_like.toFixed(1)+'° · 湿度 '+c.humidity+'% · 风速 '+c.wind_speed.toFixed(1)+' km/h '+c.wind_dir_name;
  var rows='';
  for(var i=0;i<d.daily.length;i++){
    var x=d.daily[i];
    rows+='<div class="row"><span class="day">'+dayNames[i]+'</span><span class="cond">'+x.description+'</span><span class="range">'+x.tmax+'° / '+x.tmin+'°</span></div>';
  }
  $('daily').innerHTML=rows;
  $('status').textContent='数据时刻 '+d.time+' · 来源 Open-Meteo';
}
function load(){
  fetch('/api/weather').then(function(r){return r.json();}).then(function(d){show(d);
    $('screen').src='/screen.bmp?t='+Date.now();}).catch(function(e){
    $('status').textContent='读取设备数据失败，请稍后重试';});
}
function goPage(n){
  fetch('/page?n='+n).then(function(){setTimeout(load,150);}).catch(function(){alert('操作失败');});
}
function refresh(){
  fetch('/refresh',{method:'POST'}).then(function(){setTimeout(load,1200);}).catch(function(){alert('刷新失败');});
}
function provision(){
  if(confirm('进入 WiFi 配网模式？设备会断开当前 WiFi，请连接热点 Air101-XXXX 后访问 192.168.4.1。')){
    fetch('/provision',{method:'POST'}).then(function(){
      document.body.innerHTML='<h1>WiFi 配网模式已开启</h1><p>请改用手机或电脑连接设备热点 Air101-XXXX，然后访问 http://192.168.4.1/ 配置 WiFi。</p>';
    }).catch(function(){alert('操作失败');});
  }
}
function loadStatus(){ fetch('/status').then(function(r){return r.json();}).then(function(s){$('ip').textContent=s.ip||'-';}).catch(function(){}); }
load(); loadStatus(); setInterval(load,60000);
</script></body></html>)rawliteral";

static const char INDEX_HTML[] PROGMEM = R"rawliteral(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>WiFi 配网</title>
<style>
body{font-family:-apple-system,system-ui,sans-serif;margin:0;padding:16px;background:#f5f6f8;color:#222}
h1{font-size:20px;margin:0 0 12px}
.card{background:#fff;border-radius:10px;padding:14px;margin-bottom:12px;box-shadow:0 1px 3px rgba(0,0,0,.08)}
.t{font-weight:600;margin-bottom:6px}
.net{display:flex;justify-content:space-between;padding:10px 8px;border-bottom:1px solid #eee;cursor:pointer}
.net:last-child{border-bottom:0}
.net.on{background:#e8f2ff;border-radius:6px}
.sig{color:#888;font-size:12px;white-space:nowrap;margin-left:10px}
input{width:100%;box-sizing:border-box;padding:11px;margin-top:8px;border:1px solid #ccc;border-radius:8px;font-size:15px}
button{width:100%;padding:12px;margin-top:12px;border:0;border-radius:8px;background:#1677ff;color:#fff;font-size:16px}
button:disabled{background:#9cc3ff}
#tip{font-size:14px;margin:10px 0 0;color:#333;min-height:20px}
.hint{color:#888;font-size:12px;line-height:1.6}
</style></head><body>
<h1>WiFi 配网</h1>
<div class="card">
<div class="t">选择 WiFi</div>
<div id="list"><div class="hint">正在扫描附近 WiFi...</div></div>
<input id="ssid" maxlength="32" placeholder="WiFi 名称（也可手动输入）">
<input id="pass" type="password" maxlength="64" placeholder="WiFi 密码（开放网络留空）">
<button id="btn" onclick="go()">连接</button>
<div id="tip"></div>
</div>
<p class="hint">配置成功后设备会自动连接并进入运行状态；如果路由器信号不好，重新上电会回到本页面。</p>
<script>
const $=id=>document.getElementById(id);
function sig(r){return r>-55?'强':r>-70?'中':'弱';}
async function scan(){
  try{
    const r=await fetch('/scan');const nets=await r.json();
    const box=$('list');box.innerHTML='';
    if(!nets.length){box.innerHTML='<div class="hint">未扫描到 WiFi，可手动输入名称</div>';return;}
    nets.forEach(n=>{
      const d=document.createElement('div');d.className='net';
      const a=document.createElement('span');a.textContent=n.s;
      const b=document.createElement('span');b.className='sig';b.textContent=sig(n.r)+(n.e?' 需密码':' 开放');
      d.appendChild(a);d.appendChild(b);
      d.onclick=()=>{
        $('ssid').value=n.s;
        document.querySelectorAll('.net').forEach(e=>e.classList.remove('on'));
        d.classList.add('on');
        if(n.e){$('pass').focus();}else{$('pass').value='';}
      };
      box.appendChild(d);
    });
  }catch(e){$('list').innerHTML='<div class="hint">扫描失败，请刷新页面重试</div>';}
}
async function go(){
  const s=$('ssid').value.trim(),p=$('pass').value;
  if(!s){$('tip').textContent='请选择或输入 WiFi 名称';return;}
  $('btn').disabled=true;$('tip').textContent='正在连接 '+s+' ...';
  try{
    await fetch('/connect',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'ssid='+encodeURIComponent(s)+'&pass='+encodeURIComponent(p)});
  }catch(e){$('tip').textContent='请求失败，请重试';$('btn').disabled=false;return;}
  let n=0;
  const t=setInterval(async()=>{
    try{
      const st=await (await fetch('/status')).json();
      if(st.state==='ok'){clearInterval(t);$('tip').textContent='连接成功！设备 IP：'+st.ip+'，可以关闭本页面了。';return;}
      if(st.state==='fail'){clearInterval(t);$('tip').textContent='连接失败：'+st.msg;$('btn').disabled=false;return;}
    }catch(e){}
    if(++n>40){clearInterval(t);$('tip').textContent='等待超时，请重试';$('btn').disabled=false;}
  },500);
}
scan();
</script></body></html>)rawliteral";

static void truncateStr(String &s, size_t maxLen) {
  if (s.length() > maxLen) {
    s.remove(maxLen - 3);
    s += "...";
  }
}

static String jsonEscape(const String &s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '\"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if ((unsigned char)c < 0x20) out += ' ';
    else out += c;
  }
  return out;
}

// 12px 中文字模：源码里的所有中文字符在编译前由 scripts/gen_font.py 扫描生成 cn_font.h。
static const uint8_t* nextUtf8(const uint8_t *p, uint16_t &ch) {
  uint8_t c = *p;
  if (c < 0x80) { ch = c; return p + 1; }
  if ((c & 0xE0) == 0xC0 && p[1]) { ch = ((c & 0x1F) << 6) | (p[1] & 0x3F); return p + 2; }
  if ((c & 0xF0) == 0xE0 && p[1] && p[2]) {
    ch = ((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    return p + 3;
  }
  if ((c & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
    ch = ((c & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
    return p + 4;
  }
  ch = '?'; return p + 1;
}

static const CnGlyph* findGlyph(uint16_t ch) {
  int lo = 0, hi = (int)CN_GLYPH_COUNT - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    if (CN_GLYPHS[mid].ch == ch) return &CN_GLYPHS[mid];
    if (CN_GLYPHS[mid].ch < ch) lo = mid + 1; else hi = mid - 1;
  }
  return nullptr;
}

static int textWidthCN(const char *s) {
  int w = 0;
  const uint8_t *p = (const uint8_t *)s;
  while (*p) {
    uint16_t ch;
    p = nextUtf8(p, ch);
    const CnGlyph *g = findGlyph(ch);
    w += g ? g->adv : 6;
  }
  return w;
}

static void drawTextCN(TFT_eSprite &g, int x, int y, const char *s, uint16_t fg) {
  const uint8_t *p = (const uint8_t *)s;
  while (*p) {
    uint16_t ch;
    p = nextUtf8(p, ch);
    const CnGlyph *gl = findGlyph(ch);
    if (!gl) gl = findGlyph('?');
    if (!gl) { x += 6; continue; }
    int adv = gl->adv;
    for (int r = 0; r < 13; r++) {
      uint16_t bits = gl->rows[r];
      if (!bits) continue;
      int yy = y + r;
      if (yy < 0 || yy >= SCREEN_H) continue;
      for (int b = 0; b < adv; b++) {
        if ((bits >> b) & 1) {
          int xx = x + b;
          if (xx >= 1 && xx < SCREEN_W) g.drawPixel(xx, yy, fg);
        }
      }
    }
    x += adv;
  }
}

static void drawTextRightCN(TFT_eSprite &g, int right, int y, const char *s, uint16_t fg) {
  drawTextCN(g, right - textWidthCN(s), y, s, fg);
}

// WMO weather code 的中文说明。当前页用详细一点的描述；预报行用短词避免与温度重叠。
static const char* weatherDesc(int c) {
  switch (c) {
    case 0: return "晴";
    case 1: return "大部晴朗";
    case 2: return "局部多云";
    case 3: return "阴";
    case 45: return "雾";
    case 48: return "雾凇";
    case 51: return "轻度毛毛雨";
    case 53: return "毛毛雨";
    case 55: return "冻毛毛雨";
    case 56: return "冻毛毛雨";
    case 57: return "冻毛毛雨";
    case 61: return "小雨";
    case 63: return "中雨";
    case 65: return "大雨";
    case 66: return "冻雨";
    case 67: return "强冻雨";
    case 71: return "小雪";
    case 73: return "中雪";
    case 75: return "大雪";
    case 77: return "雪粒";
    case 80: return "阵雨";
    case 81: return "中阵雨";
    case 82: return "强阵雨";
    case 85: return "阵雪";
    case 86: return "强阵雪";
    case 95: return "雷雨";
    case 96: return "雷雨冰雹";
    case 99: return "强雷雨冰雹";
    default: return "未知天气";
  }
}

static const char* weatherDescShort(int c) {
  switch (c) {
    case 0: return "晴";
    case 1: return "晴朗";
    case 2: return "多云";
    case 3: return "阴";
    case 45: return "雾";
    case 48: return "雾凇";
    case 51: return "毛毛雨";
    case 53: return "毛毛雨";
    case 55: return "冻毛雨";
    case 56: return "冻毛雨";
    case 57: return "冻毛雨";
    case 61: return "小雨";
    case 63: return "中雨";
    case 65: return "大雨";
    case 66: return "冻雨";
    case 67: return "冻雨";
    case 71: return "小雪";
    case 73: return "中雪";
    case 75: return "大雪";
    case 77: return "雪粒";
    case 80: return "阵雨";
    case 81: return "阵雨";
    case 82: return "阵雨";
    case 85: return "阵雪";
    case 86: return "阵雪";
    case 95: return "雷雨";
    case 96: return "雷雨冰雹";
    case 99: return "冰雹";
    default: return "未知";
  }
}

static const char* windDirName(int deg) {
  static const char* names[8] = {"北风","东北风","东风","东南风","南风","西南风","西风","西北风"};
  int i = ((int)lroundf(deg / 45.0f)) % 8;
  if (i < 0) i += 8;
  return names[i];
}

static void formatHHMM(int minutesOfDay, char *out, size_t n) {
  int m = minutesOfDay;
  if (m < 0) m = 0;
  m %= (24 * 60);
  snprintf(out, n, "%02d:%02d", m / 60, m % 60);
}

// ---------- 矢量小天气图标（纯像素画，无外部图片） ----------
static void drawDisc(TFT_eSprite &g, float cx, float cy, float r, uint16_t col) {
  int x0 = (int)floorf(cx - r), x1 = (int)ceilf(cx + r);
  int y0 = (int)floorf(cy - r), y1 = (int)ceilf(cy + r);
  for (int yy = y0; yy <= y1; yy++) {
    if (yy < 0 || yy >= SCREEN_H) continue;
    for (int xx = x0; xx <= x1; xx++) {
      if (xx < 0 || xx >= SCREEN_W) continue;
      float dx = xx - cx, dy = yy - cy;
      if (dx * dx + dy * dy <= r * r) g.drawPixel(xx, yy, col);
    }
  }
    }

static void drawSunMoon(TFT_eSprite &g, int cx, int cy, int s, bool isDay) {
  if (isDay) {
    float r = s * 0.20f;
    for (int k = 0; k < 8; k++) {
      float a = k * 0.7853982f;
      for (float t = r * 1.45f; t <= r * 1.95f; t += 0.65f) {
        drawDisc(g, cx + cosf(a) * t, cy + sinf(a) * t, r * 0.22f, COL_SUN);
      }
    }
    drawDisc(g, cx, cy, r, COL_SUN);
  } else {
    float r = s * 0.26f;
    drawDisc(g, cx, cy, r, COL_MOON);
    drawDisc(g, cx + r * 0.55f, cy - r * 0.28f, r * 0.86f, COL_BG);
  }
}

static void drawCloudAt(TFT_eSprite &g, int x, int y, int s, uint16_t col) {
  float u = s / 30.0f;
  drawDisc(g, x + 9 * u, y + 18 * u, 6 * u, col);
  drawDisc(g, x + 16 * u, y + 13 * u, 8 * u, col);
  drawDisc(g, x + 23 * u, y + 18 * u, 6.5f * u, col);
  int rx = x + (int)(8 * u), ry = y + (int)(19 * u);
  int rw = (int)(21 * u), rh = (int)(7 * u) + 1;
  for (int yy = ry; yy < ry + rh && yy < SCREEN_H; yy++)
    for (int xx = rx; xx < rx + rw && xx < SCREEN_W; xx++) g.drawPixel(xx, yy, col);
}

static void drawPrecip(TFT_eSprite &g, int x, int y, int s, bool snow) {
  int start = y + (int)(s * 0.72f);
  if (snow) {
    for (int i = 0; i < 3; i++) {
      int cx = x + (int)(s * (0.23f + 0.25f * i));
      int cy = start + ((i == 1) ? 2 : 0);
      drawDisc(g, cx, cy, (s >= 24) ? 1.2f : 0.8f, COL_SNOW);
    }
  } else {
    int len = (s >= 24) ? 7 : 4;
    for (int i = 0; i < 3; i++) {
      int x0 = x + (int)(s * (0.26f + 0.24f * i));
      int y0 = start + ((i == 1) ? 1 : 0);
      for (int j = 0; j < len; j++) {
        int xx = x0 - j / 3, yy = y0 + j;
        if (xx >= 0 && xx < SCREEN_W && yy >= 0 && yy < SCREEN_H) g.drawPixel(xx, yy, COL_RAIN);
      }
    }
  }
}

static void drawBolt(TFT_eSprite &g, int x, int y, int s) {
  int cx = x + s / 2, top = y + (int)(s * 0.58f);
  for (int i = 0; i < 5; i++) {
    g.drawPixel(cx + 1 - i / 2, top + i, COL_BOLT);
    g.drawPixel(cx + 2 - i / 2, top + i, COL_BOLT);
  }
  for (int i = 0; i < 5; i++) {
    g.drawPixel(cx - 2 + i / 2, top + 5 + i, COL_BOLT);
    g.drawPixel(cx - 1 + i / 2, top + 5 + i, COL_BOLT);
  }
}

static void drawWeatherIcon(TFT_eSprite &g, int x, int y, int s, int code, bool isDay) {
  bool rainLike = (code >= 51 && code <= 67) || (code >= 80 && code <= 82);
  bool snowLike = (code == 71 || code == 73 || code == 75 || code == 77 || code == 85 || code == 86);
  bool thunder = (code >= 95);
  bool fogLike = (code == 45 || code == 48);
  if (code <= 1) { drawSunMoon(g, x + s / 2, y + s / 2, s, isDay); return; }
  if (code == 2) {
    drawSunMoon(g, x + (int)(s * 0.28f), y + (int)(s * 0.30f), (int)(s * 0.56f), isDay);
    drawCloudAt(g, x, y, s, COL_CLOUD);
    return;
  }
  if (rainLike || snowLike || thunder || fogLike) {
    int cs = (int)(s * 0.80f);
    drawCloudAt(g, x, y, cs, COL_CLOUD);
    if (thunder) drawBolt(g, x, y, s);
    else if (rainLike) drawPrecip(g, x, y, s, false);
    else if (snowLike) drawPrecip(g, x, y, s, true);
    else {
      for (int i = 0; i < 3; i++) {
        int yy = y + (int)(s * 0.76f) + i * (s >= 24 ? 2 : 1);
        if (yy < SCREEN_H) for (int xx = x + 3; xx < x + s - 3; xx++) if (xx < SCREEN_W) g.drawPixel(xx, yy, COL_FOG);
      }
    }
    return;
  }
  drawCloudAt(g, x, y, s, COL_CLOUD);
}


// ---------- 三个页面：当前 / 详情 / 未来三天 ----------
static void drawWeatherHeader(TFT_eSprite &g) {
  drawTextCN(g, 2, 1, "北京市石景山区", COL_TEXT);
  if (noticeUntil && (int32_t)(millis() - noticeUntil) < 0) {
    drawTextRightCN(g, 157, 1, noticeText, noticeColor);
  } else if (weather.valid) {
    char tbuf[8], right[20];
    formatHHMM(weather.baseMinute, tbuf, sizeof(tbuf));
    snprintf(right, sizeof(right), "%d/3 %s", page + 1, tbuf);
    drawTextRightCN(g, 157, 1, right, COL_DIM);
  } else {
    char right[12];
    snprintf(right, sizeof(right), "%d/3 --:--", page + 1);
    drawTextRightCN(g, 157, 1, right, COL_DIM);
  }
  for (int x = 1; x < SCREEN_W; x++) g.drawPixel(x, 15, COL_LINE);
}

static void drawCurrentPage(TFT_eSprite &g) {
  char tb[16];
  int t = (int)lroundf(weather.temp);
  snprintf(tb, sizeof(tb), "%d", t);
  g.setFreeFont(&FreeSansBold18pt7b);
  g.setTextColor(COL_TEXT, COL_BG);
  g.setTextDatum(TL_DATUM);
  g.setTextSize(1);
  g.drawString(tb, 3, 17);
  int tw = g.textWidth(tb);
  g.setFreeFont(NULL);
  g.setTextFont(1);
  drawTextCN(g, 3 + tw + 1, 18, "°", COL_TEXT);
  drawWeatherIcon(g, 76, 17, 30, weather.code, weather.isDay);
  drawTextRightCN(g, 157, 26, weatherDescShort(weather.code), COL_CYAN);
  for (int x = 1; x < SCREEN_W; x++) g.drawPixel(x, 47, COL_LINE);

  char left[28], right[24];
  snprintf(left, sizeof(left), "体感 %d°", (int)lroundf(weather.feels));
  snprintf(right, sizeof(right), "湿度 %d%%", (int)lroundf(weather.humidity));
  drawTextCN(g, 2, 49, left, COL_TEXT);
  drawTextRightCN(g, 157, 49, right, COL_TEXT);

  char hi[16], lo[16], both[34];
  if (weather.dayCount > 0) {
    snprintf(hi, sizeof(hi), "高%d°", weather.days[0].tmax);
    snprintf(lo, sizeof(lo), "低%d°", weather.days[0].tmin);
  } else {
    strlcpy(hi, "高--°", sizeof(hi));
    strlcpy(lo, "低--°", sizeof(lo));
  }
  snprintf(both, sizeof(both), "%s %s", hi, lo);
  drawTextCN(g, 2, 63, both, COL_TEXT);
  if (weather.dayCount > 0) {
    snprintf(right, sizeof(right), "降水%d%%", weather.days[0].precipProb);
  } else {
    snprintf(right, sizeof(right), "降水--");
  }
  if (2 + textWidthCN(both) + 2 > 157 - textWidthCN(right)) {
    snprintf(right, sizeof(right), "%d%%", weather.dayCount > 0 ? weather.days[0].precipProb : 0);
  }
  drawTextCN(g, 157 - textWidthCN(right), 63, right, COL_CYAN);
}

static void drawDetailPage(TFT_eSprite &g) {
  char left[48], right[32], tbuf[8];
  snprintf(left, sizeof(left), "体感 %d°", (int)lroundf(weather.feels));
  snprintf(right, sizeof(right), "湿度 %d%%", (int)lroundf(weather.humidity));
  drawTextCN(g, 2, 18, left, COL_TEXT);
  drawTextRightCN(g, 157, 18, right, COL_TEXT);

  snprintf(left, sizeof(left), "风速 %.1f km/h", weather.windSpeed);
  strlcpy(right, windDirName(weather.windDir), sizeof(right));
  drawTextCN(g, 2, 32, left, COL_TEXT);
  drawTextRightCN(g, 157, 32, right, COL_TEXT);

  snprintf(left, sizeof(left), "降水 %.1fmm", weather.precip);
  if (weather.dayCount > 0) snprintf(right, sizeof(right), "降水概率 %d%%", weather.days[0].precipProb);
  else strlcpy(right, "降水概率 --", sizeof(right));
  drawTextCN(g, 2, 46, left, COL_TEXT);
  drawTextRightCN(g, 157, 46, right, COL_TEXT);

  formatHHMM(weather.baseMinute, tbuf, sizeof(tbuf));
  snprintf(left, sizeof(left), "更新 %s", tbuf);
  drawTextCN(g, 2, 60, left, COL_DIM);
  if (weatherError.length()) drawTextRightCN(g, 157, 60, "刷新失败", COL_RED);
  else drawTextRightCN(g, 157, 60, "Open-Meteo", COL_DIM);
}

static void drawForecastPage(TFT_eSprite &g) {
  static const char* dayNames[3] = { "今天", "明天", "后天" };
  for (int i = 0; i < 3; i++) {
    int y = 18 + i * 20;
    drawTextCN(g, 2, y, dayNames[i], COL_DIM);
    if (i >= weather.dayCount) {
      drawTextCN(g, 49, y, "暂无预报", COL_DIM);
      continue;
    }
    DayWeather &d = weather.days[i];
    drawWeatherIcon(g, 29, y - 2, 16, d.code, i == 0 ? weather.isDay : true);
    drawTextCN(g, 49, y, weatherDescShort(d.code), COL_TEXT);
    char range[24];
    snprintf(range, sizeof(range), "%d/%d°", d.tmax, d.tmin);
    drawTextRightCN(g, 157, y, range, COL_TEXT);
  }
}

static void drawWeatherStatusPage(TFT_eSprite &g, const char *msg) {
  drawTextCN(g, (SCREEN_W - textWidthCN(msg)) / 2, 26, msg, COL_TEXT);
  drawTextCN(g, (SCREEN_W - textWidthCN("按 SELECT 重试")) / 2, 44, "按 SELECT 重试", COL_DIM);
  drawTextCN(g, (SCREEN_W - textWidthCN("左右键翻页")) / 2, 62, "左右键翻页", COL_DIM);
}

static void drawWeatherScreen() {
  canvas.fillSprite(COL_BG);
  drawWeatherHeader(canvas);
  if (!weather.valid) {
    const char *msg = "正在获取天气…";
    if (weatherError.length()) msg = "天气获取失败";
    if (WiFi.status() != WL_CONNECTED) msg = "WiFi 已断开";
    drawWeatherStatusPage(canvas, msg);
  } else if (page == 0) drawCurrentPage(canvas);
  else if (page == 1) drawDetailPage(canvas);
  else drawForecastPage(canvas);
  pushCanvas();
}


// ---------- 联网获取天气：Open-Meteo 无需 API key ----------
static void showNotice(const char *text, uint16_t color, uint32_t durationMs) {
  strlcpy(noticeText, text, sizeof(noticeText));
  noticeColor = color;
  noticeUntil = millis() + durationMs;
}

static bool weatherFetchFailed(const char *msg) {
  weatherError = msg;
  Serial.printf("[weather] fetch failed: %s\n", msg);
  weatherRefreshing = false;
  nextFetchAt = millis() + WEATHER_RETRY_INTERVAL_MS;
  showNotice("刷新失败", COL_RED, 4000);
  drawWeatherScreen();
  return false;
}

static bool readJsonFloat(JsonVariantConst v, float &out) {
  if (v.isNull() || !v.is<float>()) return false;
  out = v.as<float>();
  return true;
}

static bool fetchWeatherNow() {
  requestFetch = false;
  weatherRefreshing = true;
  if (WiFi.status() != WL_CONNECTED) {
    weatherRefreshing = false;
    return weatherFetchFailed("WiFi 已断开");
  }
  HTTPClient http;
  http.setConnectTimeout(6000);
  http.setTimeout(8000);
  if (!http.begin(String(WEATHER_URL))) {
    http.end();
    return weatherFetchFailed("无法连接服务器");
  }
  int status = http.GET();
  if (status != HTTP_CODE_OK) {
    http.end();
    char msg[24];
    if (status < 0) snprintf(msg, sizeof(msg), "网络错误 %d", status);
    else snprintf(msg, sizeof(msg), "HTTP %d", status);
    return weatherFetchFailed(msg);
  }
  String payload = http.getString();
  http.end();
  if (payload.length() == 0) return weatherFetchFailed("返回为空");

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) return weatherFetchFailed("JSON 解析失败");
  JsonObject cur = doc["current"].as<JsonObject>();
  if (cur.isNull()) return weatherFetchFailed("缺少当前天气");
  const char *ct = cur["time"].as<const char*>();
  if (!ct) return weatherFetchFailed("缺少数据时刻");
  float temp, feels, hum, precip, wind;
  if (!readJsonFloat(cur["temperature_2m"], temp) ||
      !readJsonFloat(cur["apparent_temperature"], feels) ||
      !readJsonFloat(cur["relative_humidity_2m"], hum) ||
      !readJsonFloat(cur["precipitation"], precip) ||
      !readJsonFloat(cur["wind_speed_10m"], wind) ||
      cur["weather_code"].isNull() || cur["wind_direction_10m"].isNull() || cur["is_day"].isNull())
    return weatherFetchFailed("天气数据不完整");

  JsonArray dt = doc["daily"]["time"].as<JsonArray>();
  JsonArray dc = doc["daily"]["weather_code"].as<JsonArray>();
  JsonArray dmax = doc["daily"]["temperature_2m_max"].as<JsonArray>();
  JsonArray dmin = doc["daily"]["temperature_2m_min"].as<JsonArray>();
  JsonArray dpp = doc["daily"]["precipitation_probability_max"].as<JsonArray>();
  if (dt.isNull() || dc.isNull() || dmax.isNull() || dmin.isNull() || dpp.isNull())
    return weatherFetchFailed("缺少预报数据");
  int count = dt.size();
  if (dc.size() < count) count = dc.size();
  if (dmax.size() < count) count = dmax.size();
  if (dmin.size() < count) count = dmin.size();
  if (dpp.size() < count) count = dpp.size();
  if (count < 1) return weatherFetchFailed("预报为空");
  if (count > 3) count = 3;

  WeatherInfo w = {};
  w.temp = temp; w.feels = feels; w.humidity = hum; w.precip = precip; w.windSpeed = wind;
  w.windDir = cur["wind_direction_10m"].as<int>();
  w.code = cur["weather_code"].as<int>();
  w.isDay = cur["is_day"].as<int>() != 0;
  w.baseMinute = 12 * 60;
  if (strlen(ct) >= 16 && ct[10] == 'T' && ct[13] == ':') {
    int hh = (ct[11] - '0') * 10 + (ct[12] - '0');
    int mm = (ct[14] - '0') * 10 + (ct[15] - '0');
    if (hh >= 0 && hh < 24 && mm >= 0 && mm < 60) w.baseMinute = hh * 60 + mm;
  }
  w.dayCount = count;
  for (int i = 0; i < count; i++) {
    if (dt[i].isNull() || dc[i].isNull() || dmax[i].isNull() || dmin[i].isNull() || dpp[i].isNull()) {
      w.dayCount = i;
      break;
    }
    const char *date = dt[i].as<const char*>();
    if (!date) date = "";
    strlcpy(w.days[i].date, date, sizeof(w.days[i].date));
    w.days[i].code = dc[i].as<int>();
    w.days[i].tmax = (int)lroundf(dmax[i].as<float>());
    w.days[i].tmin = (int)lroundf(dmin[i].as<float>());
    w.days[i].precipProb = dpp[i].as<int>();
  }
  if (w.dayCount < 1) return weatherFetchFailed("预报内容无效");

  weather = w;
  weather.valid = true;
  weather.fetchedMs = millis();
  weatherError = "";
  weatherRefreshing = false;
  nextFetchAt = millis() + WEATHER_FETCH_INTERVAL_MS;
  showNotice("已更新", COL_GREEN, 2000);
  Serial.printf("[weather] OK %.1f C, %s, %d days\n", weather.temp, weatherDesc(weather.code), weather.dayCount);
  drawWeatherScreen();
  return true;
}


// ---------- 给网页与调试接口的 JSON ----------
static String weatherJson() {
  String out;
  out.reserve(1400);
  out += "{\"valid\":";
  out += weather.valid ? "true" : "false";
  out += ",\"location\":\"北京市石景山区\",\"page\":";
  out += String(page);
  out += ",\"refreshing\":";
  out += weatherRefreshing ? "true" : "false";
  if (!weather.valid) {
    String e = weatherError.length() ? weatherError : (WiFi.status() == WL_CONNECTED ? "正在获取天气…" : "WiFi 已断开");
    out += ",\"error\":\""; out += jsonEscape(e); out += "\"}";
    return out;
  }
  out += ",\"error\":\"";
  out += jsonEscape(weatherError);
  out += "\"";
  char tbuf[8];
  formatHHMM(weather.baseMinute, tbuf, sizeof(tbuf));
  out += ",\"time\":\""; out += tbuf; out += "\"";
  out += ",\"fetched_age_sec\":"; out += String((uint32_t)((millis() - weather.fetchedMs) / 1000));
  out += ",\"current\":{\"temperature\":"; out += String(weather.temp, 1);
  out += ",\"feels_like\":"; out += String(weather.feels, 1);
  out += ",\"humidity\":"; out += String((int)lroundf(weather.humidity));
  out += ",\"precipitation\":"; out += String(weather.precip, 1);
  out += ",\"weather_code\":"; out += String(weather.code);
  out += ",\"description\":\""; out += weatherDesc(weather.code); out += "\"";
  out += ",\"is_day\":"; out += weather.isDay ? "true" : "false";
  out += ",\"wind_speed\":"; out += String(weather.windSpeed, 1);
  out += ",\"wind_direction\":"; out += String(weather.windDir);
  out += ",\"wind_dir_name\":\""; out += windDirName(weather.windDir); out += "\"}";
  out += ",\"daily\":[";
  for (int i = 0; i < weather.dayCount; i++) {
    if (i) out += ',';
    DayWeather &d = weather.days[i];
    out += "{\"date\":\""; out += d.date; out += "\"";
    out += ",\"weather_code\":"; out += String(d.code);
    out += ",\"description\":\""; out += weatherDesc(d.code); out += "\"";
    out += ",\"tmax\":"; out += String(d.tmax);
    out += ",\"tmin\":"; out += String(d.tmin);
    out += ",\"precip_prob\":"; out += String(d.precipProb);
    out += '}';
  }
  out += "]}";
  return out;
}

static void putLE16(uint8_t *p, uint16_t v) { p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; }
static void putLE32(uint8_t *p, uint32_t v) { p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = (v >> 16) & 0xFF; p[3] = (v >> 24) & 0xFF; }

// 把当前 160x80 的彩色 sprite 编码为 24-bit BMP（无压缩，top-down），便于浏览器查看真实设备画面。
static void sendScreenBmp() {
  const int rowBytes = SCREEN_W * 3;
  const int dataBytes = rowBytes * SCREEN_H;
  uint8_t hdr[54] = {0};
  hdr[0] = 'B'; hdr[1] = 'M';
  putLE32(hdr + 2, 54 + dataBytes);
  putLE32(hdr + 10, 54);
  putLE32(hdr + 14, 40);
  putLE32(hdr + 18, (uint32_t)SCREEN_W);
  putLE32(hdr + 22, (uint32_t)(-SCREEN_H));
  putLE16(hdr + 26, 1);
  putLE16(hdr + 28, 24);
  putLE32(hdr + 30, 0);
  putLE32(hdr + 34, dataBytes);
  putLE32(hdr + 38, 2835);
  putLE32(hdr + 42, 2835);
  server.sendHeader("Cache-Control", "no-store, max-age=0");
  server.setContentLength(54 + dataBytes);
  server.send(200, "image/bmp", "");
  WiFiClient c = server.client();
  c.write(hdr, sizeof(hdr));
  uint8_t buf[SCREEN_W * 3];
  const uint16_t *src = (const uint16_t *)canvas.getPointer();
  for (int y = 0; y < SCREEN_H; y++) {
    const uint16_t *row = src + y * SCREEN_W;
    for (int x = 0; x < SCREEN_W; x++) {
      // TFT_eSPI's sprite buffer is stored in panel byte order; swap the 16-bit
      // word before decoding RGB565 for a normal little-endian BMP viewer.
      uint16_t raw = row[x];
      uint16_t px = (uint16_t)((raw >> 8) | (raw << 8));
      uint8_t r = (px >> 11) & 0x1F, g = (px >> 5) & 0x3F, b = px & 0x1F;
      r = (r << 3) | (r >> 2);
      g = (g << 2) | (g >> 4);
      b = (b << 3) | (b >> 2);
      buf[x * 3] = b; buf[x * 3 + 1] = g; buf[x * 3 + 2] = r;
    }
    c.write(buf, rowBytes);
    if ((y & 7) == 7) yield();
  }
}

static String elide(String s, size_t maxLen) { truncateStr(s, maxLen); return s; }

// ---------- 保留原配网页与强制门户；增加天气仪表盘 API ----------
static void setupWebServer() {
  server.on("/", HTTP_GET, []() {
    if (mode == MODE_PROVISION) server.send_P(200, "text/html; charset=utf-8", INDEX_HTML);
    else server.send_P(200, "text/html; charset=utf-8", WEATHER_HTML);
  });

  server.on("/screen.bmp", HTTP_GET, []() {
    sendScreenBmp();
  });

  server.on("/api/weather", HTTP_GET, []() {
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json; charset=utf-8", weatherJson());
  });

  server.on("/page", HTTP_GET, []() {
    int n = server.arg("n").toInt();
    if (n < 0 || n > 2) n = 0;
    page = n;
    if (mode == MODE_WEATHER) drawWeatherScreen();
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/refresh", HTTP_POST, []() {
    requestFetch = true;
    if (mode == MODE_WEATHER) {
      showNotice("刷新中…", COL_CYAN, 20000);
      drawWeatherScreen();
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/provision", HTTP_POST, []() {
    if (mode == MODE_WEATHER) provisionRequested = true;
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/scan", HTTP_GET, []() {
    int n = WiFi.scanNetworks();
    String out = "[";
    int count = 0;
    for (int i = 0; i < n && count < 20; i++) {
      String name = WiFi.SSID(i);
      if (name.length() == 0) continue;
      if (count) out += ",";
      out += "{\"s\":\"" + jsonEscape(name) + "\",\"r\":" + String(WiFi.RSSI(i)) +
             ",\"e\":" + (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? 0 : 1) + "}";
      count++;
    }
    WiFi.scanDelete();
    out += "]";
    server.send(200, "application/json", out);
  });

  server.on("/connect", HTTP_POST, []() {
    String s = server.arg("ssid");
    String p = server.arg("pass");
    if (s.length() == 0 || s.length() > 32 || p.length() > 64) {
      server.send(400, "application/json", "{\"ok\":false}");
      return;
    }
    pendingSsid = s;
    pendingPass = p;
    connectRequested = true;
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/status", HTTP_GET, []() {
    const char *st = "idle";
    if (provState == PROV_CONNECTING) st = "connecting";
    else if (provState == PROV_OK) st = "ok";
    else if (provState == PROV_FAIL) st = "fail";
    String ip = connectedIp;
    if (ip.length() == 0 && WiFi.status() == WL_CONNECTED) ip = WiFi.localIP().toString();
    String out = String("{\"state\":\"") + st + "\",\"ip\":\"" + jsonEscape(ip) +
                 "\",\"msg\":\"" + jsonEscape(failMsg) + "\",\"mode\":\"" +
                 (mode == MODE_WEATHER ? "weather" : "provision") + "\"}";
    server.send(200, "application/json", out);
  });

  server.onNotFound([]() {
    if (mode == MODE_PROVISION) {
      server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
      server.send(302, "text/plain", "");
    } else {
      server.send(404, "text/plain", "Not found");
    }
  });
}



// ---------------- 屏幕绘制 ----------------
static void drawMessageScreen(const char *title, const String &line2, const String &line3) {
  canvas.setFreeFont(NULL);
  canvas.setTextFont(1);
  canvas.setTextSize(1);
  canvas.fillSprite(TFT_BLACK);
  canvas.setTextDatum(MC_DATUM);
  canvas.setTextColor(TFT_CYAN, TFT_BLACK);
  canvas.drawString(title, SCREEN_W / 2, 14, 2);
  canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  canvas.drawString(line2.c_str(), SCREEN_W / 2, 39, 2);
  canvas.setTextColor(TFT_YELLOW, TFT_BLACK);
  canvas.drawString(line3.c_str(), SCREEN_W / 2, 61, 2);
  pushCanvas();
}

static void drawProvisioningScreen(const char *status) {
  canvas.setFreeFont(NULL);
  canvas.setTextFont(1);
  canvas.setTextSize(1);
  canvas.fillSprite(TFT_BLACK);

  // 二维码内容: 手机扫码直接加入本机热点 (WIFI:T:nopass;S:<ssid>;;)
  String payload = String("WIFI:T:nopass;S:") + apSsid + ";;";
  if (qrcode_initText(&qr, qrData, 2, ECC_LOW, payload.c_str()) == 0) {
    const int scale = 2;
    const int quiet = 4;  // 静区 4 模块
    const int n = qr.size;
    const int box = (n + 2 * quiet) * scale;
    const int qx = 2;
    const int qy = (SCREEN_H - box) / 2;
    canvas.fillRect(qx, qy, box, box, TFT_WHITE);
    for (int y = 0; y < n; y++) {
      for (int x = 0; x < n; x++) {
        if (qrcode_getModule(&qr, x, y)) {
          canvas.fillRect(qx + (quiet + x) * scale, qy + (quiet + y) * scale, scale, scale, TFT_BLACK);
        }
      }
    }
  }

  canvas.setTextDatum(TL_DATUM);
  canvas.setTextColor(TFT_CYAN, TFT_BLACK);
  canvas.drawString("WiFi SETUP", 72, 2, 1);
  canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  canvas.drawString("1.Scan QR", 72, 13, 1);
  canvas.drawString("2.Join AP", 72, 24, 1);
  canvas.setTextColor(TFT_YELLOW, TFT_BLACK);
  canvas.drawString(apSsid, 72, 35, 1);
  canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  canvas.drawString("3.Open IP", 72, 46, 1);
  canvas.drawString("192.168.4.1", 72, 57, 1);
  canvas.setTextColor(strstr(status, "FAIL") ? TFT_RED : TFT_GREEN, TFT_BLACK);
  canvas.drawString(status, 72, 68, 1);
  pushCanvas();
}

// ---------------- WiFi 配网（沿用原 Air101 小游戏网页流程） ----------------
static void loadSavedWifi() {
  prefs.begin("wifi", true);
  savedSsid = prefs.getString("ssid", "");
  savedPass = prefs.getString("pass", "");
  prefs.end();
}

static void saveWifi(const String &ssid, const String &pass) {
  prefs.begin("wifi", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
}

static void startProvisioning() {
  Serial.printf("[wifi] provisioning AP %s\n", apSsid);
  mode = MODE_PROVISION;
  provState = PROV_IDLE;
  connectRequested = false;
  provisionRequested = false;
  connectedIp = "";
  failMsg = "";
  wasConnected = false;
  wifiLostAt = 0;
  WiFi.disconnect();
  WiFi.mode(WIFI_AP_STA);  // AP 供手机连接, STA 用于扫描和发起连接
  WiFi.softAP(apSsid, nullptr, 1, 0, 4);
  dnsServer.start(53, "*", WiFi.softAPIP());
  server.begin();
  drawProvisioningScreen("Scan QR");
}

static void stopProvisioning() {
  dnsServer.stop();
  server.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
}

static void startBootConnect() {
  Serial.printf("[wifi] connecting to %s\n", savedSsid.c_str());
  mode = MODE_BOOT_CONNECT;
  WiFi.mode(WIFI_STA);
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  attemptStart = millis();
  drawMessageScreen("WiFi", elide(savedSsid, 18), "Connecting...");
}

static bool noticeShownLast = false;
static void enterWeather() {
  mode = MODE_WEATHER;
  page = 0;
  requestFetch = true;
  nextFetchAt = millis();
  wasConnected = false;
  wifiLostAt = 0;
  lastReconnectAttempt = 0;
  noticeShownLast = false;
  if (WiFi.status() == WL_CONNECTED) connectedIp = WiFi.localIP().toString();
  Serial.printf("[weather] online, IP %s\n", connectedIp.c_str());
  server.begin();  // 配网结束后重新启用 Web 仪表盘和 API
  drawWeatherScreen();
}

// ---------------- 按键：左右翻页，SELECT 立即刷新 ----------------
static bool buttonPressed(BtnState &b, uint32_t now) {
  bool raw = digitalRead(b.pin) == LOW;
  if (raw != b.down) {
    b.down = raw;
    b.changedAt = now;
    if (!raw) b.fired = false;
  }
  if (raw && !b.fired && (uint32_t)(now - b.changedAt) >= 35) {
    b.fired = true;
    return true;
  }
  return false;
}

static void handleWeatherButtons(uint32_t now) {
  if (buttonPressed(btnLeft, now)) {
    page = (page + 2) % 3;
    Serial.printf("[page] %d\n", page + 1);
    drawWeatherScreen();
  }
  if (buttonPressed(btnRight, now)) {
    page = (page + 1) % 3;
    Serial.printf("[page] %d\n", page + 1);
    drawWeatherScreen();
  }
  if (buttonPressed(btnSelect, now)) {
    requestFetch = true;
    nextFetchAt = now;
    showNotice("刷新中…", COL_CYAN, 20000);
    drawWeatherScreen();
  }
}

void setup() {
  Serial.begin(115200);
  delay(150);
  Serial.println("[boot] ESP32 weather display - Shijingshan, Beijing");
  pinMode(BTN_SELECT, INPUT_PULLUP);
  pinMode(BTN_UP, INPUT_PULLUP);
  pinMode(BTN_DOWN, INPUT_PULLUP);
  pinMode(BTN_LEFT, INPUT_PULLUP);
  pinMode(BTN_RIGHT, INPUT_PULLUP);
  pinMode(BACKLIGHT_PIN, OUTPUT);
  analogWrite(BACKLIGHT_PIN, 128);

  tft.init();
  tft.invertDisplay(false);
  tft.setRotation(3);
  tft.fillScreen(TFT_BLACK);
  canvas.createSprite(SCREEN_W, SCREEN_H);
  canvas.setTextFont(1);
  canvas.setTextSize(1);

  randomSeed((uint32_t)(ESP.getEfuseMac() ^ millis()));
  snprintf(apSsid, sizeof(apSsid), "Air101-%04X", (unsigned)(ESP.getEfuseMac() & 0xFFFF));
  loadSavedWifi();
  Serial.printf("[boot] saved ssid=%s\n", savedSsid.length() ? savedSsid.c_str() : "(none)");
  setupWebServer();
  if (savedSsid.length() > 0) startBootConnect();
  else startProvisioning();
}

void loop() {
  if (mode == MODE_PROVISION) {
    dnsServer.processNextRequest();
    server.handleClient();
    if (connectRequested) {
      connectRequested = false;
      attemptSsid = pendingSsid;
      attemptPass = pendingPass;
      provState = PROV_CONNECTING;
      failMsg = "";
      WiFi.disconnect(false, false);
      WiFi.mode(WIFI_AP_STA);
      WiFi.begin(attemptSsid.c_str(), attemptPass.c_str());
      attemptStart = millis();
      drawProvisioningScreen("Connecting");
    } else if (provState == PROV_CONNECTING) {
      wl_status_t st = WiFi.status();
      if (st == WL_CONNECTED) {
        connectedIp = WiFi.localIP().toString();
        saveWifi(attemptSsid, attemptPass);
        savedSsid = attemptSsid;
        savedPass = attemptPass;
        provState = PROV_OK;
        successAt = millis();
        drawMessageScreen("WiFi OK", elide(attemptSsid, 18), connectedIp);
      } else if (st == WL_CONNECT_FAILED || millis() - attemptStart > 15000) {
        WiFi.disconnect();
        failMsg = (st == WL_CONNECT_FAILED) ? "密码错误或连接失败" : "连接超时，请重试";
        provState = PROV_FAIL;
        drawProvisioningScreen("FAIL! Retry");
      }
    } else if (provState == PROV_OK) {
      if (millis() - successAt > 2200) {
        stopProvisioning();
        enterWeather();
      }
    }
    delay(2);
    return;
  }

  if (mode == MODE_BOOT_CONNECT) {
    wl_status_t st = WiFi.status();
    if (st == WL_CONNECTED) {
      connectedIp = WiFi.localIP().toString();
      drawMessageScreen("WiFi OK", elide(savedSsid, 18), connectedIp);
      successAt = millis();
      mode = MODE_BOOT_OK_WAIT;
    } else if (st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL ||
               millis() - attemptStart > WIFI_CONNECT_TIMEOUT_MS) {
      startProvisioning();
    }
    delay(5);
    return;
  }

  if (mode == MODE_BOOT_OK_WAIT) {
    if (millis() - successAt > 1500) enterWeather();
    delay(5);
    return;
  }

  if (mode == MODE_WEATHER) {
    server.handleClient();
    if (provisionRequested) {
      provisionRequested = false;
      startProvisioning();
      return;
    }

    uint32_t now = millis();
    bool connected = WiFi.status() == WL_CONNECTED;
    if (connected) {
      if (!wasConnected) {
        wasConnected = true;
        wifiLostAt = 0;
        connectedIp = WiFi.localIP().toString();
        requestFetch = true;
        nextFetchAt = now;
      }
      if (requestFetch || (int32_t)(now - nextFetchAt) >= 0) fetchWeatherNow();
    } else {
      if (wasConnected || wifiLostAt == 0) {
        wasConnected = false;
        wifiLostAt = now;
        connectedIp = "";
        weatherError = "WiFi 已断开";
        showNotice("WiFi 已断开", COL_RED, 3600000UL);
        drawWeatherScreen();
      }
      if (now - lastReconnectAttempt >= WIFI_RECONNECT_INTERVAL_MS) {
        lastReconnectAttempt = now;
        WiFi.reconnect();
      }
      if (now - wifiLostAt >= WIFI_LOST_TO_PROVISION_MS) {
        startProvisioning();
        return;
      }
    }

    handleWeatherButtons(now);
    bool active = noticeUntil && (int32_t)(millis() - noticeUntil) < 0;
    if (noticeShownLast && !active) drawWeatherScreen();
    noticeShownLast = active;
    delay(2);
    return;
  }
  delay(10);
}
