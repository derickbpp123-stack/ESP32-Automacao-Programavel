#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <TFT_eSPI.h>

static const char* WIFI_SSID      = "SEU_WIFI";
static const char* WIFI_PASS      = "SUA_SENHA";

static const char* MQTT_SERVER    = "10.24.4.171";
static const uint16_t MQTT_PORT   = 1883;
static const char* MQTT_CLIENT_ID = "esp32-wroom-tft-01";

static const char* TOPIC_STATUS   = "esp32c3/automacao/status";
static const char* TOPIC_TEMP     = "esp32c3/automacao/temperatura";
static const char* TOPIC_HUM      = "esp32c3/automacao/umidade";
static const char* TOPIC_DATETIME = "esp32c3/automacao/data_hora";
static const char* TOPIC_CMD      = "esp32c3/automacao/comando";

#define PIN_TFT_BLK   32
#define BLK_PWM_FREQ  5000
#define BLK_PWM_RES   8
#define BLK_DUTY_OFF  0
#define BLK_DUTY_ECO  55

TFT_eSPI tft = TFT_eSPI();
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

char tempStr[16]   = "";
char humStr[16]    = "";
char dtStr[28]     = "";
char statusStr[16] = "offline";

bool temTemp         = false;
bool temHum          = false;
bool temDt           = false;
bool ipImpresso      = false;
bool pwmAnexado      = false;
bool tftInicializado = false;
bool telaPendente    = false;

unsigned long lastMqttRetryMs = 0;

void ajustarBacklight(uint8_t duty) {
  if (!pwmAnexado) {
    ledcAttach(PIN_TFT_BLK, BLK_PWM_FREQ, BLK_PWM_RES);
    pwmAnexado = true;
  }
  ledcWrite(PIN_TFT_BLK, duty);
}

// 1. CONEXAO COM WI-FI
void conectarWifi() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  WiFi.setTxPower(WIFI_POWER_11dBm);

  Serial.print("1. Conectando Wi-Fi: ");
  Serial.println(WIFI_SSID);
}

// 2. SERVIDOR MQTT
void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  char msg[48];
  size_t len = (length < sizeof(msg) - 1) ? length : (sizeof(msg) - 1);
  memcpy(msg, payload, len);
  msg[len] = '\0';

  Serial.print("[RX] ");
  Serial.print(topic);
  Serial.print(" -> ");
  Serial.println(msg);

  if (strcmp(topic, TOPIC_TEMP) == 0) {
    if (strcmp(tempStr, msg) != 0) {
      snprintf(tempStr, sizeof(tempStr), "%s", msg);
      telaPendente = true;
    }
    temTemp = true;
  } else if (strcmp(topic, TOPIC_HUM) == 0) {
    if (strcmp(humStr, msg) != 0) {
      snprintf(humStr, sizeof(humStr), "%s", msg);
      telaPendente = true;
    }
    temHum = true;
  } else if (strcmp(topic, TOPIC_DATETIME) == 0) {
    if (strcmp(dtStr, msg) != 0) {
      snprintf(dtStr, sizeof(dtStr), "%s", msg);
      telaPendente = true;
    }
    temDt = true;
  } else if (strcmp(topic, TOPIC_STATUS) == 0) {
    if (strcmp(statusStr, msg) != 0) {
      snprintf(statusStr, sizeof(statusStr), "%s", msg);
      telaPendente = true;
    }
  }
}

void conectarMqtt() {
  if (WiFi.status() != WL_CONNECTED) return;

  if (mqtt.connected()) {
    mqtt.loop();
    return;
  }

  unsigned long agora = millis();
  if (lastMqttRetryMs == 0 || (agora - lastMqttRetryMs >= 4000UL)) {
    lastMqttRetryMs = agora;
    Serial.print("2. Conectando MQTT ");
    Serial.print(MQTT_SERVER);
    Serial.print(":");
    Serial.println(MQTT_PORT);

    if (mqtt.connect(MQTT_CLIENT_ID)) {
      Serial.println("MQTT conectado!");
      mqtt.subscribe(TOPIC_TEMP, 1);
      mqtt.subscribe(TOPIC_HUM, 1);
      mqtt.subscribe(TOPIC_DATETIME, 1);
      mqtt.subscribe(TOPIC_STATUS, 1);
      mqtt.publish(TOPIC_CMD, "pub_now", false);
    } else {
      Serial.print("Falha MQTT, rc=");
      Serial.println(mqtt.state());
    }
  }
}

// 3. EXIBIR INFORMACOES NA TELA
bool dadosProntos() {
  return (WiFi.status() == WL_CONNECTED) &&
         mqtt.connected() &&
         temTemp &&
         temHum &&
         temDt;
}

void desenharLinha(int y, const char* rotulo, const char* valor, const char* unidade, uint16_t cor) {
  tft.fillRect(10, y - 2, tft.width() - 20, 24, TFT_BLACK);
  tft.setTextSize(2);
  tft.setCursor(12, y);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.print(rotulo);
  tft.setTextColor(cor, TFT_BLACK);
  tft.print(valor);
  if (unidade && unidade[0] != '\0') {
    tft.print(" ");
    tft.print(unidade);
  }
}

void exibirInformacoes() {
  if (!dadosProntos()) return;

  if (!tftInicializado) {
    Serial.println("3. Inicializando TFT...");
    tft.init();
    delay(20);
    tft.setRotation(1);
    tft.fillScreen(TFT_BLACK);

    tft.setTextSize(2);
    tft.setCursor(12, 14);
    tft.setTextColor(TFT_CYAN, TFT_BLACK);
    tft.print("MONITOR MQTT");
    tft.drawFastHLine(10, 40, tft.width() - 20, TFT_DARKGREY);

    tft.drawFastHLine(10, 154, tft.width() - 20, TFT_DARKGREY);
    tft.setTextSize(1);
    tft.setCursor(12, 168);
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.print("Data / Hora:");

    ajustarBacklight(BLK_DUTY_ECO);
    tftInicializado = true;
    Serial.println("TFT pronto!");
  }

  desenharLinha(56,  "Temp: ", tempStr, "C", TFT_YELLOW);
  desenharLinha(88,  "Umid: ", humStr,  "%", TFT_GREEN);
  desenharLinha(120, "MQTT: ", statusStr, "",
                (strcmp(statusStr, "online") == 0) ? TFT_GREEN : TFT_RED);

  tft.fillRect(10, 184, tft.width() - 20, 28, TFT_BLACK);
  tft.setTextSize(2);
  tft.setCursor(12, 186);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.print(dtStr);
}

void setup() {
  Serial.begin(115200);
  delay(250);

  ajustarBacklight(BLK_DUTY_OFF);

  mqtt.setServer(MQTT_SERVER, MQTT_PORT);
  mqtt.setBufferSize(640);
  mqtt.setCallback(onMqttMessage);

  conectarWifi();
}

void loop() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!ipImpresso) {
      ipImpresso = true;
      Serial.print("Wi-Fi conectado! IP: ");
      Serial.println(WiFi.localIP());
    }

    conectarMqtt();

    if (dadosProntos() && (!tftInicializado || telaPendente)) {
      telaPendente = false;
      exibirInformacoes();
    }
  } else {
    ipImpresso = false;
    if (tftInicializado) {
      ajustarBacklight(BLK_DUTY_OFF);
      tftInicializado = false;
    }
  }
}