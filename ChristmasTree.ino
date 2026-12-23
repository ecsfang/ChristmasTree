// Christmas tree stand water meter - step 3: WiFi, MQTT to Home Assistant, web page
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
//   - Serves a web page with a Christmas tree on port 80. The device also runs an
//     open access point with a captive portal, so joining that network opens the page.
//     The page is also reachable on the home network (http://julgran.local/ or its IP).

#include <Arduino.h>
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

#define ENABLE_AP    0                  // 1 = also run the open access point, 0 = home network only

// ---------------------------------------------------------------------------
// Signal classification (raw ADC counts, 0..1023 ~ 0..3.2 V on the A0 pin)
// ---------------------------------------------------------------------------
constexpr uint32_t SAMPLE_INTERVAL_MS = 5;
constexpr uint32_t WINDOW_MS          = 1000;
constexpr uint16_t OK_MAX_RAW         = 60;    // below this the LED is off
constexpr uint16_t BLINK_HIGH_RAW     = 950;   // reaching this level means blinking
constexpr uint8_t  CONFIRM_WINDOWS    = 3;     // identical windows needed to change state

// ---------------------------------------------------------------------------
// MQTT
// ---------------------------------------------------------------------------
constexpr uint32_t MQTT_REPORT_MS = 60000;  // periodic report interval
constexpr uint32_t MQTT_RETRY_MS  = 10000;  // reconnect interval

// Diagnostics / WiFi supervision
constexpr uint32_t STATUS_LOG_MS  = 10000;  // periodic status line on Serial
constexpr uint32_t STA_RETRY_MS   = 15000;  // pause between home WiFi connect attempts

static const char *TOPIC_STATE  = "julgran/vatten/state";
static const char *TOPIC_ATTR   = "julgran/vatten/attributes";
static const char *TOPIC_AVAIL  = "julgran/vatten/status";
static const char *TOPIC_CONFIG = "homeassistant/sensor/julgran_vatten/config";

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
svg{width:min(80vw,320px);height:auto}
#msg{font-size:1.25rem;font-weight:600;margin:.4rem 1rem;text-align:center;color:var(--c)}
#meta{font-size:.75rem;opacity:.55;margin:.2rem 1rem 1rem;text-align:center}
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
<script>
// Status texts per state
const texts={ok:"Vattnet är OK",low:"Vattnet börjar sjunka - fyll på snart",
  dry:"Torrt! Fyll på vatten nu",unknown:"Startar...",offline:"Ingen kontakt med mätaren"};
const elMsg=document.getElementById('msg');
const elMeta=document.getElementById('meta');
async function tick(){
  try{
    const r=await fetch('/api',{cache:'no-store'});
    const d=await r.json();
    document.body.className=d.state;
    elMsg.textContent=texts[d.state]||texts.unknown;
    elMeta.textContent='Signal '+d.avg+' (min '+d.min+', max '+d.max+') - MQTT '+(d.mqtt?'ansluten':'ej ansluten');
  }catch(e){
    document.body.className='offline';
    elMsg.textContent=texts.offline;
    elMeta.textContent='';
  }
}
tick();
setInterval(tick,2000);
</script></body></html>)rawliteral";

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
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

static void sampleAdc() {
  const uint32_t now = millis();

  if (now - lastSampleMs >= SAMPLE_INTERVAL_MS) {
    lastSampleMs = now;

    // analogRead can return 1024 at saturation, clamp to 10 bits
    uint16_t raw = analogRead(A0);
    if (raw > 1023) raw = 1023;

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

  Serial.printf("[status] wifi=%s ip=%s rssi=%d ch=%d | ap_clients=%u ap_dhcp=%s | mqtt=%s | state=%s | heap=%u\n",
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
  Serial.printf("MQTT: discovery config %s\n", cfgOk ? "sent" : "FAILED (payload too large?)");
  mqtt.publish(TOPIC_AVAIL, "online", true);
  publishState();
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
}

// ---------------------------------------------------------------------------
// Web server
// ---------------------------------------------------------------------------
static void handleRoot() {
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "text/html; charset=utf-8", PAGE);
}

static void handleApi() {
  char buf[128];
  snprintf(buf, sizeof(buf),
           "{\"state\":\"%s\",\"min\":%u,\"max\":%u,\"avg\":%.0f,\"mqtt\":%s,\"up\":%lu}",
           stateName(stableState), lastMin, lastMax, lastAvg,
           mqtt.connected() ? "true" : "false",
           static_cast<unsigned long>(millis() / 1000));
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", buf);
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

  sampleAdc();
  serviceMqtt();
}
