#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <Adafruit_INA219.h>
#include <ArduinoJson.h>
#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLEServer.h>
#include <BLE2902.h>

// ===== KONFIGURASI =====
const char* ap_ssid = "ESP32-Config";
const char* ap_password = "12345678";
const char* mqtt_server = "broker.emqx.io";
const int mqtt_port = 1883;
const char* command_topic = "cooler/command";
const char* status_topic = "cooler/status";

// ===== PIN CFG DECOY =====
#define CFG1 25
#define CFG2 32
#define CFG3 27

// ===== SENSOR INA219 =====
Adafruit_INA219 ina219;
float realVoltage = 0.0;
float realCurrent = 0.0;

Preferences preferences;
WebServer server(80);
WiFiClient espClient;
PubSubClient mqttClient(espClient);

float setVoltage = 5.0;
unsigned long startMillis = 0;
unsigned long lastPublish = 0;

// ===== BLE =====
#define SERVICE_UUID "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define CHARACTERISTIC_UUID "beb5483e-36e1-4688-b7f5-ea07361b26a8"
BLEServer* pServer = NULL;
BLECharacteristic* pCharacteristic = NULL;
bool deviceConnected = false;
String bleCommand = "";

class MyServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* pServer) { deviceConnected = true; }
  void onDisconnect(BLEServer* pServer) { deviceConnected = false; }
};

class MyCharacteristicCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* pCharacteristic) {
    String value = pCharacteristic->getValue().c_str();
    if (value.length() > 0) bleCommand = value;
  }
};

// ===== FUNGSI SET VOLTASE =====
void setVoltage(float volt) {
  if (volt < 2.5) volt = 2.5;
  if (volt > 15.0) volt = 15.0;
  uint8_t cfg[3] = {0,0,0};
  if (volt >= 14.5) { cfg[0]=1; cfg[1]=1; cfg[2]=0; }
  else if (volt >= 11.5) { cfg[0]=0; cfg[1]=1; cfg[2]=0; }
  else if (volt >= 8.5) { cfg[0]=1; cfg[1]=0; cfg[2]=0; }
  else { cfg[0]=0; cfg[1]=0; cfg[2]=0; }
  digitalWrite(CFG1, cfg[0]);
  digitalWrite(CFG2, cfg[1]);
  digitalWrite(CFG3, cfg[2]);
  setVoltage = volt;
}

// ===== MQTT CALLBACK =====
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String msg;
  for (int i=0; i<length; i++) msg += (char)payload[i];
  StaticJsonDocument<128> doc;
  if (deserializeJson(doc, msg)) return;
  if (doc.containsKey("voltage")) setVoltage(doc["voltage"]);
}

// ===== REKONEKSI MQTT =====
void reconnectMQTT() {
  while (!mqttClient.connected()) {
    if (mqttClient.connect("ESP32Cooler")) {
      mqttClient.subscribe(command_topic);
    } else {
      delay(5000);
    }
  }
}

// ===== PUBLISH STATUS =====
void publishStatus() {
  realVoltage = ina219.getBusVoltage_V();
  realCurrent = ina219.getCurrent_mA() / 1000.0;
  unsigned long runtime = millis() - startMillis;
  long s = runtime/1000, m = s/60, h = m/60;
  String uptime = String(h)+":"+String(m%60)+":"+String(s%60);
  StaticJsonDocument<256> doc;
  doc["setVoltage"] = setVoltage;
  doc["realVoltage"] = realVoltage;
  doc["current"] = realCurrent;
  doc["uptime"] = uptime;
  String jsonStr;
  serializeJson(doc, jsonStr);
  
  // Kirim via MQTT
  if (mqttClient.connected()) {
    mqttClient.publish(status_topic, jsonStr.c_str());
  }
  
  // Kirim via BLE
  if (deviceConnected) {
    pCharacteristic->setValue(jsonStr.c_str());
    pCharacteristic->notify();
  }
}

// ===== API: SET WiFi =====
void handleSetWiFi() {
  if (server.hasArg("ssid") && server.hasArg("password")) {
    String ssid = server.arg("ssid");
    String pass = server.arg("password");
    preferences.begin("wifi", false);
    preferences.putString("ssid", ssid);
    preferences.putString("pass", pass);
    preferences.end();
    server.send(200, "text/plain", "OK");
    delay(1000);
    ESP.restart();
  } else {
    server.send(400, "text/plain", "Missing ssid or password");
  }
}

// ===== HALAMAN KONFIGURASI WiFi =====
void handleRootConfig() {
  String html = "<html><head><meta name='viewport' content='width=device-width'><title>WiFi Setup</title>"
                "<style>body{background:#0b0e14;color:#fff;font-family:sans-serif;text-align:center;padding:40px 20px;}"
                "input,button{padding:14px;width:80%;margin:10px;border-radius:12px;border:none;font-size:16px;}"
                "button{background:#00e5ff;color:#000;font-weight:bold;}</style></head>"
                "<body><h2>⚙️ Set WiFi</h2><form action='/setwifi' method='GET'>"
                "<input name='ssid' placeholder='Nama WiFi' required><br>"
                "<input name='password' type='password' placeholder='Password' required><br>"
                "<button type='submit'>Simpan & Restart</button></form></body></html>";
  server.send(200, "text/html", html);
}

// ===== API: Scan WiFi =====
void handleScanWiFi() {
  String json = "[";
  int n = WiFi.scanComplete();
  if (n == -2) {
    WiFi.scanNetworks(true);
    json = "{\"status\":\"scanning\"}";
  } else if (n == -1) {
    json = "{\"status\":\"error\"}";
  } else if (n > 0) {
    for (int i = 0; i < n; ++i) {
      if (i) json += ",";
      json += "{\"ssid\":\"" + WiFi.SSID(i) + "\",\"rssi\":" + String(WiFi.RSSI(i)) + "}";
    }
    WiFi.scanDelete();
  }
  json += "]";
  server.send(200, "application/json", json);
}

// ===== SETUP =====
void setup() {
  Serial.begin(115200);
  pinMode(CFG1, OUTPUT); pinMode(CFG2, OUTPUT); pinMode(CFG3, OUTPUT);
  setVoltage(5.0);
  Wire.begin(8, 9);
  ina219.begin();
  
  // ===== BACA WIFI TERSIMPAN =====
  preferences.begin("wifi", false);
  String savedSSID = preferences.getString("ssid", "");
  String savedPass = preferences.getString("pass", "");
  preferences.end();

  // ===== START BLE =====
  BLEDevice::init("ESP32-Cooler");
  pServer = BLEDevice::createServer();
  pServer->setCallbacks(new MyServerCallbacks());
  BLEService *pService = pServer->createService(SERVICE_UUID);
  pCharacteristic = pService->createCharacteristic(
    CHARACTERISTIC_UUID,
    BLECharacteristic::PROPERTY_READ |
    BLECharacteristic::PROPERTY_WRITE |
    BLECharacteristic::PROPERTY_NOTIFY
  );
  pCharacteristic->addDescriptor(new BLE2902());
  pCharacteristic->setCallbacks(new MyCharacteristicCallbacks());
  pService->start();
  BLEAdvertising *pAdvertising = pServer->getAdvertising();
  pAdvertising->start();
  Serial.println("BLE siap!");

  // ===== COBA KONEK WIFI =====
  if (savedSSID != "") {
    WiFi.begin(savedSSID.c_str(), savedPass.c_str());
    int tries = 0;
    while (WiFi.status() != WL_CONNECTED && tries < 20) {
      delay(500);
      Serial.print(".");
      tries++;
    }
    if (WiFi.status() == WL_CONNECTED) {
      Serial.println("\nWiFi terhubung! IP: " + WiFi.localIP().toString());
      mqttClient.setServer(mqtt_server, mqtt_port);
      mqttClient.setCallback(mqttCallback);
      startMillis = millis();
      return;
    }
  }

  // ===== JIKA GAGAL -> AP MODE =====
  WiFi.mode(WIFI_AP);
  WiFi.softAP(ap_ssid, ap_password);
  server.on("/", handleRootConfig);
  server.on("/setwifi", handleSetWiFi);
  server.on("/scanwifi", handleScanWiFi);
  server.begin();
  Serial.println("AP Mode aktif: " + String(ap_ssid) + " IP: 192.168.4.1");
}

void loop() {
  // ===== Proses Perintah BLE =====
  if (bleCommand.length() > 0) {
    StaticJsonDocument<128> doc;
    if (!deserializeJson(doc, bleCommand)) {
      if (doc.containsKey("voltage")) setVoltage(doc["voltage"]);
    }
    bleCommand = "";
  }

  // ===== Mode WiFi =====
  if (WiFi.status() == WL_CONNECTED) {
    if (!mqttClient.connected()) reconnectMQTT();
    mqttClient.loop();
    if (millis() - lastPublish > 3000) {
      publishStatus();
      lastPublish = millis();
    }
  } else {
    server.handleClient();
  }
  
  // ===== BLE tetap aktif =====
  if (deviceConnected && millis() - lastPublish > 3000) {
    publishStatus();
    lastPublish = millis();
  }
  
  delay(10);
}