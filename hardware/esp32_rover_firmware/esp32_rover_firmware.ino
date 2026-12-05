/**
 * ============================================================================
 * AGRIROVER — ESP32 TELEOPERATION, DHT & SOIL MOISTURE FIRMWARE
 * ============================================================================
 * Target Board: ESP32 DevKit V1 (Flash Size: 4MB (32Mb))
 *
 * PHYSICAL WIRING (MATCHING YOUR ROVER HARDWARE):
 *   - DHT11 / DHT22 Data       -> GPIO 27
 *   - Soil Moisture Sensor AO  -> GPIO 32 (ADC1 Channel 4)
 *   - L298N IN1                -> GPIO 2  (Left Forward)
 *   - L298N IN2                -> GPIO 4  (Left Reverse)
 *   - L298N IN3                -> GPIO 16 (Right Forward)
 *   - L298N IN4                -> GPIO 17 (Right Reverse)
 *   - L298N ENA & ENB          -> Keep jumpers fitted on driver board
 *   - Camera Trigger (opt)     -> GPIO 13
 *
 * IMPORTANT ARDUINO IDE BOARD SETTINGS:
 *   - Board: DOIT ESP32 DEVKIT V1 (or ESP32 Dev Module)
 *   - Flash Size: 4MB (32Mb)
 *   - Partition Scheme: Huge APP (3MB No OTA/1MB SPIFFS)
 * ============================================================================
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <DHT.h>

#if __has_include("secrets.h")
  #include "secrets.h"
#endif

// ----------------------------------------------------------------------------
// 1. NETWORK & EMQX CLOUD CREDENTIALS
// ----------------------------------------------------------------------------
#ifndef SECRET_WIFI_SSID
  #define SECRET_WIFI_SSID     "YOUR_WIFI_SSID"       // Replace with your Wi-Fi Name
#endif
#ifndef SECRET_WIFI_PASSWORD
  #define SECRET_WIFI_PASSWORD "YOUR_WIFI_PASSWORD"   // Replace with your Wi-Fi Password
#endif
#ifndef SECRET_MQTT_BROKER
  #define SECRET_MQTT_BROKER   "ed61a166.ala.eu-central-1.emqxsl.com"
#endif
#ifndef SECRET_MQTT_PORT
  #define SECRET_MQTT_PORT     8883
#endif
#ifndef SECRET_MQTT_USERNAME
  #define SECRET_MQTT_USERNAME "agrirover"
#endif
#ifndef SECRET_MQTT_PASSWORD
  #define SECRET_MQTT_PASSWORD "Kavya@2030"
#endif
#ifndef SECRET_DEVICE_ID
  #define SECRET_DEVICE_ID     "agrirover-01"
#endif

const char* WIFI_SSID     = SECRET_WIFI_SSID;
const char* WIFI_PASSWORD = SECRET_WIFI_PASSWORD;
const char* MQTT_BROKER   = SECRET_MQTT_BROKER;
const uint16_t MQTT_PORT  = SECRET_MQTT_PORT;
const char* MQTT_USER     = SECRET_MQTT_USERNAME;
const char* MQTT_PASS     = SECRET_MQTT_PASSWORD;
const char* DEVICE_ID     = SECRET_DEVICE_ID;

const char* FARM_ID       = "farm-001";
const char* PLOT_ID       = "plot-001";

// ----------------------------------------------------------------------------
// 2. PIN DEFINITIONS (MATCHING YOUR PHYSICAL ROVER WIRING)
// ----------------------------------------------------------------------------
#define DHTPIN               27
// Change DHT11 to DHT22 below if you are using the white DHT22 sensor:
#define DHTTYPE              DHT11

#define SOIL_MOISTURE_PIN    32

#define MOTOR_LEFT_IN1       2
#define MOTOR_LEFT_IN2       4
#define MOTOR_RIGHT_IN3      16
#define MOTOR_RIGHT_IN4      17

#define CAMERA_TRIGGER_PIN   13

// Soil Moisture ADC calibration (Dry air ~3500, Wet water ~1200)
const int SOIL_DRY = 3500;
const int SOIL_WET = 1200;

const unsigned long TELEMETRY_INTERVAL_MS = 5000;  // Send telemetry every 5s
const unsigned long STATUS_INTERVAL_MS    = 15000; // Heartbeat every 15s
const unsigned long SAFETY_WATCHDOG_MS    = 2500;  // Auto-stop motors after 2.5s

// ----------------------------------------------------------------------------
// 3. OBJECTS, MQTT TOPICS & TIMERS
// ----------------------------------------------------------------------------
WiFiClientSecure espClient;
PubSubClient mqttClient(espClient);
DHT dht(DHTPIN, DHTTYPE);

String TOPIC_COMMAND_DEVICE;
String TOPIC_TELEMETRY_DEVICE;
String TOPIC_STATUS_DEVICE;
String TOPIC_ACK_DEVICE;

const char* TOPIC_ROVER_COMMANDS_MOTOR = "rover/commands/motor";
const char* TOPIC_ROVER_COMMANDS_ACK   = "rover/commands/ack";
const char* TOPIC_ROVER_CAMERA_CAPTURE = "rover/camera/capture";
const char* TOPIC_ROVER_STATUS_CONN    = "rover/status/connection";

unsigned long lastTelemetryTime = 0;
unsigned long lastStatusTime    = 0;
unsigned long motorCutoffTime   = 0;
unsigned long lastWifiCheckTime = 0;
unsigned long lastMqttRetryTime = 0;

bool isMotorActive       = false;
bool emergencyStopActive = false;

// ----------------------------------------------------------------------------
// 4. MOTOR CONTROL & 2.5s SAFETY WATCHDOG
// ----------------------------------------------------------------------------
void stopMotors() {
  digitalWrite(MOTOR_LEFT_IN1, LOW);
  digitalWrite(MOTOR_LEFT_IN2, LOW);
  digitalWrite(MOTOR_RIGHT_IN3, LOW);
  digitalWrite(MOTOR_RIGHT_IN4, LOW);

  isMotorActive = false;
  motorCutoffTime = 0;
  Serial.println("[MOTORS] STOPPED");
}

void startMotorMotion(bool in1, bool in2, bool in3, bool in4, int durationMs, const char* label) {
  if (emergencyStopActive) {
    Serial.println("[SAFETY] Motion blocked: Emergency stop active.");
    return;
  }

  digitalWrite(MOTOR_LEFT_IN1, in1 ? HIGH : LOW);
  digitalWrite(MOTOR_LEFT_IN2, in2 ? HIGH : LOW);
  digitalWrite(MOTOR_RIGHT_IN3, in3 ? HIGH : LOW);
  digitalWrite(MOTOR_RIGHT_IN4, in4 ? HIGH : LOW);

  durationMs = constrain(durationMs, 100, (int)SAFETY_WATCHDOG_MS);
  motorCutoffTime = millis() + (unsigned long)durationMs;
  isMotorActive = true;

  Serial.printf("[MOTORS] %s for %d ms\n", label, durationMs);
}

void moveForward(int durationMs)  { startMotorMotion(LOW, HIGH, LOW, HIGH, durationMs, "FORWARD"); }
void moveBackward(int durationMs) { startMotorMotion(HIGH, LOW, HIGH, LOW, durationMs, "BACKWARD"); }
void turnLeft(int durationMs)     { startMotorMotion(LOW, HIGH, HIGH, LOW, durationMs, "LEFT"); }
void turnRight(int durationMs)    { startMotorMotion(HIGH, LOW, LOW, HIGH, durationMs, "RIGHT"); }

void checkMotorWatchdog() {
  if (isMotorActive && (long)(millis() - motorCutoffTime) >= 0) {
    stopMotors();
    Serial.println("[WATCHDOG] Automatic motor stop triggered.");
  }
}

// ----------------------------------------------------------------------------
// 5. DHT + SOIL MOISTURE SENSOR READING & MQTT TELEMETRY
// ----------------------------------------------------------------------------
int readAveragedSoilAdc() {
  long sum = 0;
  const int samples = 8;
  for (int i = 0; i < samples; i++) {
    sum += analogRead(SOIL_MOISTURE_PIN);
    delay(5);
  }
  return (int)(sum / samples);
}

float readSoilMoisturePercent(int rawAdc) {
  float pct = ((float)(SOIL_DRY - rawAdc) / (float)(SOIL_DRY - SOIL_WET)) * 100.0f;
  pct = constrain(pct, 0.0f, 100.0f);
  return round(pct * 10.0f) / 10.0f;
}

void sendTelemetry() {
  if (!mqttClient.connected()) {
    Serial.println("[TELEMETRY] Skipped: MQTT not connected yet.");
    return;
  }

  float temperature = dht.readTemperature();
  float humidity    = dht.readHumidity();
  int soilRaw       = readAveragedSoilAdc();
  float soilPercent = readSoilMoisturePercent(soilRaw);

  StaticJsonDocument<384> doc;
  doc["device_id"]             = DEVICE_ID;
  doc["deviceId"]              = DEVICE_ID;
  doc["farm_id"]               = FARM_ID;
  doc["plot_id"]               = PLOT_ID;

  bool tempValid = !isnan(temperature);
  bool humValid  = !isnan(humidity);

  if (tempValid) {
    doc["temperature"]         = round(temperature * 10.0f) / 10.0f;
    doc["temperature_c"]       = round(temperature * 10.0f) / 10.0f;
  }
  if (humValid) {
    doc["humidity"]            = round(humidity * 10.0f) / 10.0f;
    doc["humidity_percent"]    = round(humidity * 10.0f) / 10.0f;
  }

  doc["soil_moisture"]         = soilPercent;
  doc["soil_moisture_percent"] = soilPercent;
  doc["raw_moisture_adc"]      = soilRaw;
  doc["signal_rssi"]           = WiFi.RSSI();
  doc["is_simulated"]          = false;

  String jsonString;
  serializeJson(doc, jsonString);

  bool ok = mqttClient.publish(TOPIC_TELEMETRY_DEVICE.c_str(), jsonString.c_str());

  Serial.printf("[TELEMETRY %s] Temp: %.1f C | Hum: %.1f %% | Soil: %.1f %% (ADC: %d) | RSSI: %d dBm\n",
                ok ? "SENT" : "FAIL",
                tempValid ? temperature : 0.0f,
                humValid ? humidity : 0.0f,
                soilPercent,
                soilRaw,
                WiFi.RSSI());
}

void sendRoverStatus(bool isOnline) {
  if (!mqttClient.connected()) return;

  StaticJsonDocument<256> doc;
  doc["device_id"]   = DEVICE_ID;
  doc["deviceId"]    = DEVICE_ID;
  doc["is_online"]   = isOnline;
  doc["status"]      = isOnline ? "online" : "offline";
  doc["signal_rssi"] = WiFi.RSSI();
  doc["ip_address"]  = WiFi.localIP().toString();
  doc["mode"]        = "MANUAL";

  String jsonString;
  serializeJson(doc, jsonString);

  mqttClient.publish(TOPIC_STATUS_DEVICE.c_str(), jsonString.c_str(), true);
  mqttClient.publish(TOPIC_ROVER_STATUS_CONN, jsonString.c_str(), true);
}

void sendAcknowledgement(const char* commandId, const char* statusStr, const char* messageStr) {
  if (!mqttClient.connected()) return;

  StaticJsonDocument<256> doc;
  doc["commandId"]  = commandId;
  doc["command_id"] = commandId;
  doc["deviceId"]   = DEVICE_ID;
  doc["device_id"]  = DEVICE_ID;
  doc["status"]     = statusStr;
  doc["message"]    = messageStr;

  String jsonString;
  serializeJson(doc, jsonString);

  mqttClient.publish(TOPIC_ACK_DEVICE.c_str(), jsonString.c_str());
  mqttClient.publish(TOPIC_ROVER_COMMANDS_ACK, jsonString.c_str());
}

// ----------------------------------------------------------------------------
// 6. MQTT COMMAND HANDLER
// ----------------------------------------------------------------------------
void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  StaticJsonDocument<512> doc;
  DeserializationError error = deserializeJson(doc, payload, length);
  if (error) {
    Serial.printf("[MQTT] Invalid command JSON: %s\n", error.c_str());
    return;
  }

  const char* commandId = doc["commandId"] | doc["command_id"] | "cmd-unknown";
  String action = "";

  if (doc["command"].is<const char*>()) action = doc["command"].as<String>();
  else if (doc["value"].is<const char*>()) action = doc["value"].as<String>();
  else if (doc["type"].is<const char*>()) {
    String t = doc["type"].as<String>();
    if (t != "MOTOR_CONTROL") action = t;
  }

  if (String(topic) == TOPIC_ROVER_CAMERA_CAPTURE && action.length() == 0) {
    action = "CAPTURE";
  }

  action.trim();
  action.toUpperCase();
  int durationMs = doc["durationMs"] | doc["duration_ms"] | 1000;

  Serial.printf("[MQTT RECV] Command: %s (%d ms)\n", action.c_str(), durationMs);

  if (action == "FORWARD" || action == "F" || action == "FRONT") {
    moveForward(durationMs);
    sendAcknowledgement(commandId, emergencyStopActive ? "REJECTED" : "ACKNOWLEDGED",
                        emergencyStopActive ? "Emergency stop is active" : "Motors moving FORWARD");
  } else if (action == "BACKWARD" || action == "B" || action == "BACK") {
    moveBackward(durationMs);
    sendAcknowledgement(commandId, emergencyStopActive ? "REJECTED" : "ACKNOWLEDGED",
                        emergencyStopActive ? "Emergency stop is active" : "Motors moving BACKWARD");
  } else if (action == "LEFT" || action == "L") {
    turnLeft(durationMs);
    sendAcknowledgement(commandId, emergencyStopActive ? "REJECTED" : "ACKNOWLEDGED",
                        emergencyStopActive ? "Emergency stop is active" : "Motors turning LEFT");
  } else if (action == "RIGHT" || action == "R") {
    turnRight(durationMs);
    sendAcknowledgement(commandId, emergencyStopActive ? "REJECTED" : "ACKNOWLEDGED",
                        emergencyStopActive ? "Emergency stop is active" : "Motors turning RIGHT");
  } else if (action == "STOP" || action == "S") {
    stopMotors();
    emergencyStopActive = false;
    sendAcknowledgement(commandId, "ACKNOWLEDGED", "Motors STOPPED");
  } else if (action == "EMERGENCY_STOP") {
    emergencyStopActive = true;
    stopMotors();
    sendAcknowledgement(commandId, "ACKNOWLEDGED", "EMERGENCY STOP engaged");
  } else if (action == "RESET_ESTOP") {
    emergencyStopActive = false;
    stopMotors();
    sendAcknowledgement(commandId, "ACKNOWLEDGED", "Emergency stop reset");
  } else if (action == "CAPTURE" || action == "CAMERA_CAPTURE") {
    digitalWrite(CAMERA_TRIGGER_PIN, HIGH);
    delay(150);
    digitalWrite(CAMERA_TRIGGER_PIN, LOW);
    sendAcknowledgement(commandId, "ACKNOWLEDGED", "Camera trigger pulse sent on GPIO 13");
  }
}

// ----------------------------------------------------------------------------
// 7. WI-FI AND MQTT TLS CONNECTION
// ----------------------------------------------------------------------------
void setupWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  Serial.printf("\n[WIFI] Connecting to %s", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long startTime = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startTime < 15000) {
    delay(400);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WIFI] Connected! IP: %s | RSSI: %d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
  } else {
    Serial.println("\n[WIFI] Connection timed out. Will retry.");
  }
}

void reconnectMqtt() {
  if (mqttClient.connected() || WiFi.status() != WL_CONNECTED) return;
  if (lastMqttRetryTime != 0 && millis() - lastMqttRetryTime < 5000) return;

  lastMqttRetryTime = millis();

  // TLS 1.2 encryption over port 8883 without failing on 1970 boot clock
  espClient.setInsecure();

  String clientId = "agrirover-esp32-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  String willTopic = TOPIC_STATUS_DEVICE;
  String willMessage = "{\"status\":\"offline\",\"device_id\":\"" + String(DEVICE_ID) + "\",\"is_online\":false}";

  Serial.printf("[MQTT TLS] Connecting to %s:%u as '%s'...\n", MQTT_BROKER, MQTT_PORT, MQTT_USER);

  if (mqttClient.connect(clientId.c_str(), MQTT_USER, MQTT_PASS,
                         willTopic.c_str(), 1, true, willMessage.c_str())) {
    Serial.println("[MQTT TLS] >>> CONNECTED TO EMQX CLOUD! <<<");

    mqttClient.subscribe(TOPIC_COMMAND_DEVICE.c_str(), 1);
    mqttClient.subscribe(TOPIC_ROVER_COMMANDS_MOTOR, 1);
    mqttClient.subscribe(TOPIC_ROVER_CAMERA_CAPTURE, 1);

    sendRoverStatus(true);
    sendTelemetry();
  } else {
    Serial.printf("[MQTT TLS] Connection failed, rc=%d\n", mqttClient.state());
  }
}

// ----------------------------------------------------------------------------
// 8. SETUP & MAIN LOOP
// ----------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(800);

  Serial.println("\n========================================");
  Serial.println("   AGRIROVER ESP32 FIRMWARE STARTING");
  Serial.println("========================================");

  TOPIC_COMMAND_DEVICE   = "devices/" + String(DEVICE_ID) + "/command";
  TOPIC_TELEMETRY_DEVICE = "devices/" + String(DEVICE_ID) + "/telemetry";
  TOPIC_STATUS_DEVICE    = "devices/" + String(DEVICE_ID) + "/status";
  TOPIC_ACK_DEVICE       = "devices/" + String(DEVICE_ID) + "/ack";

  pinMode(MOTOR_LEFT_IN1, OUTPUT);
  pinMode(MOTOR_LEFT_IN2, OUTPUT);
  pinMode(MOTOR_RIGHT_IN3, OUTPUT);
  pinMode(MOTOR_RIGHT_IN4, OUTPUT);
  stopMotors();

  pinMode(SOIL_MOISTURE_PIN, INPUT);
  analogReadResolution(12);
  dht.begin();

  pinMode(CAMERA_TRIGGER_PIN, OUTPUT);
  digitalWrite(CAMERA_TRIGGER_PIN, LOW);

  setupWiFi();

  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setCallback(onMqttMessage);
  mqttClient.setBufferSize(768);
  mqttClient.setKeepAlive(30);
  reconnectMqtt();
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiCheckTime >= 5000) {
      lastWifiCheckTime = millis();
      setupWiFi();
    }
  } else {
    if (!mqttClient.connected()) {
      reconnectMqtt();
    } else {
      mqttClient.loop();
    }
  }

  checkMotorWatchdog();

  if (millis() - lastTelemetryTime >= TELEMETRY_INTERVAL_MS) {
    lastTelemetryTime = millis();
    sendTelemetry();
  }

  if (millis() - lastStatusTime >= STATUS_INTERVAL_MS) {
    lastStatusTime = millis();
    sendRoverStatus(true);
  }
}
