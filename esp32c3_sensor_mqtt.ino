#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <RTClib.h>
#include <DHT.h>
#include <PubSubClient.h>
#include <HTTPClient.h>
#include <time.h>
#include <stdlib.h>
#include <math.h>

// ==========================================
// 1. PINOS E CONSTANTES PRESERVADAS
// ==========================================
#define PIN_SDA_OLED 5
#define PIN_SCL_OLED 6
#define OFFSET_X     28

#define PIN_SDA_RTC  7
#define PIN_SCL_RTC  10

#define PIN_DHT      4
#define DHTTYPE      DHT11

#define PIN_NTC      1
#define NTC_R_FIXED  10000.0f
#define NTC_R0       10000.0f
#define NTC_T0_K     298.15f
#define NTC_BETA     3950.0f

// ==========================================
// 2. REDE, HORA E BROKER MQTT PROPRIO
// ==========================================
static const char* WIFI_SSID      = "SEU_WIFI";
static const char* WIFI_PASS      = "SUA_SENHA";

static const char* MQTT_SERVER    = "10.24.4.171";
static const uint16_t MQTT_PORT   = 1883;
static const char* MQTT_CLIENT_ID = "esp32c3-automacao-dls";

static const char* TOPIC_STATUS   = "esp32c3/automacao/status";
static const char* TOPIC_JSON     = "esp32c3/automacao/telemetria";
static const char* TOPIC_TEMP     = "esp32c3/automacao/temperatura";
static const char* TOPIC_HUM      = "esp32c3/automacao/umidade";
static const char* TOPIC_DATETIME = "esp32c3/automacao/data_hora";
static const char* TOPIC_CMD      = "esp32c3/automacao/comando";

static const long GMT_OFFSET_SEC    = -3L * 3600L; // UTC-3
static const int  DAYLIGHT_SEC      = 0;

// ==========================================
// 3. OBJETOS GLOBAIS E BUFFERS FIXOS
// ==========================================
U8G2_SSD1306_128X64_NONAME_F_SW_I2C u8g2(
  U8G2_R0, PIN_SCL_OLED, PIN_SDA_OLED, U8X8_PIN_NONE
);

TwoWire WireRTC = TwoWire(0);
RTC_DS3231 rtc;
bool rtcOk = false;

DHT dht(PIN_DHT, DHTTYPE);
WebServer server(80);
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

// Estado de leitura e tempo
float gTempC = NAN;
float gHumPct = NAN;
float gNtcC = NAN;
bool gTimeSynced = false;
time_t gEpochSec = 0;

unsigned long lastSensorMs     = 0;
unsigned long lastRtcTickMs    = 0;
unsigned long lastMqttPubMs    = 0;
unsigned long lastMqttReconn   = 0;
unsigned long lastTimeRetryMs  = 0;

// Estado do display OLED
unsigned long lastOledFlipMs = 0;
unsigned long lastOledDrawMs = 0;
bool oledShowTimePage        = true;
char lastOledLine1[32]       = "";
char lastOledLine2[32]       = "";

char jsonBuf[512];

// ==========================================
// 4. AUXILIARES DE HORA (DS3231 + NTP + HTTP)
// ==========================================
time_t tmToUtcEpoch(struct tm* t) {
  char* prevTz = getenv("TZ");
  char tzBackup[64] = {0};
  bool hadTz = (prevTz != nullptr);
  if (hadTz) {
    snprintf(tzBackup, sizeof(tzBackup), "%s", prevTz);
  }

  setenv("TZ", "UTC0", 1);
  tzset();
  time_t epoch = mktime(t);

  if (hadTz) {
    setenv("TZ", tzBackup, 1);
  } else {
    unsetenv("TZ");
  }
  tzset();
  return epoch;
}

void setSystemAndRtcTime(time_t localEpochSec) {
  if (localEpochSec < 1700000000) return;
  gEpochSec = localEpochSec;
  gTimeSynced = true;

  if (rtcOk) {
    struct tm tmLocal;
    gmtime_r(&localEpochSec, &tmLocal);
    rtc.adjust(DateTime(
      tmLocal.tm_year + 1900,
      tmLocal.tm_mon + 1,
      tmLocal.tm_mday,
      tmLocal.tm_hour,
      tmLocal.tm_min,
      tmLocal.tm_sec
    ));
  }
}

bool syncTimeNTP() {
  configTime(GMT_OFFSET_SEC, DAYLIGHT_SEC, "pool.ntp.br", "a.ntp.br", "time.nist.gov");
  struct tm timeinfo;
  for (int i = 0; i < 20; i++) {
    if (getLocalTime(&timeinfo, 250)) {
      if (timeinfo.tm_year + 1900 >= 2024) {
        time_t localEpoch = tmToUtcEpoch(&timeinfo);
        setSystemAndRtcTime(localEpoch);
        return true;
      }
    }
    delay(100);
  }
  return false;
}

int monthFromStr(const char* m) {
  if (strcmp(m, "Jan") == 0) return 1;
  if (strcmp(m, "Feb") == 0) return 2;
  if (strcmp(m, "Mar") == 0) return 3;
  if (strcmp(m, "Apr") == 0) return 4;
  if (strcmp(m, "May") == 0) return 5;
  if (strcmp(m, "Jun") == 0) return 6;
  if (strcmp(m, "Jul") == 0) return 7;
  if (strcmp(m, "Aug") == 0) return 8;
  if (strcmp(m, "Sep") == 0) return 9;
  if (strcmp(m, "Oct") == 0) return 10;
  if (strcmp(m, "Nov") == 0) return 11;
  if (strcmp(m, "Dec") == 0) return 12;
  return 0;
}

bool syncTimeHttpGateway() {
  if (WiFi.status() != WL_CONNECTED) return false;
  IPAddress gw = WiFi.gatewayIP();
  char url[64];
  snprintf(url, sizeof(url), "http://%u.%u.%u.%u/", gw[0], gw[1], gw[2], gw[3]);

  HTTPClient http;
  http.setTimeout(2500);
  const char* headerKeys[] = {"Date"};
  http.collectHeaders(headerKeys, 1);

  if (!http.begin(url)) return false;
  int code = http.GET();
  String dateHdr = http.header("Date");
  http.end();

  if (code <= 0 || dateHdr.length() < 20) return false;

  char wk[8], monStr[8];
  int day, year, hh, mm, ss;
  if (sscanf(dateHdr.c_str(), "%7s %d %7s %d %d:%d:%d",
             wk, &day, monStr, &year, &hh, &mm, &ss) == 7) {
    int mon = monthFromStr(monStr);
    if (mon > 0 && year >= 2024) {
      struct tm t = {0};
      t.tm_year = year - 1900;
      t.tm_mon  = mon - 1;
      t.tm_mday = day;
      t.tm_hour = hh;
      t.tm_min  = mm;
      t.tm_sec  = ss;

      time_t utcEpoch = tmToUtcEpoch(&t);
      setSystemAndRtcTime(utcEpoch + GMT_OFFSET_SEC);
      return true;
    }
  }
  return false;
}

void syncTimeMultiSource() {
  if (syncTimeNTP()) return;
  if (syncTimeHttpGateway()) return;

  if (rtcOk) {
    DateTime nowRtc = rtc.now();
    if (nowRtc.year() >= 2024) {
      struct tm t = {0};
      t.tm_year = nowRtc.year() - 1900;
      t.tm_mon  = nowRtc.month() - 1;
      t.tm_mday = nowRtc.day();
      t.tm_hour = nowRtc.hour();
      t.tm_min  = nowRtc.minute();
      t.tm_sec  = nowRtc.second();
      gEpochSec = tmToUtcEpoch(&t);
      gTimeSynced = true;
    }
  }
}

void formatDateTime(char* dateBuf, size_t dLen, char* timeBuf, size_t tLen) {
  struct tm tmNow;
  gmtime_r(&gEpochSec, &tmNow);
  snprintf(dateBuf, dLen, "%02d/%02d/%04d",
           tmNow.tm_mday, tmNow.tm_mon + 1, tmNow.tm_year + 1900);
  snprintf(timeBuf, tLen, "%02d:%02d:%02d",
           tmNow.tm_hour, tmNow.tm_min, tmNow.tm_sec);
}

void updateClockSecondTick() {
  unsigned long nowMs = millis();
  if (nowMs - lastRtcTickMs >= 1000UL) {
    lastRtcTickMs += 1000UL;
    if (nowMs - lastRtcTickMs >= 1000UL) {
      lastRtcTickMs = nowMs;
    }
    if (gTimeSynced) {
      gEpochSec += 1;
    } else if (rtcOk) {
      DateTime n = rtc.now();
      if (n.year() >= 2024) {
        struct tm t = {0};
        t.tm_year = n.year() - 1900;
        t.tm_mon  = n.month() - 1;
        t.tm_mday = n.day();
        t.tm_hour = n.hour();
        t.tm_min  = n.minute();
        t.tm_sec  = n.second();
        gEpochSec = tmToUtcEpoch(&t);
        gTimeSynced = true;
      }
    }
  }
}

// ==========================================
// 5. SENSORES (DHT11 + NTC AUXILIAR)
// ==========================================
float readNtcCelsius() {
  int raw = analogRead(PIN_NTC);
  if (raw <= 1 || raw >= 4094) return NAN;
  float rNtc = NTC_R_FIXED * ((4095.0f / (float)raw) - 1.0f);
  float invT = (1.0f / NTC_T0_K) + (1.0f / NTC_BETA) * logf(rNtc / NTC_R0);
  return (1.0f / invT) - 273.15f;
}

void readSensors() {
  gNtcC = readNtcCelsius();
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (!isnan(t)) gTempC = t;
  if (!isnan(h)) gHumPct = h;
}

// ==========================================
// 6. PAYLOAD JSON E SERVIDOR WEB
// ==========================================
void buildTelemetryJson() {
  char dStr[16], tStr[16];
  formatDateTime(dStr, sizeof(dStr), tStr, sizeof(tStr));

  char tempPart[24], humPart[24];
  if (isnan(gTempC)) snprintf(tempPart, sizeof(tempPart), "null");
  else snprintf(tempPart, sizeof(tempPart), "%.1f", gTempC);

  if (isnan(gHumPct)) snprintf(humPart, sizeof(humPart), "null");
  else snprintf(humPart, sizeof(humPart), "%.1f", gHumPct);

  snprintf(
    jsonBuf, sizeof(jsonBuf),
    "{\"temperatura_c\":%s,\"umidade_pct\":%s,"
    "\"data\":\"%s\",\"hora\":\"%s\",\"mqtt_conectado\":%s,"
    "\"ip\":\"%s\",\"uptime_s\":%lu}",
    tempPart,
    humPart,
    dStr,
    tStr,
    mqtt.connected() ? "true" : "false",
    WiFi.localIP().toString().c_str(),
    millis() / 1000UL
  );
}

void handleRoot() {
  static const char HTML_PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="pt-BR">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32-C3 Telemetria & MQTT</title>
<style>
  body{font-family:Arial,sans-serif;background:#111827;color:#f9fafb;margin:0;padding:24px}
  .card{max-width:520px;margin:auto;background:#1f2937;border-radius:12px;padding:20px;box-shadow:0 8px 24px rgba(0,0,0,.35)}
  h1{margin:0 0 16px;font-size:1.3rem;color:#38bdf8}
  .row{display:flex;justify-content:space-between;padding:10px 0;border-bottom:1px solid #374151}
  .row:last-child{border-bottom:none}
  .k{color:#9ca3af}.v{font-weight:bold}
</style>
</head>
<body>
<div class="card">
  <h1>ESP32-C3 Automacao & MQTT</h1>
  <div class="row"><span class="k">Temperatura</span><span class="v" id="temp">--</span></div>
  <div class="row"><span class="k">Umidade</span><span class="v" id="hum">--</span></div>
  <div class="row"><span class="k">Data / Hora</span><span class="v" id="dt">--</span></div>
  <div class="row"><span class="k">MQTT</span><span class="v" id="mqtt">--</span></div>
  <div class="row"><span class="k">IP / Uptime</span><span class="v" id="net">--</span></div>
</div>
<script>
async function refresh(){
  try{
    const r = await fetch('/api/status',{cache:'no-store'});
    const d = await r.json();
    document.getElementById('temp').textContent = (d.temperatura_c!==null)? d.temperatura_c.toFixed(1)+' C' : 'N/A';
    document.getElementById('hum').textContent  = (d.umidade_pct!==null)? d.umidade_pct.toFixed(1)+' %' : 'N/A';
    document.getElementById('dt').textContent   = (d.data||'')+' '+(d.hora||'');
    document.getElementById('mqtt').textContent = d.mqtt_conectado ? 'Conectado' : 'Desconectado';
    document.getElementById('net').textContent  = (d.ip||'')+' / '+(d.uptime_s||0)+'s';
  }catch(e){}
}
refresh();
setInterval(refresh, 2000);
</script>
</body>
</html>
)rawliteral";
  server.send_P(200, "text/html; charset=utf-8", HTML_PAGE);
}

void handleApiStatus() {
  buildTelemetryJson();
  server.send(200, "application/json; charset=utf-8", jsonBuf);
}

// ==========================================
// 7. MQTT (CONEXAO NAO BLOQUEANTE + PUBLISH)
// ==========================================
void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  char msg[64];
  size_t n = (length < sizeof(msg) - 1) ? length : sizeof(msg) - 1;
  memcpy(msg, payload, n);
  msg[n] = '\0';

  if (strcmp(msg, "sync_ntp") == 0) {
    syncTimeMultiSource();
  } else if (strcmp(msg, "pub_now") == 0) {
    lastMqttPubMs = 0;
  }
}

void handleMqttNonBlocking() {
  if (WiFi.status() != WL_CONNECTED) return;

  if (!mqtt.connected()) {
    unsigned long nowMs = millis();
    if (nowMs - lastMqttReconn >= 5000UL) {
      lastMqttReconn = nowMs;
      if (mqtt.connect(MQTT_CLIENT_ID, nullptr, nullptr, TOPIC_STATUS, 1, true, "offline")) {
        mqtt.publish(TOPIC_STATUS, "online", true);
        mqtt.subscribe(TOPIC_CMD, 1);
      }
    }
  }

  if (mqtt.connected()) {
    mqtt.loop();
    unsigned long nowMs = millis();
    if (lastMqttPubMs == 0 || (nowMs - lastMqttPubMs >= 5000UL)) {
      lastMqttPubMs = nowMs;

      buildTelemetryJson();
      mqtt.publish(TOPIC_JSON, jsonBuf, false);

      char dStr[16], tStr[16], dtFull[36];
      formatDateTime(dStr, sizeof(dStr), tStr, sizeof(tStr));
      snprintf(dtFull, sizeof(dtFull), "%s %s", dStr, tStr);
      mqtt.publish(TOPIC_DATETIME, dtFull, true);

      if (!isnan(gTempC)) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%.1f", gTempC);
        mqtt.publish(TOPIC_TEMP, buf, true);
      }
      if (!isnan(gHumPct)) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%.1f", gHumPct);
        mqtt.publish(TOPIC_HUM, buf, true);
      }
    }
  }
}

// ==========================================
// 8. DISPLAY OLED SSD1306 (OFFSET_X = 28)
// ==========================================
void drawCenteredOled(const char* l1, const char* l2) {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x10_tf);
  if (l1 && l1[0]) {
    u8g2.drawStr(OFFSET_X + 2, 36, l1);
  }
  if (l2 && l2[0]) {
    u8g2.drawStr(OFFSET_X + 2, 54, l2);
  }
  u8g2.sendBuffer();
}

void updateOledDisplay() {
  unsigned long nowMs = millis();

  if (nowMs - lastOledFlipMs >= 3000UL) {
    lastOledFlipMs = nowMs;
    oledShowTimePage = !oledShowTimePage;
  }

  if (nowMs - lastOledDrawMs < 250UL) {
    return;
  }

  char l1[32] = "";
  char l2[32] = "";

  if (oledShowTimePage) {
    char dStr[16], tStr[16];
    formatDateTime(dStr, sizeof(dStr), tStr, sizeof(tStr));
    snprintf(l1, sizeof(l1), "%s", dStr);
    snprintf(l2, sizeof(l2), "%s", tStr);
  } else {
    char tBuf[12], hBuf[12];
    if (isnan(gTempC)) snprintf(tBuf, sizeof(tBuf), "--.-");
    else snprintf(tBuf, sizeof(tBuf), "%.1f", gTempC);

    if (isnan(gHumPct)) snprintf(hBuf, sizeof(hBuf), "--.-");
    else snprintf(hBuf, sizeof(hBuf), "%.1f", gHumPct);

    snprintf(l1, sizeof(l1), "T:%s C", tBuf);
    snprintf(l2, sizeof(l2), "U:%s %%", hBuf);
  }

  if (strcmp(l1, lastOledLine1) != 0 || strcmp(l2, lastOledLine2) != 0) {
    snprintf(lastOledLine1, sizeof(lastOledLine1), "%s", l1);
    snprintf(lastOledLine2, sizeof(lastOledLine2), "%s", l2);
    lastOledDrawMs = nowMs;
    drawCenteredOled(l1, l2);
  }
}

// ==========================================
// 9. SETUP E LOOP
// ==========================================
void setup() {
  Serial.begin(115200);
  analogReadResolution(12);

  u8g2.begin();
  drawCenteredOled("CONECTANDO", WIFI_SSID);

  WireRTC.begin(PIN_SDA_RTC, PIN_SCL_RTC);
  rtcOk = rtc.begin(&WireRTC);

  dht.begin();
  readSensors();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  unsigned long startWiFi = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startWiFi < 20000UL) {
    delay(250);
  }

  if (WiFi.status() == WL_CONNECTED) {
    char ipBuf[24];
    snprintf(ipBuf, sizeof(ipBuf), "%s", WiFi.localIP().toString().c_str());
    drawCenteredOled("CONECTADO", ipBuf);
    delay(1200);
    syncTimeMultiSource();
  } else {
    drawCenteredOled("SEM WIFI", "MODO LOCAL");
    delay(1200);
    if (rtcOk) {
      DateTime n = rtc.now();
      struct tm t = {0};
      t.tm_year = n.year() - 1900;
      t.tm_mon  = n.month() - 1;
      t.tm_mday = n.day();
      t.tm_hour = n.hour();
      t.tm_min  = n.minute();
      t.tm_sec  = n.second();
      gEpochSec = tmToUtcEpoch(&t);
      gTimeSynced = true;
    }
  }

  mqtt.setServer(MQTT_SERVER, MQTT_PORT);
  mqtt.setBufferSize(640);
  mqtt.setCallback(onMqttMessage);

  server.on("/", handleRoot);
  server.on("/api/status", handleApiStatus);
  server.begin();

  lastSensorMs = millis();
  lastRtcTickMs = millis();
  lastOledFlipMs = millis();
  lastOledDrawMs = 0;
}

void loop() {
  server.handleClient();
  updateClockSecondTick();

  unsigned long nowMs = millis();
  if (nowMs - lastSensorMs >= 2500UL) {
    lastSensorMs = nowMs;
    readSensors();
  }

  // Se ainda nao sincronizou a hora, tenta novamente a cada 15s
  if (!gTimeSynced && WiFi.status() == WL_CONNECTED && (nowMs - lastTimeRetryMs >= 15000UL)) {
    lastTimeRetryMs = nowMs;
    syncTimeMultiSource();
  }

  handleMqttNonBlocking();
  updateOledDisplay();
}