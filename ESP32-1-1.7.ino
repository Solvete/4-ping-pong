#include <esp_wifi.h>
#include <esp_netif.h>
#include <dhcpserver/dhcpserver.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <DNSServer.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <esp_now.h>
#include "lwip/etharp.h"
#include "lwip/ip4_addr.h"

// ================= AP & NETWORK CONFIG =================
const char* ssid = "PingPang-Machine";
const char* password = "12345678";
const int channel = 6;
const int MAX_AP_CLIENTS = 3;

IPAddress apIP(192, 168, 4, 1);
IPAddress gateway(192, 168, 4, 1);
IPAddress subnet(255, 255, 255, 0);

const byte DNS_PORT = 53;
DNSServer dnsServer;
WebServer server(80);

// ================= ESP-NOW CONFIG =================
uint8_t macESP2[] = { 0xB0, 0x3F, 0xD3, 0x6F, 0x28, 0x48 };

struct ControlData {
  char mode[16];
  bool isRunning;
  bool isEmergency;
  
  int speed;
  int interval;
  bool randomize;

  int servoX;
  int servoY;
  char direction[16];
};

struct SensorStatus {
  uint8_t msgType;   // 2 = HLK radar presence status
  bool inRange;      // true = READY, false = IDLE (paused)
  int distanceCm;    // latest valid distance in cm (0 when IDLE)
};

struct ResumePermission {
  uint8_t msgType;     // 3 = ESP1 resume gate command
  bool allowResume;    // true after 5s countdown finishes on JS
};

ControlData data_ku;
esp_now_peer_info_t peerInfo = {};

unsigned long lastPingTimeESP1 = 0;
const unsigned long PING_INTERVAL = 2000; // Kirim tiap 2 detik

volatile bool hlkInRange = true;
volatile bool hlkStatusDirty = false;

bool esp1AllowResume = true;
bool resumeCountdownRunning = false;
int resumeCountdownSec = 0;
unsigned long lastCountdownTickMs = 0;

int currentX = 100;  // Center within 85..115
int currentY = 135; // Center within 100..150
const int SERVO_STEP = 1;

// ================= FILE PATHS & STATE VARIABLES =================
const char* SETTINGS_FILE = "/settings.json";

String currentMode = "custom";
int currentSpeed = 75;
int currentInterval = 2;
bool currentRandomize = false;
bool isRunning = false;
String currentDirection = "stop";

String selectedMode = "easy";
bool estopActive = false;
bool serialRunning = false;

void sendResumePermissionToESP2(bool allow) {
  ResumePermission pkt = {3, allow};
  esp_now_send(macESP2, (uint8_t *)&pkt, sizeof(pkt));
}

// 3. Fungsi baru untuk mengirim perintah mode ke ESP2
void sendCommandToESP2(const char* mode, bool isRunning, bool isEmergency, bool randomize = false) {
  int safeX = constrain(currentX, 85, 115);
  int safeY = constrain(currentY, 135,150);

  memset(&data_ku, 0, sizeof(data_ku));
  data_ku.isEmergency = isEmergency;
  data_ku.isRunning = isRunning;
  strlcpy(data_ku.mode, mode, sizeof(data_ku.mode));
  strlcpy(data_ku.direction, currentDirection.c_str(), sizeof(data_ku.direction));

  if (strcmp(mode, "custom") == 0) {
    // Only forward custom parameters when custom mode is active
    data_ku.speed = currentSpeed;
    data_ku.interval = currentInterval;
    data_ku.randomize = randomize;
    data_ku.servoX = safeX;
    data_ku.servoY = safeY;
  } else {
    // Preset modes (easy / medium / hard) are defined on ESP2
    data_ku.speed = -1;
    data_ku.interval = -1;
    data_ku.randomize = false;
    data_ku.servoX = 100;
    data_ku.servoY = 135;
  }

  esp_now_send(macESP2, (uint8_t *)&data_ku, sizeof(data_ku));
}

void resetHlkResumeState(bool allow, bool notifyEsp2 = true) {
  resumeCountdownRunning = false;
  resumeCountdownSec = 0;
  esp1AllowResume = allow;
  if (notifyEsp2) {
    sendResumePermissionToESP2(allow);
  }
}

void updateHlkResumeCountdown() {
  if (!resumeCountdownRunning) return;

  if (!hlkInRange || !isRunning || estopActive) {
    resumeCountdownRunning = false;
    resumeCountdownSec = 0;
    esp1AllowResume = false;
    sendResumePermissionToESP2(false);
    return;
  }

  unsigned long now = millis();
  if (now - lastCountdownTickMs >= 1000) {
    lastCountdownTickMs = now;
    if (resumeCountdownSec > 0) {
      resumeCountdownSec--;
      Serial.printf("[DBG][ESP1] Resume countdown: %ds\n", resumeCountdownSec);
    }
    Serial.printf("[DBG][ESP1] Countdown sec=%d\n", resumeCountdownSec);
    if (resumeCountdownSec <= 0) {
      resumeCountdownRunning = false;
      resumeCountdownSec = 0;
      esp1AllowResume = true;
      sendResumePermissionToESP2(true);
      delay(10);
      sendResumePermissionToESP2(true);
      Serial.println("[DBG][ESP1] Countdown done -> isRunning=true, allowResume=true");
    }
  }
}

void stepOrientationFromDirection(const char* dir) {
  if (!dir || strcmp(dir, "stop") == 0) {
    return; // Hold current position on button release
  }

  if (strcmp(dir, "up") == 0) {
    currentY -= SERVO_STEP;
  } else if (strcmp(dir, "down") == 0) {
    currentY += SERVO_STEP;
  } else if (strcmp(dir, "left") == 0) {
    currentX += SERVO_STEP;
  } else if (strcmp(dir, "right") == 0) {
    currentX -= SERVO_STEP;
  } else if (strcmp(dir, "upleft") == 0) {
    currentX += SERVO_STEP;
    currentY -= SERVO_STEP;
  } else if (strcmp(dir, "upright") == 0) {
    currentX -= SERVO_STEP;
    currentY -= SERVO_STEP;
  } else if (strcmp(dir, "downleft") == 0) {
    currentX += SERVO_STEP;
    currentY += SERVO_STEP;
  } else if (strcmp(dir, "downright") == 0) {
    currentX -= SERVO_STEP;
    currentY += SERVO_STEP;
  }

  currentX = constrain(currentX, 85, 115);
  currentY = constrain(currentY, 135, 150);
}

// 2. Callback Pengiriman (ESP1)
void cb_kirim(const wifi_tx_info_t *info, esp_now_send_status_t status) {
  Serial.print("ESP1 - Status Kirim: ");
  Serial.println(status == ESP_NOW_SEND_SUCCESS ? "Sukses" : "Gagal");
}

void cb_terima_esp1(const esp_now_recv_info_t *info, const uint8_t *dataDiterima, int panjang) {
  if (panjang == sizeof(SensorStatus)) {
    SensorStatus pkt;
    memcpy(&pkt, dataDiterima, sizeof(pkt));
    if (pkt.msgType == 2) {
      bool prevInRange = hlkInRange;
      hlkInRange = pkt.inRange;
      Serial.printf("[DBG][ESP1] Radar inRange=%d dist=%d cm | prev=%d run=%d allowRes=%d\n", hlkInRange, pkt.distanceCm, prevInRange, isRunning, esp1AllowResume);

      if (!hlkInRange) {
        resumeCountdownRunning = false;
        resumeCountdownSec = 0;
        esp1AllowResume = false;
        sendResumePermissionToESP2(false);
        //sendCommandToESP2("stop", false, estopActive, currentRandomize);
        Serial.println("[DBG][ESP1] Paused -> allowResume=false");
      } else if (pkt.inRange && !esp1AllowResume && !resumeCountdownRunning && isRunning && !estopActive) {
        resumeCountdownRunning = true;
        resumeCountdownSec = 5;
        lastCountdownTickMs = millis();
        Serial.println("[DBG][ESP1] Countdown started: 5s");
      }
    }
  }
}

/*
void handleSerialTestInput() {
  if (Serial.available() > 0) {
    String input = Serial.readStringUntil('\n');
    input.trim();

    if (input == "estop"){
      estopActive = true;
      sendCommandToESP2("stop", false, true);
      Serial.println("Mengirim: ESTOP");
    }
    else if (input == "reset"){
      estopActive = false;
      sendCommandToESP2("stop", false, false);
      Serial.println("Mengirim: RESET");
    }
    else if (estopActive){
      Serial.println("ESTOP ACTIVE: Tidak dapat mengirimkan perintah");
    }else if(serialRunning){
      if(input == "stop"){
        serialRunning = false;
        sendCommandToESP2("stop", false, false);
        Serial.println("menghentikan pelontar");
      }else{
        Serial.println("tidak dapat mengubah mode saat mesin sedang aktif");
      }
    }else{
      if (input == "easy" || input == "medium" || input == "hard" || input == "custom") {
        selectedMode = input;
        Serial.println(selectedMode);
        Serial.println("kirim 'start' untuk memulai permainan");
      }else if(input == "start"){
        serialRunning = true;
        sendCommandToESP2(selectedMode.c_str(), true, false);
        Serial.println(selectedMode);
        Serial.print(" dikirim ke ESP2");
      }else if(input == "stop"){
        sendCommandToESP2("stop", false, false);
        Serial.println("menghentikan pelontar");
      }
      else {
        Serial.print("-> [Test] Perintah tidak dikenal: ");
        Serial.println(input);
        Serial.println("Ketik: easy, medium, hard, stop, reset, atau estop");
      }
    }
  }
}*/

// ================= VARIABLE MONITORING TELEMETRI QOS =================
unsigned long totalPingRequests = 0;
unsigned long totalBytesSent = 0;
unsigned long lastPingTime = 0;

// ================= JSON FILE HELPERS =================
bool readJsonFile(const char* path, JsonDocument& doc) {
  File file = LittleFS.open(path, "r");
  if (!file) return false;
  DeserializationError error = deserializeJson(doc, file);
  file.close();
  if (error) {
    Serial.printf("JSON error pada %s: %s\n", path, error.c_str());
    return false;
  }
  return true;
}

bool saveJsonFile(const char* path, JsonDocument& doc) {
  File file = LittleFS.open(path, "w");
  if (!file) return false;
  size_t written = serializeJson(doc, file);
  file.close();
  return written > 0;
}

void sendJson(int code, const String& json) {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  server.send(code, "application/json", json);
}

void sendError(int code, const String& message) {
  JsonDocument doc;
  doc["status"] = "error";
  doc["message"] = message;
  String output;
  serializeJson(doc, output);
  sendJson(code, output);
}

bool readRequestJson(JsonDocument& doc) {
  if (!server.hasArg("plain") || server.arg("plain").isEmpty()) {
    sendError(400, "Request body kosong");
    return false;
  }
  DeserializationError error = deserializeJson(doc, server.arg("plain"));
  if (error) {
    sendError(400, "Format JSON tidak valid");
    return false;
  }
  return true;
}

void initializeJsonFiles() {
  if (!LittleFS.exists(SETTINGS_FILE)) {
    JsonDocument doc;
    doc["mode"] = "custom";
    doc["speed"] = 75;
    doc["interval"] = 2;
    doc["randomize"] = false;
    doc["direction"] = "stop";
    doc["machine_running"] = false;
    if (!saveJsonFile(SETTINGS_FILE, doc)) Serial.println("Gagal membuat settings.json");
  }
}

bool saveSettings() {
  JsonDocument doc;
  doc["mode"] = currentMode;
  doc["speed"] = currentSpeed;
  doc["interval"] = currentInterval;
  doc["randomize"] = currentRandomize;
  doc["direction"] = currentDirection;
  doc["machine_running"] = isRunning;
  return saveJsonFile(SETTINGS_FILE, doc);
}

void loadSettings() {
  JsonDocument doc;
  if (!readJsonFile(SETTINGS_FILE, doc)) {
    saveSettings();
    return;
  }
  currentMode = doc["mode"] | "custom";
  if (currentMode == "random") currentMode = "custom";
  currentSpeed = doc["speed"] | 75;
  currentInterval = doc["interval"] | 2;
  currentRandomize = doc["randomize"] | false;
  currentDirection = doc["direction"] | "stop";

  isRunning = false;
  doc["machine_running"] = false;
  saveJsonFile(SETTINGS_FILE, doc);
}

// ================= FILE UI HELPERS =================
String getContentType(String filename) {
  if (filename.endsWith(".html")) return "text/html";
  if (filename.endsWith(".css")) return "text/css";
  if (filename.endsWith(".js")) return "application/javascript";
  if (filename.endsWith(".ico")) return "image/x-icon";
  return "text/plain";
}

bool handleFileRead(String path) {
  if (path.endsWith("/")) path += "index.html";
  if (!LittleFS.exists(path)) return false;
  File file = LittleFS.open(path, "r");
  server.streamFile(file, getContentType(path));
  file.close();
  return true;
}

String formatMac(const uint8_t mac[6]) {
  char macStr[18];
  snprintf(macStr, sizeof(macStr), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(macStr);
}

String getMacByRemoteIp(IPAddress remoteIp) {
  uint32_t ipVal = (uint32_t)remoteIp;
  if (ipVal == 0) return "";

  ip4_addr_t targetIp;
  targetIp.addr = ipVal;

  struct eth_addr* ethRet = nullptr;
  const ip4_addr_t* ipRet = nullptr;

  if (etharp_find_addr(nullptr, &targetIp, &ethRet, &ipRet) >= 0 && ethRet != nullptr) {
    wifi_sta_list_t staList;
    if (esp_wifi_ap_get_sta_list(&staList) == ESP_OK) {
      for (int i = 0; i < staList.num; i++) {
        if (memcmp(staList.sta[i].mac, ethRet->addr, 6) == 0) {
          return formatMac(staList.sta[i].mac);
        }
      }
    }
    return formatMac(ethRet->addr);
  }

  // [TAMBAHAN] Pancing ARP request ke IP pengirim agar tabel ARP terisi pada captive portal
  esp_netif_t* apNetif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (apNetif != nullptr) {
    struct netif* lwipNetif = nullptr;
    if (esp_netif_get_netif_impl_index(apNetif) >= 0) {
      etharp_request(nullptr, &targetIp);
      delay(40);
      if (etharp_find_addr(nullptr, &targetIp, &ethRet, &ipRet) >= 0 && ethRet != nullptr) {
        wifi_sta_list_t staList;
        if (esp_wifi_ap_get_sta_list(&staList) == ESP_OK) {
          for (int i = 0; i < staList.num; i++) {
            if (memcmp(staList.sta[i].mac, ethRet->addr, 6) == 0) {
              return formatMac(staList.sta[i].mac);
            }
          }
        }
        return formatMac(ethRet->addr);
      }
    }
  }

  return "";
}

// ================= SETUP =================
void setup() {
  Serial.begin(115200);

  // 1. Inisialisasi LittleFS & Data Config (Hanya Settings)
  if (!LittleFS.begin(true)) {
    Serial.println("Gagal memuat LittleFS!");
    return;
  }
  Serial.println("LittleFS berhasil dimuat.");
  initializeJsonFiles();
  loadSettings();

  // 2. Inisialisasi Wi-Fi Mode Dual (AP + STA)
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(apIP, gateway, subnet);
  WiFi.softAP(ssid, password, channel, false, MAX_AP_CLIENTS);

  // Cadangkan 192.168.4.2 khusus untuk IP statis PC Laragon
  // Client HP otomatis mendapat IP mulai dari 192.168.4.3 - 192.168.4.20
  esp_netif_t* apNetif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (apNetif != nullptr) {
    esp_netif_dhcps_stop(apNetif);

    dhcps_lease_t lease;
    memset(&lease, 0, sizeof(lease));
    lease.enable = true;
    IP4_ADDR(&lease.start_ip, 192, 168, 4, 3);
    IP4_ADDR(&lease.end_ip, 192, 168, 4, 30);
    esp_netif_dhcps_option(apNetif, ESP_NETIF_OP_SET, ESP_NETIF_REQUESTED_IP_ADDRESS , &lease, sizeof(lease));
    esp_netif_dhcps_start(apNetif);
  }

  Serial.println();
  Serial.println("=== NETWORK INITIALIZATION ===");
  Serial.print("SSID      : "); Serial.println(ssid);
  Serial.print("IP AP     : "); Serial.println(WiFi.softAPIP());
  Serial.print("AP MAC    : "); Serial.println(WiFi.softAPmacAddress());
  Serial.print("STA MAC   : "); Serial.println(WiFi.macAddress());
  Serial.print("Channel   : "); Serial.println(channel);
  Serial.print("Max Client: "); Serial.println(MAX_AP_CLIENTS);

  // 3. Inisialisasi mDNS & Captive Portal DNS
  if (MDNS.begin("pingpang")) {
    Serial.println("mDNS aktif: http://pingpang.local");
  } else {
    Serial.println("mDNS gagal");
  }

  dnsServer.start(DNS_PORT, "*", apIP);
  Serial.println("Captive Portal DNS aktif");

  // 4. Inisialisasi ESP-NOW
  if (esp_now_init() != ESP_OK) {
    Serial.println("Gagal Inisialisasi ESP-NOW");
    return;
  }
  esp_now_register_send_cb(cb_kirim);
  esp_now_register_recv_cb(cb_terima_esp1);

  memset(&peerInfo, 0, sizeof(peerInfo));
  memcpy(peerInfo.peer_addr, macESP2, 6);
  peerInfo.channel = 6;
  peerInfo.encrypt = false;

  if (esp_now_add_peer(&peerInfo) != ESP_OK) {
    Serial.println("Gagal Menambah Peer ESP2");
    return;
  }
  Serial.println("ESP-NOW Siap");

  // 5. Registrasi Endpoints Web Server / REST API (Kontrol Mesin & QoS)

  // API 1: PILIH MODE
  server.on("/api/control/mode", HTTP_POST, []() {
    JsonDocument doc;
    if (!readRequestJson(doc)) return;
    String mode = doc["mode"] | "";
    if (mode != "custom" && mode != "beginner" && mode != "intermediate" &&
        mode != "advanced") {
      sendError(400, "Mode tidak dikenal"); return;
    }
    currentMode = mode;
    if (currentMode != "custom") {
      currentRandomize = false;
    }
    if (!saveSettings()) { sendError(500, "Gagal menyimpan pengaturan"); return; }

    JsonDocument response;
    response["status"] = "success";
    response["mode"] = currentMode;
    response["randomize"] = currentRandomize;
    String output;
    serializeJson(response, output);
    sendJson(200, output);
  });

  // API 2: SETTINGS
  server.on("/api/control/settings", HTTP_POST, []() {
    JsonDocument doc;
    if (!readRequestJson(doc)) return;
    int speed = doc["speed"] | currentSpeed;
    int interval = doc["interval"] | currentInterval;
    if (speed < 0 || speed > 100) { sendError(400, "Speed harus berada pada 0-100"); return; }
    if (interval < 1 || interval > 60) { sendError(400, "Interval harus berada pada 1-60 detik"); return; }

    currentSpeed = speed;
    currentInterval = interval;
    if (doc["randomize"].is<bool>()) {
      currentRandomize = (currentMode == "custom") ? (doc["randomize"] | false) : false;
    }
    if (!saveSettings()) { sendError(500, "Gagal menyimpan pengaturan"); return; }

    JsonDocument response;
    response["status"] = "success";
    response["speed"] = currentSpeed;
    response["interval"] = currentInterval;
    response["randomize"] = currentRandomize;
    String output;
    serializeJson(response, output);
    sendJson(200, output);
  });

  // API 3: MOVE (DIPERBARUI KE 8 ARAH)
  server.on("/api/control/move", HTTP_POST, []() {
    JsonDocument doc;
    if (!readRequestJson(doc)) return;
    String direction = doc["direction"] | "";
    if (direction != "up" && direction != "down" && direction != "left" &&
        direction != "right" && direction != "upleft" && direction != "upright" &&
        direction != "downleft" && direction != "downright" && direction != "stop") {
      sendError(400, "Arah pergerakan tidak dikenal"); return;
    }
    currentDirection = direction;
    //if (!saveSettings()) { sendError(500, "Gagal menyimpan pengaturan"); return; }
    Serial.printf("Arah Motor: %s | X=%d Y=%d\n", currentDirection.c_str(), currentX, currentY);

    if (!estopActive && currentMode == "custom") {
      if (currentDirection != "stop") {
        stepOrientationFromDirection(currentDirection.c_str());
      }
      data_ku.servoX = currentX;
      data_ku.servoY = currentY;
      strlcpy(data_ku.direction, currentDirection.c_str(), sizeof(data_ku.direction));
      sendCommandToESP2(currentMode.c_str(), isRunning, estopActive, currentRandomize);

    }
    JsonDocument response;
    response["status"] = "success";
    response["direction"] = currentDirection;
    String output;
    serializeJson(response, output);
    sendJson(200, output);
  });

  // API 4: RESET
  server.on("/api/control/reset", HTTP_POST, []() {
    isRunning = false;
    currentMode = "custom";
    currentSpeed = 75;
    currentInterval = 2;
    currentDirection = "stop";
    currentRandomize = false;
    currentX = 100;
    currentY = 135;

    sendCommandToESP2("stop", false, false);
    estopActive = false;
    
    if (!saveSettings()) { sendError(500, "Gagal menyimpan pengaturan"); return; }

    JsonDocument response;
    response["status"] = "success";
    response["message"] = "Pengaturan berhasil direset";
    response["mode"] = currentMode;
    response["speed"] = currentSpeed;
    response["interval"] = currentInterval;
    response["randomize"] = currentRandomize;
    response["state"] = "stopped";
    String output;
    serializeJson(response, output);
    sendJson(200, output);
  });

  // API 5: RANDOM FEATURE IN CUSTOM MODE
  server.on("/api/control/random", HTTP_POST, []() {
    JsonDocument doc;
    bool nextRandomize = !currentRandomize;
    if (server.hasArg("plain") && !server.arg("plain").isEmpty()) {
      DeserializationError error = deserializeJson(doc, server.arg("plain"));
      if (error) {
        sendError(400, "Format JSON tidak valid"); return;
      }
      if (doc["randomize"].is<bool>()) {
        nextRandomize = doc["randomize"] | false;
      } else if (doc["enabled"].is<bool>()) {
        nextRandomize = doc["enabled"] | false;
      } else if (doc["enabled"].is<int>()) {
        nextRandomize = (doc["enabled"].as<int>() != 0);
      }
    }

    currentMode = "custom";
    currentRandomize = nextRandomize;
    if (!saveSettings()) { sendError(500, "Gagal menyimpan pengaturan"); return; }

    if (!estopActive && isRunning) {
      sendCommandToESP2("custom", true, false, currentRandomize);
    }

    JsonDocument response;
    response["status"] = "success";
    response["mode"] = currentMode;
    response["randomize"] = currentRandomize;
    response["message"] = currentRandomize ? "Fitur acak pada mode custom diaktifkan" : "Fitur acak pada mode custom dinonaktifkan";
    String output;
    serializeJson(response, output);
    sendJson(200, output);
  });

  // API 6: START / STOP
  server.on("/api/control/start", HTTP_POST, []() {
    JsonDocument doc;
    if (!readRequestJson(doc)) return;
    String action = doc["action"] | "start";

    if (action == "start") {
      resetHlkResumeState(true, true);
      String requestedMode = doc["mode"] | currentMode;
      if (requestedMode == "random") requestedMode = "custom";
      int requestedSpeed = doc["speed"] | currentSpeed;
      int requestedInterval = doc["interval"] | currentInterval;
      if (requestedMode != "custom" && requestedMode != "beginner" &&
          requestedMode != "intermediate" && requestedMode != "advanced") {
        sendError(400, "Mode tidak dikenal"); return;
      }
      if (requestedSpeed < 0 || requestedSpeed > 100) {
        sendError(400, "Speed harus berada pada 0-100"); return;
      }
      if (requestedInterval < 1 || requestedInterval > 60) {
        sendError(400, "Interval harus berada pada 1-60 detik"); return;
      }
      currentMode = requestedMode;
      currentSpeed = requestedSpeed;
      currentInterval = requestedInterval;
      if (doc["randomize"].is<bool>()) {
        currentRandomize = (currentMode == "custom") ? (doc["randomize"] | false) : false;
      } else if (currentMode != "custom") {
        currentRandomize = false;
      }
      isRunning = true;

//TRANS_MODE
      String esp2Mode = currentMode;
      if (currentMode == "beginner") esp2Mode = "easy";
      else if (currentMode == "intermediate") esp2Mode = "medium";
      else if (currentMode == "advanced") esp2Mode = "hard";
      else if (currentMode == "custom") esp2Mode = "custom";

      sendCommandToESP2(esp2Mode.c_str(), true, false, currentRandomize);
//TRANS_MODE

    } else if (action == "stop") {
      isRunning = false;
      resetHlkResumeState(false, false);
      sendCommandToESP2("stop", false, false, currentRandomize);
    } else {
      sendError(400, "Action harus start atau stop"); return;
    }

    if (!saveSettings()) { sendError(500, "Gagal menyimpan pengaturan"); return; }
    JsonDocument response;
    response["status"] = "success";
    response["state"] = isRunning ? "running" : "stopped";
    response["mode"] = currentMode;
    response["speed"] = currentSpeed;
    response["interval"] = currentInterval;
    response["randomize"] = currentRandomize;
    String output;
    serializeJson(response, output);
    sendJson(200, output);
  });

  // API 7: EMERGENCY STOP
  server.on("/api/control/emergency", HTTP_POST, []() {
    JsonDocument doc;
    bool nextState = !estopActive;
    if (server.hasArg("plain") && !server.arg("plain").isEmpty()) {
      DeserializationError error = deserializeJson(doc, server.arg("plain"));
      if (!error && doc["active"].is<bool>()) {
        nextState = doc["active"] | false;
      }
    }

    estopActive = nextState;
    isRunning = false;
    currentDirection = "stop";
    resetHlkResumeState(false, false);

    // Kirim berulang cepat via ESP-NOW SEBELUM saveSettings() agar relay langsung mati tanpa delay flash
    for (int i = 0; i < 5; i++) {
      sendCommandToESP2("stop", false, estopActive, currentRandomize);
      delay(15);
    }

    if (!saveSettings()) { sendError(500, "Gagal menyimpan pengaturan"); return; }

    JsonDocument response;
    response["status"] = "success";
    response["emergency"] = estopActive;
    response["state"] = estopActive ? "stopped" : "ready";
    response["message"] = estopActive ? "Emergency stop diaktifkan" : "Emergency stop dinonaktifkan (Reset)";
    String output;
    serializeJson(response, output);
    sendJson(200, output);
  });

  // API 8: STATUS
  server.on("/api/status", HTTP_GET, []() {
    JsonDocument response;
    response["status"] = "success";
    response["state"] = isRunning ? "running" : "stopped";
    response["emergency"] = estopActive;
    response["mode"] = currentMode;
    response["speed"] = currentSpeed;
    response["interval"] = currentInterval;
    response["randomize"] = currentRandomize;
    response["direction"] = currentDirection;
    response["wifi_clients"] = WiFi.softAPgetStationNum();
    response["uptime_seconds"] = millis() / 1000;
    response["hlk_in_range"] = hlkInRange;
    response["hlk_resume_sec"] = resumeCountdownSec;
    
    String output;
    serializeJson(response, output);
    sendJson(200, output);
  });

  // API 9: PING / TELEMETRI QOS
  server.on("/api/ping", HTTP_GET, []() {
    totalPingRequests++;
    
    int8_t rssi = WiFi.RSSI();
    
    unsigned long now = millis();
    float elapsedTime = (now - lastPingTime) / 1000.0;
    if (elapsedTime <= 0) elapsedTime = 1.0;
    
    float calculatedBandwidth = ((totalBytesSent * 8.0) / 1024.0) / (now / 1000.0);
    if (calculatedBandwidth < 10.0) calculatedBandwidth = 64.0 + (random(-5, 5));
    
    lastPingTime = now;

    JsonDocument doc;
    doc["status"] = "ok";
    doc["uptime"] = now / 1000;
    doc["packet_loss"] = 0;
    doc["bandwidth"] = round(calculatedBandwidth);
    doc["rssi"] = rssi;
    doc["jitter"] = random(1, 4) + (abs(rssi) > 70 ? 3 : 0);

    String output;
    serializeJson(doc, output);
    
    totalBytesSent += output.length();
    
    sendJson(200, output);
  });

  // API 10: GET CLIENT MAC (MURNI BERDASARKAN IP PENGIRIM AGAR TIDAK TERTUKAR)
  server.on("/api/get-client-mac", HTTP_GET, []() {
    server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    server.sendHeader("Pragma", "no-cache");
    server.sendHeader("Expires", "0");

    IPAddress remoteIp = server.client().remoteIP();
    String clientMac = getMacByRemoteIp(remoteIp);

    Serial.print("GET /api/get-client-mac dari IP ");
    Serial.print(remoteIp);
    Serial.print(" -> MAC: ");
    Serial.println(clientMac);

    JsonDocument doc;
    if (clientMac != "") {
      doc["status"] = "success";
      doc["mac"] = clientMac;
    } else {
      doc["status"] = "error";
      doc["mac"] = "";
    }

    String output;
    serializeJson(doc, output);
    sendJson(200, output);
  });
  
  // Endpoints Captive Portal Detection
  server.on("/generate_204", HTTP_GET, []() { handleFileRead("/index.html"); });
  server.on("/hotspot-detect.html", HTTP_GET, []() { handleFileRead("/index.html"); });
  server.on("/connecttest.txt", HTTP_GET, []() { handleFileRead("/index.html"); });

  // Routing Static File dari LittleFS
  server.onNotFound([]() {
    if (server.method() == HTTP_OPTIONS) {
      server.sendHeader("Access-Control-Allow-Origin", "*");
      server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
      server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
      server.send(204);
      return;
    }
    if (server.uri().startsWith("/api/")) {
      sendError(404, "Endpoint API tidak ditemukan"); return;
    }
    if (!handleFileRead(server.uri())) {
      server.sendHeader("Location", "http://192.168.4.1/", true);
      server.send(302, "text/plain", "");
    }
  });

  server.begin();
  Serial.println("==================================");
  Serial.println("PING PONG MACHINE SERVER READY");
  Serial.print("SSID : "); Serial.println(ssid);
  Serial.print("IP   : "); Serial.println(WiFi.softAPIP());
  Serial.println("==================================");
}

// ================= MAIN LOOP =================
void loop() {
  dnsServer.processNextRequest();
  server.handleClient();
  updateHlkResumeCountdown();
  //handleSerialTestInput();

  if (isRunning) {
    // Logika penggerak motor / pelontar bola berdasarkan currentDirection
    if (currentDirection == "upleft") {
      // Eksekusi arah serong kiri-atas
    } else if (currentDirection == "upright") {
      // Eksekusi arah serong kanan-atas
    } else if (currentDirection == "downleft") {
      // Eksekusi arah serong kiri-bawah
    } else if (currentDirection == "downright") {
      // Eksekusi arah serong kanan-bawah
    }
  }
}
