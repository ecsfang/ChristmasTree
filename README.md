# Julgransfot – vattenmätare

Övervakar vattennivån i julgransfoten. Mätarens LED-styrsignal läses på A0 på en
Lolin D1 Mini (ESP8266), klassas som `ok` / `low` / `dry` och rapporteras till
Home Assistant via MQTT. Enheten har också en egen webbsida med en julgran som
visar nivån, plus en graf över signalen på A0 med klockslag på tidsaxeln
(10 minuter live, 2 timmar eller 48 timmar).

| Signal på A0 (0–1023)            | Mätarens LED       | Tillstånd |
|----------------------------------|--------------------|-----------|
| under 60                         | släckt             | `ok`      |
| 60 och uppåt, når aldrig 950     | lyser stadigt      | `low`     |
| når 950 eller mer                | blinkar            | `dry`     |

Tröskelvärdena (`OK_MAX_RAW`, `BLINK_HIGH_RAW`) och antal bekräftande fönster
(`CONFIRM_WINDOWS`) ändras överst i skissen.

## Hårdvara

- Lolin (Wemos) D1 Mini, ESP8266
- Vattenmätarens LED-styrsignal kopplad till **A0**
- Gemensam jord (GND) mellan mätaren och D1 Mini
- Signalen får inte överstiga **3,2 V**. D1 Mini har en inbyggd spänningsdelare
  (220 kΩ / 100 kΩ) på A0, så 3,2 V ger 1023. En högre spänning kräver extern delare.

## Programvara som krävs

### Verktyg

- **Arduino IDE** (1.8.x eller 2.x)
- **ESP8266-stöd för Arduino** ("esp8266 by ESP8266 Community")
  1. *Arkiv → Inställningar → Ytterligare Boards Manager-URL:er*, lägg till
     `http://arduino.esp8266.com/stable/package_esp8266com_index.json`
  2. *Verktyg → Kort → Boards Manager*, sök "esp8266" och installera
  3. Välj kort **LOLIN(WEMOS) D1 R2 & mini**

Skissen använder bland annat `WiFiEventHandler` och `ESP8266WebServer::sendContent(buf, len)`
(chunkad webbrespons), vilket finns i ESP8266-core 2.7 och senare. Core 3.x fungerar också.

### Bibliotek

| Bibliotek       | Källa                                                              |
|-----------------|--------------------------------------------------------------------|
| PubSubClient    | Nick O'Leary, installeras via *Verktyg → Hantera bibliotek* (2.8 eller senare) |
| ESP8266WiFi     | ingår i ESP8266-core                                               |
| ESP8266WebServer| ingår i ESP8266-core                                               |
| ESP8266mDNS     | ingår i ESP8266-core                                               |
| DNSServer       | ingår i ESP8266-core                                               |

Det är alltså bara PubSubClient som måste installeras separat.
`<user_interface.h>` kommer med ESP8266-core (SDK-huvudfil för DHCP-kontrollen på accesspunkten).

### Inställningar i Arduino IDE

| Inställning     | Värde                                         |
|-----------------|-----------------------------------------------|
| Kort            | LOLIN(WEMOS) D1 R2 & mini                     |
| Upload Speed    | 921600 (välj 115200 om uppladdningen strular) |
| Port            | oftast `/dev/ttyUSB0` (CH340) på Ubuntu       |
| Serial Monitor  | 115200 baud                                   |

På Ubuntu behöver användaren vara med i gruppen `dialout` för att få använda porten:

```bash
sudo usermod -aG dialout $USER   # logga ut och in igen efteråt
```

## Filer

```
tree_water_meter/
├── tree_water_meter.ino   # skissen
├── secrets.h              # dina inställningar (skapas av dig, checka inte in)
└── README.md
```

Mappen måste heta som huvudfilen (`tree_water_meter`) för att Arduino IDE ska öppna den.

### secrets.h

Skapa `secrets.h` bredvid `.ino`-filen:

```cpp
// WiFi on the home network (2.4 GHz only, the ESP8266 has no 5 GHz)
#define WIFI_SSID    "your-wifi-name"
#define WIFI_PASSW   "your-wifi-password"

// MQTT broker used by Home Assistant
#define MQTT_SERVER  "192.168.1.10"
#define MQTT_PORT    1883
#define MQTT_USER    "mqtt-user"
#define MQTT_PASSW   "mqtt-password"

// Name of the open access point and the network host name (http://<HOSTNAME>.local/)
#define AP_SSID      "Julgran-vatten"
#define HOSTNAME     "julgran"
```

Alla åtta värdena måste finnas. Om `secrets.h` ligger i ett git-arkiv, lägg den i `.gitignore`.

### Valfria inställningar i skissen

| Konstant / define  | Standard | Betydelse                                                          |
|--------------------|----------|--------------------------------------------------------------------|
| `ENABLE_AP`        | `1`      | `0` stänger av den öppna accesspunkten (rekommenderas om du bara använder hemnätet) |
| `OK_MAX_RAW`       | `60`     | under detta värde är LED:en släckt (`ok`)                          |
| `BLINK_HIGH_RAW`   | `950`    | når signalen detta värde blinkar LED:en (`dry`)                    |
| `CONFIRM_WINDOWS`  | `3`      | antal sekunder i rad som krävs för att byta tillstånd              |
| `FINE_LEN`         | `600`    | antal punkter (1 s) i grafens 10-minutersvy (2,4 kB RAM)           |
| `COARSE_LEN`       | `2880`   | antal punkter (1 min) i 2- och 48-timmarsvyerna (11,5 kB RAM)      |
| `TIMEZONE`         | `CET-1CEST,M3.5.0,M10.5.0/3` | tidszon för klockan i seriologgen (Europa/Stockholm) |
| `NTP_SERVER1/2`    | `pool.ntp.org`, `time.google.com` | tidsservrar                                 |
| `MQTT_REPORT_MS`   | `60000`  | hur ofta tillståndet rapporteras                                   |
| `MQTT_SIGNAL_MS`   | `10000`  | hur ofta råsignalen rapporteras                                    |

## Home Assistant

Entiteterna skapas automatiskt med MQTT-discovery. Förutsättning: MQTT-integrationen
är installerad i Home Assistant och discovery är påslaget (standard).

| Entitet                         | Innehåll                                                        |
|---------------------------------|-----------------------------------------------------------------|
| `sensor.julgransfot_vatten`     | `ok` / `low` / `dry`, attribut: min, max, avg, rssi             |
| `sensor.julgransfot_signal`     | högsta värdet på A0 senaste 10 s, attribut: min, avg, volt      |

Båda hör till enheten "Julgransfot" och blir `unavailable` om mätaren tappar anslutningen
(MQTT last will).

MQTT-ämnen:

| Ämne                         | Innehåll                          | Retained |
|------------------------------|-----------------------------------|----------|
| `julgran/vatten/state`       | `ok` / `low` / `dry`              | ja       |
| `julgran/vatten/attributes`  | JSON med min, max, avg, rssi      | ja       |
| `julgran/vatten/signal`      | JSON med max, avg, min, volt      | nej      |
| `julgran/vatten/status`      | `online` / `offline`              | ja       |
| `homeassistant/sensor/julgran_vatten/config`  | discovery för tillståndet  | ja |
| `homeassistant/sensor/julgran_signal/config`  | discovery för signalen     | ja |

## Webbsidan

- På hemnätet: `http://<enhetens IP>/` (eller `http://julgran.local/` om din enhet
  hittar mDNS-namn; Chrome på Android gör ofta inte det, använd då IP-adressen).
  IP-adressen står i serieloggen (`[status] … ip=…`) och i routerns klientlista.
  Tips: lägg en adressreservation för mätaren i routern.
- Via accesspunkten (om `ENABLE_AP 1`): anslut till nätverket `AP_SSID`, sidan visas
  automatiskt (captive portal) eller på `http://192.168.4.1/`.
- Ingen inloggning behövs. Sidan är bara tänkt för hemnätet.
- Grafen har tre vyer: **10 min** (en punkt per sekund, uppdateras live), **2 tim** och
  **48 tim** (en punkt per minut). Med adressen `http://<IP>/#2` öppnas 48-timmarsvyn direkt.
- Historiken ligger bara i RAM och börjar om när mätaren startar om. Home Assistant sparar
  långtidshistorik för `sensor.julgransfot_signal`.
- `GET /api?since=N` returnerar nuvarande värden som JSON plus de 1-sekundspunkter som tillkommit
  efter sekvensnummer `N` (`since=-1` ger hela historiken). `GET /hist?since=N` gör samma sak
  för minutpunkterna.

## Klockan (NTP)

Tidsaxeln i grafen bygger på tiden från NTP. Mätaren behöver därför nå internet (UDP port 123)
från hemnätet. Tills klockan är satt, vanligen några sekunder efter uppstart, visar grafen
"-10 min / nu" i stället för klockslag, och serieloggen visar `time=--:--:--`. När klockan är satt
skrivs `NTP: clock set, local time …` i loggen. Klockslagen i webbläsaren visas i telefonens
tidszon.

## Bygga och ladda upp

1. Installera Arduino IDE, ESP8266-core och PubSubClient enligt ovan.
2. Skapa `secrets.h`.
3. Öppna `tree_water_meter.ino`, välj kort och port.
4. *Verifiera* (bocken), sedan *Ladda upp* (pilen).
5. Öppna Serial Monitor på 115200 baud. En statusrad skrivs var 10:e sekund:
   `[status] wifi=… ip=… | ap_clients=… | mqtt=… | state=… | heap=…`

## Felsökning

- **Ingen WiFi:** kontrollera att nätverket är 2,4 GHz. Loggen säger varför anslutningen
  misslyckades (fel lösenord, SSID hittas inte, tappad signal).
- **MQTT `rc=-2`:** brokern nås inte. Kontrollera `MQTT_SERVER`, port och att brokern körs.
  `rc=4` eller `5` betyder fel användarnamn/lösenord.
- **Telefonen får "IP-konfigurationsfel" mot accesspunkten:** känt problem med AP+STA-läge.
  Sätt `ENABLE_AP 0` och använd hemnätet.
- **`low` och `dry` växlar snabbt:** signalen blinkar långsammare än mätfönstret på 1 s.
  Grafen visar det tydligt (toppar mellan ca 868 och 1023).
- **Grafen saknar klockslag:** NTP når inte fram. Kontrollera att routern släpper igenom UDP 123
  och titta efter `NTP: clock set` i loggen.
- **Mycket lite ledigt minne (`heap=` i statusraden):** minska `COARSE_LEN` i skissen.
- **Entiteterna syns inte i HA:** kontrollera att MQTT-integrationen är ansluten till samma broker
  och titta efter `MQTT: discovery config sent` i loggen.
