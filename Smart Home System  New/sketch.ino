#include <WiFi.h>
#include <DHT.h>
#include <ESP32Servo.h>

// ===============================
// KONFIGURASI WIFI & MQTT
// ===============================
char ssid[] = "Secret-Internet";
char pass[] = "Lihatnanti";

const char* MQTT_HOST    = "broker.emqx.io";
const int   MQTT_PORT    = 1883;
const char* TOPIC_PREFIX = "rumah-pintar/esp32-node04";

// ===============================
// KONFIGURASI PIN (TIDAK DIUBAH)
// ===============================
#define DHT_PIN       15
#define DHT_TYPE      DHT22

#define PIR_PIN       13
#define LDR_PIN       34

#define LAMP_PIN      2
#define FAN_PIN       4   // Kontrol AC / Relay
#define MOTION_LED    18

#define BUZZER_PIN    5
#define SERVO_PIN     19

// ===============================
// OBJEK SENSOR, SERVO & WIFI CLIENT
// ===============================
DHT dht(DHT_PIN, DHT_TYPE);
Servo doorServo;
WiFiClient espClient;

// ===============================
// PENGATURAN OTOMATIS & BUZZER
// ===============================
const float TEMP_LIMIT = 30.0;
const int DARK_LIMIT = 1800;
const int BUZZER_FREQUENCY = 2000;

String topicCmdLamp     = String(TOPIC_PREFIX) + "/cmd/lamp";
String topicCmdAc       = String(TOPIC_PREFIX) + "/cmd/ac";
String topicCmdSecurity = String(TOPIC_PREFIX) + "/cmd/security";
String topicTelemetry   = String(TOPIC_PREFIX) + "/telemetry";
String topicStatus      = String(TOPIC_PREFIX) + "/status";

// ===============================
// VARIABEL KONTROL & STATUS
// ===============================
bool lampManual = true;
bool lampAuto = false;

bool fanManual = false;
bool fanAuto = false;

bool securityMode = false;
bool doorOpen = false;

bool lampStatus = false;
bool fanStatus = false;
bool alarmStatus = false;
bool previousAlarmStatus = false;

int motionStatus = LOW;
int previousMotion = LOW;
int lightLevel = 0;

float temperature = 24.0;
float humidity = 40.0;

bool mqttConnected = false;
uint16_t mqttPacketId = 1;
unsigned long lastSensorMs = 0;
unsigned long lastControlMs = 0;
unsigned long lastMqttRetryMs = 0;
unsigned long lastMqttPingMs = 0;

// ===============================
// HELPER JSON RINGAN (TANPA LIBRARY)
// ===============================
int findJsonValuePos(const String& json, const String& key) {
  String pattern = "\"" + key + "\"";
  int keyIdx = json.indexOf(pattern);
  if (keyIdx < 0) return -1;
  int colonIdx = json.indexOf(':', keyIdx + pattern.length());
  if (colonIdx < 0) return -1;
  int pos = colonIdx + 1;
  while (pos < (int)json.length() && (json[pos] == ' ' || json[pos] == '\t')) {
    pos++;
  }
  return pos;
}

bool jsonHasKey(const String& json, const String& key) {
  return findJsonValuePos(json, key) >= 0;
}

bool jsonGetBool(const String& json, const String& key) {
  int pos = findJsonValuePos(json, key);
  if (pos < 0) return false;
  return json.startsWith("true", pos);
}

int jsonGetInt(const String& json, const String& key) {
  int pos = findJsonValuePos(json, key);
  if (pos < 0) return 0;
  return json.substring(pos).toInt();
}

String jsonGetString(const String& json, const String& key) {
  int pos = findJsonValuePos(json, key);
  if (pos < 0 || pos >= (int)json.length() || json[pos] != '"') return "";
  int endIdx = json.indexOf('"', pos + 1);
  if (endIdx < 0) return "";
  return json.substring(pos + 1, endIdx);
}

// ===============================
// HELPER PROTOKOL MQTT 3.1.1 BAWAAN
// ===============================
void writeVarLen(uint8_t* buf, int& idx, int len) {
  do {
    uint8_t encoded = len % 128;
    len /= 128;
    if (len > 0) encoded |= 0x80;
    buf[idx++] = encoded;
  } while (len > 0);
}

void writeMqttStr(uint8_t* buf, int& idx, const String& s) {
  uint16_t len = (uint16_t)s.length();
  buf[idx++] = (len >> 8) & 0xFF;
  buf[idx++] = len & 0xFF;
  for (uint16_t i = 0; i < len; i++) {
    buf[idx++] = (uint8_t)s[i];
  }
}

bool mqttPublish(const String& topic, const String& payload, bool retain = false) {
  if (!mqttConnected || !espClient.connected()) return false;
  int remLen = 2 + topic.length() + payload.length();
  if (remLen > 1000) return false;

  uint8_t buf[1024];
  int idx = 0;
  buf[idx++] = retain ? 0x31 : 0x30;
  writeVarLen(buf, idx, remLen);
  writeMqttStr(buf, idx, topic);
  for (int i = 0; i < (int)payload.length(); i++) {
    buf[idx++] = (uint8_t)payload[i];
  }
  espClient.write(buf, idx);
  return true;
}

bool mqttSubscribe(const String& topic) {
  if (!mqttConnected || !espClient.connected()) return false;
  uint16_t pid = mqttPacketId++;
  int remLen = 2 + 2 + topic.length() + 1;
  uint8_t buf[256];
  int idx = 0;
  buf[idx++] = 0x82;
  writeVarLen(buf, idx, remLen);
  buf[idx++] = (pid >> 8) & 0xFF;
  buf[idx++] = pid & 0xFF;
  writeMqttStr(buf, idx, topic);
  buf[idx++] = 0x00;
  espClient.write(buf, idx);
  return true;
}

void mqttSendPubAck(uint16_t pid) {
  uint8_t ack[4] = { 0x40, 0x02, (uint8_t)((pid >> 8) & 0xFF), (uint8_t)(pid & 0xFF) };
  espClient.write(ack, 4);
}

// ===============================
// MEMBACA SENSOR
// ===============================
void readSensors() {
  float newTemperature = dht.readTemperature();
  float newHumidity = dht.readHumidity();

  if (!isnan(newTemperature)) temperature = newTemperature;
  if (!isnan(newHumidity)) humidity = newHumidity;

  lightLevel = analogRead(LDR_PIN);
  motionStatus = digitalRead(PIR_PIN);

  Serial.println("========== DATA SENSOR ==========");
  Serial.print("Suhu: "); Serial.print(temperature); Serial.println(" C");
  Serial.print("Kelembapan: "); Serial.print(humidity); Serial.println(" %");
  Serial.print("Cahaya: "); Serial.println(lightLevel);
  Serial.print("Gerakan: "); Serial.println(motionStatus == HIGH ? "TERDETEKSI" : "TIDAK ADA");
  Serial.println("=================================");
}

// ===============================
// MENGONTROL PERANGKAT
// ===============================
void controlDevices() {
  motionStatus = digitalRead(PIR_PIN);

  // LAMPU OTOMATIS / MANUAL
  lampStatus = lampAuto ? (lightLevel < DARK_LIMIT) : lampManual;
  digitalWrite(LAMP_PIN, lampStatus ? HIGH : LOW);

  // AC / KIPAS OTOMATIS / MANUAL
  fanStatus = fanAuto ? (temperature >= TEMP_LIMIT) : fanManual;
  digitalWrite(FAN_PIN, fanStatus ? HIGH : LOW);

  // INDIKATOR GERAKAN
  digitalWrite(MOTION_LED, motionStatus == HIGH ? HIGH : LOW);

  // SISTEM KEAMANAN & BUZZER
  alarmStatus = securityMode && (motionStatus == HIGH);
  if (alarmStatus != previousAlarmStatus) {
    if (alarmStatus) {
      Serial.println("!!! ALARM AKTIF: GERAKAN TERDETEKSI !!!");
      tone(BUZZER_PIN, BUZZER_FREQUENCY);
    } else {
      Serial.println("Alarm dimatikan.");
      noTone(BUZZER_PIN);
      digitalWrite(BUZZER_PIN, LOW);
    }
    previousAlarmStatus = alarmStatus;
  }

  // KONTROL SERVO PINTU
  doorServo.write(doorOpen ? 90 : 0);
}

// ===============================
// KIRIM DATA KE APLIKASI WEB
// ===============================
void publishTelemetry() {
  if (!mqttConnected) return;
  String payload = "{";
  payload += "\"lux\":" + String(lightLevel) + ",";
  payload += "\"temperature\":" + String((int)round(temperature)) + ",";
  payload += "\"humidity\":" + String((int)round(humidity)) + ",";
  payload += "\"motionDetected\":" + String(motionStatus == HIGH ? "true" : "false") + ",";
  payload += "\"alarmTriggered\":" + String(alarmStatus ? "true" : "false") + ",";
  payload += "\"lampPowerOn\":" + String(lampStatus ? "true" : "false") + ",";
  payload += "\"acPowerOn\":" + String(fanStatus ? "true" : "false");
  payload += "}";
  mqttPublish(topicTelemetry, payload, false);
}

// ===============================
// TERIMA PERINTAH DARI APLIKASI WEB
// ===============================
void onMqttMessage(const String& topic, const String& payload) {
  if (topic == topicCmdLamp) {
    if (jsonHasKey(payload, "mode")) {
      lampAuto = (jsonGetString(payload, "mode") == "Auto");
    }
    if (!lampAuto && jsonHasKey(payload, "power")) {
      lampManual = jsonGetBool(payload, "power");
    } else if (!lampAuto && jsonHasKey(payload, "brightness")) {
      lampManual = jsonGetInt(payload, "brightness") > 0;
    }
  } else if (topic == topicCmdAc) {
    if (jsonHasKey(payload, "mode")) {
      fanAuto = (jsonGetString(payload, "mode") == "Auto");
    }
    if (!fanAuto && jsonHasKey(payload, "power")) {
      fanManual = jsonGetBool(payload, "power");
    } else if (!fanAuto && jsonHasKey(payload, "speed")) {
      fanManual = jsonGetInt(payload, "speed") > 0;
    }
  } else if (topic == topicCmdSecurity) {
    if (jsonHasKey(payload, "armed")) securityMode = jsonGetBool(payload, "armed");
    if (jsonHasKey(payload, "doorOpen")) doorOpen = jsonGetBool(payload, "doorOpen");
    if (jsonHasKey(payload, "chime") && jsonGetBool(payload, "chime")) {
      tone(BUZZER_PIN, BUZZER_FREQUENCY, 180);
    }
    if (jsonHasKey(payload, "alarmTriggered") && !jsonGetBool(payload, "alarmTriggered") && alarmStatus) {
      alarmStatus = false;
      previousAlarmStatus = false;
      noTone(BUZZER_PIN);
      digitalWrite(BUZZER_PIN, LOW);
    }
  }

  controlDevices();
  publishTelemetry();
}

void tryConnectMqtt() {
  if (mqttConnected && espClient.connected()) return;
  mqttConnected = false;

  unsigned long now = millis();
  if (now - lastMqttRetryMs < 3000) return;
  lastMqttRetryMs = now;

  espClient.stop();
  if (!espClient.connect(MQTT_HOST, MQTT_PORT)) return;

  String clientId = "esp32-node04-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  String willMsg = "offline";

  uint8_t flags = 0x26; // CleanSession + WillFlag + WillRetain
  int payloadLen = (2 + clientId.length()) + (2 + topicStatus.length()) + (2 + willMsg.length());
  int remLen = 10 + payloadLen;

  uint8_t pkt[256];
  int idx = 0;
  pkt[idx++] = 0x10;
  writeVarLen(pkt, idx, remLen);
  pkt[idx++] = 0x00; pkt[idx++] = 0x04;
  pkt[idx++] = 'M';  pkt[idx++] = 'Q'; pkt[idx++] = 'T'; pkt[idx++] = 'T';
  pkt[idx++] = 0x04;
  pkt[idx++] = flags;
  pkt[idx++] = 0x00; pkt[idx++] = 0x3C;

  writeMqttStr(pkt, idx, clientId);
  writeMqttStr(pkt, idx, topicStatus);
  writeMqttStr(pkt, idx, willMsg);
  espClient.write(pkt, idx);

  unsigned long waitStart = millis();
  while (espClient.available() < 4 && millis() - waitStart < 3000) {
    delay(10);
  }
  if (espClient.available() < 4) {
    espClient.stop();
    return;
  }

  uint8_t ack[4];
  espClient.read(ack, 4);
  if (ack[0] == 0x20 && ack[1] == 0x02 && ack[3] == 0x00) {
    mqttConnected = true;
    lastMqttPingMs = millis();
    Serial.println("MQTT terhubung ke broker!");
    mqttPublish(topicStatus, "online", true);
    mqttSubscribe(topicCmdLamp);
    mqttSubscribe(topicCmdAc);
    mqttSubscribe(topicCmdSecurity);
    readSensors();
    controlDevices();
    publishTelemetry();
  } else {
    espClient.stop();
  }
}

void mqttLoop() {
  if (!mqttConnected || !espClient.connected()) {
    mqttConnected = false;
    return;
  }

  unsigned long now = millis();
  if (now - lastMqttPingMs >= 25000) {
    lastMqttPingMs = now;
    uint8_t ping[2] = { 0xC0, 0x00 };
    espClient.write(ping, 2);
  }

  while (espClient.available() > 0) {
    uint8_t header = espClient.read();
    int multiplier = 1;
    int remLen = 0;
    uint8_t enc = 0;
    do {
      unsigned long w = millis();
      while (!espClient.available() && millis() - w < 500) delay(1);
      if (!espClient.available()) return;
      enc = espClient.read();
      remLen += (enc & 127) * multiplier;
      multiplier *= 128;
    } while ((enc & 128) != 0);

    if (remLen <= 0) continue;

    if (remLen > 1024) {
      for (int i = 0; i < remLen; i++) {
        unsigned long w = millis();
        while (!espClient.available() && millis() - w < 200) delay(1);
        if (espClient.available()) espClient.read();
      }
      continue;
    }

    uint8_t buf[1024];
    int got = 0;
    unsigned long w = millis();
    while (got < remLen && millis() - w < 1000) {
      if (espClient.available()) {
        buf[got++] = espClient.read();
      } else {
        delay(1);
      }
    }
    if (got < remLen) continue;

    if ((header & 0xF0) == 0x30 && remLen >= 2) {
      uint16_t topicLen = (buf[0] << 8) | buf[1];
      int pos = 2;
      if (pos + topicLen > remLen) continue;

      String topic = "";
      topic.reserve(topicLen);
      for (uint16_t i = 0; i < topicLen; i++) topic += (char)buf[pos++];

      uint8_t qos = (header >> 1) & 0x03;
      if (qos > 0) {
        if (pos + 2 > remLen) continue;
        uint16_t pid = (buf[pos] << 8) | buf[pos + 1];
        pos += 2;
        if (qos == 1) mqttSendPubAck(pid);
      }

      String payload = "";
      payload.reserve(remLen - pos);
      for (int i = pos; i < remLen; i++) payload += (char)buf[i];

      onMqttMessage(topic, payload);
    }
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(PIR_PIN, INPUT);
  pinMode(LAMP_PIN, OUTPUT);
  pinMode(FAN_PIN, OUTPUT);
  pinMode(MOTION_LED, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);

  digitalWrite(LAMP_PIN, LOW);
  digitalWrite(FAN_PIN, LOW);
  digitalWrite(MOTION_LED, LOW);
  digitalWrite(BUZZER_PIN, LOW);

  analogReadResolution(12);
  dht.begin();

  doorServo.setPeriodHertz(50);
  doorServo.attach(SERVO_PIN, 500, 2400);
  doorServo.write(0);

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, pass);
  Serial.print("Menghubungkan WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  Serial.println("WiFi terhubung!");

  tryConnectMqtt();
  Serial.println("Smart Home IoT MQTT siap!");
}

void loop() {
  if (WiFi.status() == WL_CONNECTED) {
    tryConnectMqtt();
    mqttLoop();
  }

  unsigned long now = millis();

  if (now - lastControlMs >= 300) {
    lastControlMs = now;
    controlDevices();
    if (motionStatus != previousMotion) {
      previousMotion = motionStatus;
      publishTelemetry();
    }
  }

  if (now - lastSensorMs >= 2000) {
    lastSensorMs = now;
    readSensors();
    controlDevices();
    publishTelemetry();
  }
}