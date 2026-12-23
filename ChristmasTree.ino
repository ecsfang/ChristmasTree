// Christmas tree stand water meter - step 5: graph with clock time (NTP), 48 h history
// Board: LOLIN(WEMOS) D1 R2 & mini (ESP8266 core)
//
// Libraries:
//   - PubSubClient by Nick O'Leary (install via Library Manager)
//   - ESP8266WiFi, ESP8266WebServer, ESP8266mDNS, DNSServer (included in the ESP8266 core)
//
// What it does:
//   - Reads the meter's LED control signal on A0 and classifies it as ok / low / dry
//   - Publishes the state to Home Assistant over MQTT (auto discovery), once per
//     minute and immediately when the state changes
//   - Publishes the raw A0 signal (peak/average/min over 10 s) as a second HA sensor
//   - Gets the time from NTP (needs internet access from the home network)
//   - Serves a web page with a Christmas tree and a graph of the A0 signal with clock
//     times on the time axis (10 minutes live, 2 hours or 48 hours) on port 80.
//     The history is kept in RAM only and starts over after a reboot. The device also runs an
//     open access point with a captive portal, so joining that network opens the page.
//     The page is also reachable on the home network (http://julgran.local/ or its IP).

#include <Arduino.h>
#include <time.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <DNSServer.h>
#include <PubSubClient.h>
#include <user_interface.h>   // wifi_softap_dhcps_status() / wifi_softap_dhcps_start()

// ---------------------------------------------------------------------------
// User settings - fill these in
// ---------------------------------------------------------------------------
// secrets.h must define: WIFI_SSID, WIFI_PASSW, MQTT_SERVER, MQTT_PORT,
// MQTT_USER, MQTT_PASSW, AP_SSID and HOSTNAME
#include "secrets.h"

#define ENABLE_AP    1                  // 1 = also run the open access point, 0 = home network only

// ---------------------------------------------------------------------------
// Signal classification (raw ADC counts, 0..1023 ~ 0..3.2 V on the A0 pin)
// ---------------------------------------------------------------------------
constexpr uint32_t SAMPLE_INTERVAL_MS = 5;
constexpr uint32_t WINDOW_MS          = 1000;
constexpr uint16_t OK_MAX_RAW         = 60;    // below this the LED is off
constexpr uint16_t BLINK_HIGH_RAW     = 950;   // reaching this level means blinking
constexpr uint8_t  CONFIRM_WINDOWS    = 3;     // identical windows needed to change state
constexpr float    ADC_FULL_SCALE_V   = 3.2f;  // voltage at the A0 pin that gives 1023 (D1 mini divider)

// Graph history in two ring buffers. A point is min/avg/max of a time slot, packed in 32 bits.
//   fine:   one point per 1 s window, FINE_LEN points    (10 minutes, 2.4 kB RAM)
//   coarse: one point per COARSE_WINDOWS windows (1 min), COARSE_LEN points (48 hours, 11.5 kB RAM)
// If the free heap in the status line gets low, reduce COARSE_LEN.
constexpr uint16_t FINE_LEN       = 600;
constexpr uint16_t COARSE_LEN     = 2880;
constexpr uint8_t  COARSE_WINDOWS = 60;

// Clock (NTP) for the time axis of the graph
static const char *TIMEZONE    = "CET-1CEST,M3.5.0,M10.5.0/3";   // Europe/Stockholm
static const char *NTP_SERVER1 = "pool.ntp.org";
static const char *NTP_SERVER2 = "time.google.com";

// ---------------------------------------------------------------------------
// MQTT
// ---------------------------------------------------------------------------
constexpr uint32_t MQTT_REPORT_MS = 60000;  // periodic report interval (state)
constexpr uint32_t MQTT_SIGNAL_MS = 10000;  // report interval for the raw signal sensor
constexpr uint32_t MQTT_RETRY_MS  = 10000;  // reconnect interval

// Diagnostics / WiFi supervision
constexpr uint32_t STATUS_LOG_MS  = 10000;  // periodic status line on Serial
constexpr uint32_t STA_RETRY_MS   = 15000;  // pause between home WiFi connect attempts

static const char *TOPIC_STATE  = "julgran/vatten/state";
static const char *TOPIC_ATTR   = "julgran/vatten/attributes";
static const char *TOPIC_AVAIL  = "julgran/vatten/status";
static const char *TOPIC_CONFIG = "homeassistant/sensor/julgran_vatten/config";
static const char *TOPIC_SIGNAL = "julgran/vatten/signal";
static const char *TOPIC_SIGNAL_CONFIG = "homeassistant/sensor/julgran_signal/config";

// Home Assistant MQTT discovery payload for the raw A0 signal (peak over 10 s as the state,
// min/avg/volt as attributes). Belongs to the same device as the state sensor.
static const char DISCOVERY_SIGNAL_JSON[] =
  "{\"name\":\"Signal\","
  "\"uniq_id\":\"julgran_vatten_signal\","
  "\"stat_t\":\"julgran/vatten/signal\","
  "\"val_tpl\":\"{{ value_json.max }}\","
  "\"json_attr_t\":\"julgran/vatten/signal\","
  "\"avty_t\":\"julgran/vatten/status\","
  "\"stat_cla\":\"measurement\","
  "\"icon\":\"mdi:sine-wave\","
  "\"dev\":{\"ids\":[\"julgran_vatten\"]}}";

// Home Assistant MQTT discovery payload (enum sensor with the three states)
static const char DISCOVERY_JSON[] =
  "{\"name\":\"Vatten\","
  "\"uniq_id\":\"julgran_vatten_state\","
  "\"stat_t\":\"julgran/vatten/state\","
  "\"json_attr_t\":\"julgran/vatten/attributes\","
  "\"avty_t\":\"julgran/vatten/status\","
  "\"dev_cla\":\"enum\","
  "\"options\":[\"ok\",\"low\",\"dry\"],"
  "\"icon\":\"mdi:pine-tree\","
  "\"dev\":{\"ids\":[\"julgran_vatten\"],\"name\":\"Julgransfot\","
  "\"mf\":\"DIY\",\"mdl\":\"Lolin D1 Mini\"}}";

// ---------------------------------------------------------------------------
// Web page (served from flash)
// ---------------------------------------------------------------------------
static const char PAGE[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="sv"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Julgransfot</title>
<style>
:root{--bg:#0b1d2a;--fg:#eaf3fa}
*{box-sizing:border-box}
body{--c:#8aa0b0;margin:0;min-height:100vh;display:flex;flex-direction:column;
  align-items:center;justify-content:center;color:var(--fg);
  background:radial-gradient(circle at 50% 30%,#12344a,var(--bg));
  font-family:system-ui,-apple-system,Segoe UI,sans-serif}
body.ok{--c:#3aa0ff}
body.low{--c:#ffb020}
body.dry{--c:#ff4d4d}
h1{font-size:1.2rem;font-weight:500;margin:.8rem 0 0;opacity:.8}
svg{width:min(70vw,320px,26vh);height:auto}   /* small enough to leave room for the graph on a phone */
#msg{font-size:1.25rem;font-weight:600;margin:.4rem 1rem;text-align:center;color:var(--c)}
#meta{font-size:.75rem;opacity:.55;margin:.2rem 1rem .8rem;text-align:center}
#graph{width:min(94vw,560px);height:min(190px,28vh);margin:0 0 .3rem;border-radius:10px;
  background:rgba(255,255,255,.04)}
#legend{font-size:.7rem;opacity:.55;margin:0 1rem 1rem;text-align:center}
#views{display:flex;gap:.4rem;margin:0 0 .5rem}
#views button{font:inherit;font-size:.75rem;color:var(--fg);background:rgba(255,255,255,.07);
  border:1px solid rgba(255,255,255,.15);border-radius:999px;padding:.25rem .8rem;cursor:pointer}
#views button.on{background:var(--c);border-color:var(--c);color:#0b1d2a;font-weight:600}
.t1{fill:#2fae63}.t2{fill:#25975a}.t3{fill:#1c7f4a}
#star{fill:#ffd34d}
.b{animation:tw 2s ease-in-out infinite}
.b:nth-of-type(2n){animation-delay:.7s}
.b:nth-of-type(3n){animation-delay:1.3s}
@keyframes tw{0%,100%{opacity:1}50%{opacity:.35}}
#bowl{fill:rgba(255,255,255,.06);stroke:var(--c);stroke-width:3}
#water{fill:var(--c);opacity:.8;transform:translateY(62px);transition:transform 1.5s ease}
body.ok #water{transform:translateY(9px)}
body.low #water{transform:translateY(40px)}
body.dry #water{transform:translateY(60px)}
body.dry #bowl{animation:bl 1s steps(1) infinite}
@keyframes bl{50%{opacity:.15}}
</style></head><body>
<h1>Julgransfot</h1>
<svg viewBox="0 0 240 330" role="img" aria-label="Julgran med vattenfot">
<defs><clipPath id="clip"><path d="M60 255H180L165 310Q164 316 158 316H82Q76 316 75 310Z"/></clipPath></defs>
<polygon class="t3" points="120,125 45,235 195,235"/>
<polygon class="t2" points="120,70 65,160 175,160"/>
<polygon class="t1" points="120,30 85,95 155,95"/>
<polygon id="star" points="120,8 123.5,17.2 133.3,17.7 125.7,23.9 128.2,33.3 120,28 111.8,33.3 114.3,23.9 106.7,17.7 116.5,17.2"/>
<circle class="b" cx="112" cy="60" r="4" fill="#ff5a5a"/>
<circle class="b" cx="130" cy="85" r="4" fill="#ffd34d"/>
<circle class="b" cx="94" cy="120" r="4" fill="#5ad1ff"/>
<circle class="b" cx="140" cy="130" r="4" fill="#ff5a5a"/>
<circle class="b" cx="110" cy="170" r="4" fill="#ffd34d"/>
<circle class="b" cx="75" cy="205" r="4" fill="#5ad1ff"/>
<circle class="b" cx="150" cy="200" r="4" fill="#ff5a5a"/>
<circle class="b" cx="120" cy="222" r="4" fill="#ffd34d"/>
<rect x="108" y="235" width="24" height="30" fill="#7a4b24"/>
<g clip-path="url(#clip)"><rect id="water" x="55" y="255" width="130" height="62"/></g>
<path id="bowl" d="M60 255H180L165 310Q164 316 158 316H82Q76 316 75 310Z"/>
</svg>
<div id="msg">Startar...</div>
<div id="meta"></div>
<div id="views"><button class="on">10 min</button><button>2 tim</button><button>48 tim</button></div>
<canvas id="graph"></canvas>
<div id="legend"></div>
<script>
// Status texts per state
const texts={ok:"Vattnet är OK",low:"Vattnet börjar sjunka - fyll på snart",
  dry:"Torrt! Fyll på vatten nu",unknown:"Startar...",offline:"Ingen kontakt med mätaren"};
const elMsg=document.getElementById('msg');
const elMeta=document.getElementById('meta');
const elLegend=document.getElementById('legend');
const btns=document.querySelectorAll('#views button');
const cv=document.getElementById('graph');
const ctx=cv.getContext('2d');

// Graph views. src 0 = fine data (one point per second), src 1 = coarse data (one per minute)
const VIEWS=[{src:0,pts:600,label:'10 minuterna',lead:'-10 min'},
             {src:1,pts:120,label:'2 timmarna',lead:'-2 tim'},
             {src:1,pts:2880,label:'48 timmarna',lead:'-48 tim'}];
let view=Math.min(2,Math.max(0,parseInt(location.hash.slice(1))||0));

// Graph data: [min,avg,max] per point, oldest first
let F=[],fseq=-1,fcap=600;           // fine
let Q=[],qseq=-1,qcap=2880,qstep=60; // coarse
let T={ok:60,hi:950};
let tNow=0;                          // device clock in ms (0 until NTP has set it)
let lastQ=0;

const hhmm=d=>d.toLocaleTimeString('sv-SE',{hour:'2-digit',minute:'2-digit'});

// Distance between time ticks for a time span
function tickInterval(spanMs){
  if(spanMs<=15*60e3)return 2*60e3;     // 10 min view: every 2 min
  if(spanMs<=3*3600e3)return 30*60e3;   // 2 h view: every 30 min
  return 6*3600e3;                      // 48 h view: every 6 h
}

function selectView(i){
  view=i;
  btns.forEach((b,k)=>b.classList.toggle('on',k===i));
  const v=VIEWS[i];
  elLegend.textContent='Signal på A0 (0-1023), senaste '+v.label+'. Linje = högsta värde per '+
    (v.src?'minut':'sekund')+', ljus linje = medel, band = min-max.';
  lastQ=0;   // fetch the coarse data at the next tick
  draw();
}
btns.forEach((b,i)=>b.addEventListener('click',()=>selectView(i)));

function draw(){
  const v=VIEWS[view];
  const step=v.src?qstep:1;
  const N=Math.min(v.pts,v.src?qcap:fcap);        // number of points on the x axis
  const A=(v.src?Q:F).slice(-N);
  const dpr=window.devicePixelRatio||1,w=cv.clientWidth,h=cv.clientHeight;
  if(cv.width!==Math.round(w*dpr)||cv.height!==Math.round(h*dpr)){
    cv.width=Math.round(w*dpr);cv.height=Math.round(h*dpr);
  }
  ctx.setTransform(dpr,0,0,dpr,0,0);
  ctx.clearRect(0,0,w,h);
  const L=68,R=8,Tp=10,B=20,pw=w-L-R,ph=h-Tp-B;
  const x=i=>L+pw*(i+N-A.length)/(N-1);           // newest point at the right edge
  const y=v=>Tp+ph*(1-v/1023);
  const col=getComputedStyle(document.body).getPropertyValue('--c').trim()||'#8aa0b0';
  const hline=v=>{ctx.beginPath();ctx.moveTo(L,y(v));ctx.lineTo(w-R,y(v));ctx.stroke();};

  // Tinted zones that match the classifier: ok (blue), low (amber), dry (red)
  const zones=[[0,T.ok,'58,160,255','OK'],[T.ok,T.hi,'255,176,32','Lågt'],[T.hi,1023,'255,77,77','Torrt!']];
  ctx.font='bold 11px system-ui,sans-serif';
  ctx.textAlign='left';
  for(const z of zones){
    ctx.fillStyle='rgba('+z[2]+',.08)';
    ctx.fillRect(L,y(z[1]),pw,y(z[0])-y(z[1]));
    ctx.fillStyle='rgb('+z[2]+')';
    ctx.fillText(z[3],5,y((z[0]+z[1])/2)+4);       // zone name at the left edge of the y axis
  }

  // Grid and y axis labels
  ctx.font='10px system-ui,sans-serif';
  ctx.lineWidth=1;
  ctx.strokeStyle='rgba(234,243,250,.12)';
  ctx.fillStyle='rgba(234,243,250,.55)';
  ctx.textAlign='right';
  for(const val of [0,256,512,768,1023]){hline(val);ctx.fillText(val,L-5,y(val)+3);}

  // Thresholds used by the classifier
  ctx.setLineDash([4,4]);
  ctx.strokeStyle='rgba(255,176,32,.7)';hline(T.ok);
  ctx.strokeStyle='rgba(255,77,77,.7)';hline(T.hi);
  ctx.setLineDash([]);

  // Time axis. The newest point is "now"; the clock comes from the device (NTP).
  ctx.fillStyle='rgba(234,243,250,.55)';
  if(tNow>0){
    const span=(N-1)*step*1000,t0=tNow-span,iv=tickInterval(span);
    const off=new Date(tNow).getTimezoneOffset()*60000;
    ctx.textAlign='center';
    ctx.strokeStyle='rgba(234,243,250,.08)';
    for(let tk=Math.ceil((t0-off)/iv)*iv+off;tk<=tNow;tk+=iv){
      const px=L+pw*(tk-t0)/span,d=new Date(tk);
      ctx.beginPath();ctx.moveTo(px,Tp);ctx.lineTo(px,Tp+ph);ctx.stroke();
      const midnight=d.getHours()===0&&d.getMinutes()===0;
      ctx.fillText(span>24*3600e3&&midnight?d.toLocaleDateString('sv-SE',{weekday:'short'}):hhmm(d),
                   Math.min(Math.max(px,L+12),w-R-12),h-5);
    }
  }else{
    ctx.textAlign='left';ctx.fillText(v.lead,L,h-5);
    ctx.textAlign='right';ctx.fillText('nu',w-R,h-5);
  }

  if(A.length>1){
    // Min-max band
    ctx.beginPath();
    A.forEach((p,i)=>{i?ctx.lineTo(x(i),y(p[2])):ctx.moveTo(x(i),y(p[2]));});
    for(let i=A.length-1;i>=0;i--)ctx.lineTo(x(i),y(A[i][0]));
    ctx.closePath();
    ctx.globalAlpha=.25;ctx.fillStyle=col;ctx.fill();ctx.globalAlpha=1;
    // Average (thin) and max (bold)
    const line=(k,style,lw)=>{
      ctx.beginPath();
      A.forEach((p,i)=>{i?ctx.lineTo(x(i),y(p[k])):ctx.moveTo(x(i),y(p[k]));});
      ctx.strokeStyle=style;ctx.lineWidth=lw;ctx.stroke();
    };
    line(1,'rgba(234,243,250,.55)',1);
    line(2,col,2);
  }
}

// Fetches the coarse points that are new since the last fetch (the whole history the first time)
async function loadCoarse(){
  try{
    const r=await fetch('/hist?since='+qseq,{cache:'no-store'});
    const d=await r.json();
    if(d.reset)Q=[];
    for(const p of d.pts)Q.push(p);
    if(Q.length>d.cap)Q.splice(0,Q.length-d.cap);
    qseq=d.seq;qcap=d.cap;qstep=d.step;
  }catch(e){}
}

async function tick(){
  try{
    // Only new fine points are fetched; since=-1 returns the whole history
    const r=await fetch('/api?since='+fseq,{cache:'no-store'});
    const d=await r.json();
    if(d.reset)F=[];
    for(const p of d.pts)F.push(p);
    if(F.length>d.cap)F.splice(0,F.length-d.cap);
    fseq=d.seq;fcap=d.cap;T.ok=d.ok;T.hi=d.hi;
    tNow=d.t>0?d.t*1000:0;

    document.body.className=d.state;
    elMsg.textContent=texts[d.state]||texts.unknown;
    elMeta.textContent='Signal nu '+d.raw+' ('+(d.raw*3.2/1023).toFixed(2)+' V), senaste sekunden min '+d.min+
      ' / medel '+d.avg+' / max '+d.max+' - MQTT '+(d.mqtt?'ansluten':'ej ansluten');

    // The long views use the coarse data, which only changes once per minute
    if(VIEWS[view].src===1&&Date.now()-lastQ>20000){lastQ=Date.now();await loadCoarse();}
    draw();
  }catch(e){
    document.body.className='offline';
    elMsg.textContent=texts.offline;
    elMeta.textContent='';
  }
  setTimeout(tick,1000);
}
window.addEventListener('resize',draw);
selectView(view);
tick();
</script></body></html>)rawliteral";

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
// Ring buffer type. Must be defined before the first function: the Arduino IDE inserts
// automatic function prototypes there, and they use this type.
struct Ring {
  uint32_t *data;       // min | avg << 10 | max << 20 (each value 0..1023)
  uint16_t  cap;
  uint16_t  head;       // next write position
  uint16_t  count;      // number of valid points
  uint32_t  seq;        // total number of points pushed since boot
};
enum class WaterState : uint8_t { Unknown, Ok, Low, Dry };

static const char *stateName(WaterState s) {
  switch (s) {
    case WaterState::Ok:  return "ok";
    case WaterState::Low: return "low";
    case WaterState::Dry: return "dry";
    default:              return "unknown";
  }
}

static const IPAddress AP_IP(192, 168, 4, 1);

static DNSServer        dns;
static ESP8266WebServer server(80);
static WiFiClient       wifiClient;
static PubSubClient     mqtt(wifiClient);

// ADC window statistics
static uint32_t lastSampleMs = 0;
static uint32_t lastWindowMs = 0;
static uint16_t winMin = 1023;
static uint16_t winMax = 0;
static uint32_t winSum = 0;
static uint16_t winCnt = 0;

// Result of the last finished window (for web page and MQTT attributes)
static uint16_t lastMin = 0;
static uint16_t lastMax = 0;
static float    lastAvg = 0.0f;
static uint16_t lastRaw = 0;         // most recent single sample

// Ring buffers with the history for the graph on the web page
static uint32_t fineData[FINE_LEN];
static uint32_t coarseData[COARSE_LEN];
static Ring fineRing   = {fineData,   FINE_LEN,   0, 0, 0};
static Ring coarseRing = {coarseData, COARSE_LEN, 0, 0, 0};

// The 1 s windows of the coarse point that is being built
static uint16_t cMin = 1023;
static uint16_t cMax = 0;
static float    cSum = 0.0f;
static uint8_t  cCnt = 0;

static bool ntpLogged = false;

// Statistics for the raw signal sensor in Home Assistant (reset after each report)
static uint16_t ivMin = 1023;
static uint16_t ivMax = 0;
static float    ivSum = 0.0f;
static uint16_t ivCnt = 0;
static uint32_t lastSignalMs = 0;

// Debounced state
static WaterState stableState    = WaterState::Unknown;
static WaterState candidateState = WaterState::Unknown;
static uint8_t    candidateCount = 0;
static bool       stateChanged   = false;

static uint32_t lastMqttTryMs = 0;
static uint32_t lastPublishMs = 0;
static bool     mdnsStarted   = false;

static uint32_t lastStaTryMs  = 0;
static uint32_t lastStatusMs  = 0;
static bool     mqttWasUp     = false;

// WiFi event handlers must stay alive, otherwise the callbacks are removed
static WiFiEventHandler staConnectedHandler;
static WiFiEventHandler gotIpHandler;
static WiFiEventHandler staDisconnectedHandler;
static WiFiEventHandler apJoinHandler;
static WiFiEventHandler apLeaveHandler;

// ---------------------------------------------------------------------------
// Classification
// ---------------------------------------------------------------------------
static WaterState classifyWindow(uint16_t maxValue) {
  if (maxValue >= BLINK_HIGH_RAW) return WaterState::Dry;
  if (maxValue >= OK_MAX_RAW)     return WaterState::Low;
  return WaterState::Ok;
}

// Accept a new state only after CONFIRM_WINDOWS identical windows in a row.
// The very first window sets the state directly.
static void updateState(WaterState windowState) {
  if (stableState == WaterState::Unknown) {
    stableState  = windowState;
    stateChanged = true;
    return;
  }
  if (windowState == stableState) {
    candidateCount = 0;
    return;
  }
  if (windowState == candidateState) {
    candidateCount++;
  } else {
    candidateState = windowState;
    candidateCount = 1;
  }
  if (candidateCount >= CONFIRM_WINDOWS) {
    stableState    = candidateState;
    candidateCount = 0;
    stateChanged   = true;
  }
}

static void ringPush(Ring &r, uint16_t mn, uint16_t av, uint16_t mx) {
  r.data[r.head] = mn | (static_cast<uint32_t>(av) << 10) | (static_cast<uint32_t>(mx) << 20);
  r.head = (r.head + 1) % r.cap;
  if (r.count < r.cap) r.count++;
  r.seq++;
}

// Called once per finished 1 s window
static void histAdd(uint16_t mn, uint16_t av, uint16_t mx) {
  ringPush(fineRing, mn, av, mx);

  if (mn < cMin) cMin = mn;
  if (mx > cMax) cMax = mx;
  cSum += av;
  if (++cCnt >= COARSE_WINDOWS) {
    ringPush(coarseRing, cMin, static_cast<uint16_t>(cSum / cCnt + 0.5f), cMax);
    cMin = 1023;
    cMax = 0;
    cSum = 0.0f;
    cCnt = 0;
  }
}

// Seconds since 1970 (UTC), or 0 until NTP has set the clock
static uint32_t epochNow() {
  const time_t t = time(nullptr);
  return t > 1700000000 ? static_cast<uint32_t>(t) : 0;
}

// Local time as HH:MM:SS for the Serial log
static const char *clockText() {
  static char buf[12];
  const uint32_t t = epochNow();
  if (t == 0) return "--:--:--";
  const time_t tt = static_cast<time_t>(t);
  struct tm lt;
  localtime_r(&tt, &lt);
  strftime(buf, sizeof(buf), "%H:%M:%S", &lt);
  return buf;
}

static void resetSignalStats() {
  ivMin = 1023;
  ivMax = 0;
  ivSum = 0.0f;
  ivCnt = 0;
}

static void sampleAdc() {
  const uint32_t now = millis();

  if (now - lastSampleMs >= SAMPLE_INTERVAL_MS) {
    lastSampleMs = now;

    // analogRead can return 1024 at saturation, clamp to 10 bits
    uint16_t raw = analogRead(A0);
    if (raw > 1023) raw = 1023;
    lastRaw = raw;

    if (raw < winMin) winMin = raw;
    if (raw > winMax) winMax = raw;
    winSum += raw;
    winCnt++;
  }

  if (now - lastWindowMs >= WINDOW_MS) {
    lastWindowMs = now;

    if (winCnt > 0) {
      lastMin = winMin;
      lastMax = winMax;
      lastAvg = static_cast<float>(winSum) / winCnt;

      histAdd(lastMin, static_cast<uint16_t>(lastAvg + 0.5f), lastMax);

      // Accumulate for the next signal report to Home Assistant
      if (lastMin < ivMin) ivMin = lastMin;
      if (lastMax > ivMax) ivMax = lastMax;
      ivSum += lastAvg;
      ivCnt++;

      const WaterState windowState = classifyWindow(winMax);
      updateState(windowState);

      Serial.printf("min=%4u  max=%4u  avg=%6.1f  window=%-3s  state=%s\n",
                    lastMin, lastMax, lastAvg,
                    stateName(windowState), stateName(stableState));
    }

    winMin = 1023;
    winMax = 0;
    winSum = 0;
    winCnt = 0;
  }
}

// ---------------------------------------------------------------------------
// MQTT
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Diagnostics (Serial log)
// ---------------------------------------------------------------------------
static const char *disconnectReasonText(int r) {
  switch (r) {
    case 2:   return "auth expired";
    case 8:   return "left the AP";
    case 15:  return "4-way handshake timeout (wrong password?)";
    case 200: return "beacon timeout (signal lost)";
    case 201: return "no AP found (wrong SSID, or 5 GHz only?)";
    case 202: return "auth failed (wrong password?)";
    case 203: return "association failed";
    case 204: return "handshake timeout (wrong password?)";
    default:  return "other";
  }
}

static const char *wifiStatusText(wl_status_t s) {
  switch (s) {
    case WL_CONNECTED:      return "connected";
    case WL_NO_SSID_AVAIL:  return "ssid not found";
    case WL_CONNECT_FAILED: return "connect failed";
    case WL_IDLE_STATUS:    return "connecting";
    case WL_DISCONNECTED:   return "disconnected";
    default:                return "other";
  }
}

static const char *mqttStateText(int s) {
  switch (s) {
    case -4: return "connection timeout";
    case -3: return "connection lost";
    case -2: return "connect failed (broker unreachable?)";
    case -1: return "disconnected";
    case 0:  return "connected";
    case 1:  return "bad protocol";
    case 2:  return "bad client id";
    case 3:  return "broker unavailable";
    case 4:  return "bad credentials";
    case 5:  return "not authorized";
    default: return "unknown";
  }
}

// One summary line with everything needed to see where the connection chain stands
static void logStatus() {
  const bool wifiUp = (WiFi.status() == WL_CONNECTED);
  const char *mqttText = !wifiUp ? "waiting for WiFi"
                       : (mqtt.connected() ? "connected" : mqttStateText(mqtt.state()));

  Serial.printf("[status] time=%s wifi=%s ip=%s rssi=%d ch=%d | ap_clients=%u ap_dhcp=%s | mqtt=%s | state=%s | heap=%u\n",
                clockText(),
                wifiStatusText(WiFi.status()),
                WiFi.localIP().toString().c_str(),
                wifiUp ? WiFi.RSSI() : 0,
                WiFi.channel(),
                static_cast<unsigned>(WiFi.softAPgetStationNum()),
                !ENABLE_AP ? "-" : (wifi_softap_dhcps_status() == DHCP_STARTED ? "on" : "OFF"),
                mqttText,
                stateName(stableState),
                static_cast<unsigned>(ESP.getFreeHeap()));
}

static void startSta() {
  lastStaTryMs = millis();
  Serial.printf("WiFi: connecting to \"%s\"...\n", WIFI_SSID);
#ifdef STATIC_IP
  // Must be called before WiFi.begin(), otherwise DHCP is used
  WiFi.config(IPAddress(STATIC_IP), IPAddress(STATIC_GW),
              IPAddress(STATIC_MASK), IPAddress(STATIC_DNS));
#endif
  WiFi.begin(WIFI_SSID, WIFI_PASSW);
}

// ---------------------------------------------------------------------------
// MQTT publishing
// ---------------------------------------------------------------------------
static void publishState() {
  if (!mqtt.connected() || stableState == WaterState::Unknown) return;

  mqtt.publish(TOPIC_STATE, stateName(stableState), true);

  char attr[96];
  snprintf(attr, sizeof(attr), "{\"min\":%u,\"max\":%u,\"avg\":%.0f,\"rssi\":%d}",
           lastMin, lastMax, lastAvg, WiFi.RSSI());
  mqtt.publish(TOPIC_ATTR, attr, true);

  Serial.printf("MQTT: published state=%s (min %u, max %u, avg %.0f)\n",
                stateName(stableState), lastMin, lastMax, lastAvg);

  stateChanged  = false;
  lastPublishMs = millis();
}

// Raw A0 signal as a numeric sensor: the state is the peak of the last 10 s (a blinking
// LED shows up as its high level), min/avg/volt are attributes. Not retained.
static void publishSignal() {
  if (!mqtt.connected() || ivCnt == 0) return;

  char buf[96];
  snprintf(buf, sizeof(buf), "{\"max\":%u,\"avg\":%.0f,\"min\":%u,\"volt\":%.2f}",
           ivMax, ivSum / ivCnt, ivMin, ivMax * ADC_FULL_SCALE_V / 1023.0f);
  mqtt.publish(TOPIC_SIGNAL, buf, false);
}

static void connectMqtt() {
  char clientId[32];
  snprintf(clientId, sizeof(clientId), "julgran-vatten-%06x", (unsigned)ESP.getChipId());

  Serial.printf("MQTT: connecting to %s:%d as \"%s\"...\n", MQTT_SERVER, MQTT_PORT, MQTT_USER);

  // Last will makes the entity unavailable in HA if the device drops off
  if (!mqtt.connect(clientId, MQTT_USER, MQTT_PASSW, TOPIC_AVAIL, 0, true, "offline")) {
    Serial.printf("MQTT: connect failed, rc=%d (%s)\n", mqtt.state(), mqttStateText(mqtt.state()));
    return;
  }
  mqttWasUp = true;
  Serial.println(F("MQTT: connected"));

  const bool cfgOk = mqtt.publish(TOPIC_CONFIG, DISCOVERY_JSON, true);
  const bool sigCfgOk = mqtt.publish(TOPIC_SIGNAL_CONFIG, DISCOVERY_SIGNAL_JSON, true);
  Serial.printf("MQTT: discovery config %s, signal sensor %s\n",
                cfgOk ? "sent" : "FAILED (payload too large?)",
                sigCfgOk ? "sent" : "FAILED (payload too large?)");
  mqtt.publish(TOPIC_AVAIL, "online", true);
  publishState();

  resetSignalStats();           // the first signal report should only cover time after the connect
  lastSignalMs = millis();
}

static void serviceMqtt() {
  if (WiFi.status() != WL_CONNECTED) return;

  const uint32_t now = millis();

  if (!mqtt.connected()) {
    if (mqttWasUp) {
      mqttWasUp = false;
      Serial.printf("MQTT: connection lost (%s)\n", mqttStateText(mqtt.state()));
    }
    if (now - lastMqttTryMs >= MQTT_RETRY_MS) {
      lastMqttTryMs = now;
      connectMqtt();
    }
    return;
  }

  mqtt.loop();
  if (stateChanged || now - lastPublishMs >= MQTT_REPORT_MS) {
    publishState();
  }
  if (now - lastSignalMs >= MQTT_SIGNAL_MS) {
    lastSignalMs = now;
    publishSignal();
    resetSignalStats();
  }
}

// ---------------------------------------------------------------------------
// Web server
// ---------------------------------------------------------------------------
static void handleRoot() {
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "text/html; charset=utf-8", PAGE);
}

static void beginJson() {
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);   // chunked reply
  server.send(200, "application/json", "");
}

static long sinceArg() {
  return server.hasArg("since") ? server.arg("since").toInt() : -1;
}

// Finishes a JSON reply that was started in 'out' (pos = used length): adds "seq", "cap",
// "reset" and the points of 'r' that are newer than sequence number 'since', then ends the
// reply. since < 0 returns the whole history. If the client is ahead of the device (it
// restarted), "reset" is true and the whole history is returned. The reply is streamed, so
// even a full history (about 40 kB for the coarse buffer) needs no large RAM buffer.
static void streamRing(const Ring &r, long since, char *out, size_t size, int pos) {
  const bool all   = (since < 0) || (static_cast<uint32_t>(since) > r.seq);
  const bool reset = all && since >= 0;
  uint16_t n = r.count;
  if (!all) {
    const uint32_t fresh = r.seq - static_cast<uint32_t>(since);
    if (fresh < n) n = static_cast<uint16_t>(fresh);
  }

  pos += snprintf(out + pos, size - pos, "\"seq\":%lu,\"cap\":%u,\"reset\":%s,\"pts\":[",
                  static_cast<unsigned long>(r.seq), r.cap, reset ? "true" : "false");

  // Points are sent oldest first: [min,avg,max]
  for (uint16_t i = 0; i < n; i++) {
    const uint16_t idx = (r.head + r.cap - n + i) % r.cap;
    const uint32_t v = r.data[idx];
    pos += snprintf(out + pos, size - pos, "%s[%u,%u,%u]", i ? "," : "",
                    static_cast<unsigned>(v & 1023),
                    static_cast<unsigned>((v >> 10) & 1023),
                    static_cast<unsigned>((v >> 20) & 1023));
    if (pos > static_cast<int>(size) - 24) {          // keep room for one more point
      server.sendContent(out, pos);
      pos = 0;
    }
  }
  pos += snprintf(out + pos, size - pos, "]}");
  server.sendContent(out, pos);
  server.sendContent("");                              // ends the chunked reply
}

// /api?since=N: current values plus the fine graph points (1 s) after sequence number N
static void handleApi() {
  beginJson();
  char out[320];
  const int pos = snprintf(out, sizeof(out),
           "{\"state\":\"%s\",\"raw\":%u,\"min\":%u,\"max\":%u,\"avg\":%.0f,\"mqtt\":%s,"
           "\"up\":%lu,\"t\":%lu,\"ok\":%u,\"hi\":%u,",
           stateName(stableState), lastRaw, lastMin, lastMax, lastAvg,
           mqtt.connected() ? "true" : "false",
           static_cast<unsigned long>(millis() / 1000),
           static_cast<unsigned long>(epochNow()), OK_MAX_RAW, BLINK_HIGH_RAW);
  streamRing(fineRing, sinceArg(), out, sizeof(out), pos);
}

// /hist?since=N: the coarse graph points (1 min) after sequence number N
static void handleHist() {
  beginJson();
  char out[320];
  const int pos = snprintf(out, sizeof(out), "{\"t\":%lu,\"step\":%u,",
                           static_cast<unsigned long>(epochNow()),
                           static_cast<unsigned>(COARSE_WINDOWS * (WINDOW_MS / 1000)));
  streamRing(coarseRing, sinceArg(), out, sizeof(out), pos);
}

// Captive portal: clients on the access point get redirected to the page,
// clients on the home network get a normal 404.
static void handleNotFound() {
  if (server.client().localIP() == WiFi.softAPIP()) {
    server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "Not found");
  }
}

// ---------------------------------------------------------------------------
// Arduino entry points
// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println(F("Tree stand water meter"));

  Serial.printf("Chip ID %06x, MAC %s\n", (unsigned)ESP.getChipId(), WiFi.macAddress().c_str());
  Serial.printf("Config: WiFi \"%s\", MQTT %s:%d as \"%s\", AP %s\n",
                WIFI_SSID, MQTT_SERVER, MQTT_PORT, MQTT_USER,
                ENABLE_AP ? AP_SSID : "disabled");

  WiFi.persistent(false);
  WiFi.mode(ENABLE_AP ? WIFI_AP_STA : WIFI_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);   // modem sleep can make the access point unreliable
  WiFi.setAutoReconnect(false);         // reconnects are done by loop() with a pause in between
  WiFi.hostname(HOSTNAME);
  configTime(TIMEZONE, NTP_SERVER1, NTP_SERVER2);   // clock is set once the home WiFi is up

  // WiFi event log
  staConnectedHandler = WiFi.onStationModeConnected([](const WiFiEventStationModeConnected &e) {
    Serial.printf("WiFi: associated with \"%s\" on channel %d\n", e.ssid.c_str(), e.channel);
  });
  gotIpHandler = WiFi.onStationModeGotIP([](const WiFiEventStationModeGotIP &e) {
    Serial.printf("WiFi: got IP %s, gateway %s, mask %s\n",
                  e.ip.toString().c_str(), e.gw.toString().c_str(), e.mask.toString().c_str());
    // Same subnet on both interfaces breaks DHCP/routing for access point clients
    if (ENABLE_AP && ((uint32_t)e.ip & (uint32_t)e.mask) == ((uint32_t)AP_IP & (uint32_t)e.mask)) {
      Serial.println(F("WARNING: home network uses the same subnet as the access point, change AP_IP"));
    }
  });
  staDisconnectedHandler = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected &e) {
    Serial.printf("WiFi: disconnected from \"%s\", reason %d (%s)\n",
                  e.ssid.c_str(), static_cast<int>(e.reason),
                  disconnectReasonText(static_cast<int>(e.reason)));
  });
  apJoinHandler = WiFi.onSoftAPModeStationConnected([](const WiFiEventSoftAPModeStationConnected &e) {
    Serial.printf("AP: client joined, MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
                  e.mac[0], e.mac[1], e.mac[2], e.mac[3], e.mac[4], e.mac[5]);
  });
  apLeaveHandler = WiFi.onSoftAPModeStationDisconnected([](const WiFiEventSoftAPModeStationDisconnected &e) {
    Serial.printf("AP: client left, MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
                  e.mac[0], e.mac[1], e.mac[2], e.mac[3], e.mac[4], e.mac[5]);
  });

  // Open access point + captive portal DNS (every name resolves to the device)
  if (ENABLE_AP) {
    const bool cfgOk = WiFi.softAPConfig(AP_IP, AP_IP, IPAddress(255, 255, 255, 0));
    const bool apOk  = WiFi.softAP(AP_SSID);
    dns.start(53, "*", AP_IP);

    // Make sure the DHCP server of the access point is really running
    if (wifi_softap_dhcps_status() != DHCP_STARTED) {
      Serial.println(F("AP: DHCP server was not running, starting it"));
      wifi_softap_dhcps_start();
    }
    Serial.printf("AP: DHCP server %s\n",
                  wifi_softap_dhcps_status() == DHCP_STARTED ? "running" : "NOT running");
    Serial.printf("AP: \"%s\" %s, config %s, IP %s\n", AP_SSID,
                  apOk ? "started" : "FAILED", cfgOk ? "ok" : "FAILED",
                  WiFi.softAPIP().toString().c_str());
  }

  // Join the home network (non-blocking, sampling starts right away)
  startSta();

  server.on("/", handleRoot);
  server.on("/api", handleApi);
  server.on("/hist", handleHist);
  server.onNotFound(handleNotFound);
  server.begin();

  mqtt.setServer(MQTT_SERVER, MQTT_PORT);
  mqtt.setBufferSize(768);      // discovery payload is larger than the default 256
  mqtt.setSocketTimeout(2);     // keep a dead broker from blocking sampling for long
}

void loop() {
  if (ENABLE_AP) dns.processNextRequest();
  server.handleClient();

  // Retry the home network with a pause in between. Constant scanning would
  // disturb the access point and make clients fail to get an IP address.
  // No retries at all while a client is connected to the access point.
  if (WiFi.status() != WL_CONNECTED && millis() - lastStaTryMs >= STA_RETRY_MS &&
      !(ENABLE_AP && WiFi.softAPgetStationNum() > 0)) {
    startSta();
  }

  if (millis() - lastStatusMs >= STATUS_LOG_MS) {
    lastStatusMs = millis();
    logStatus();
  }

  if (!mdnsStarted && WiFi.status() == WL_CONNECTED) {
    mdnsStarted = MDNS.begin(HOSTNAME);
    if (mdnsStarted) MDNS.addService("http", "tcp", 80);
  }
  if (mdnsStarted) MDNS.update();

  if (!ntpLogged && epochNow() != 0) {
    ntpLogged = true;
    Serial.printf("NTP: clock set, local time %s\n", clockText());
  }

  sampleAdc();
  serviceMqtt();
}