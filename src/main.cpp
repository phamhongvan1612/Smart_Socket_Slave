#include <Arduino.h>
#include <SoftwareSerial.h>
#include <MD5Builder.h>
#include <Wire.h>
#include <ESP8266WiFi.h> 
#include <ArduinoJson.h> 

// --- THƯ VIỆN ĐỂ GHI FIRMWARE VÀO FLASH (OTA) ---
#include <Updater.h> 

// --- THƯ VIỆN ÂM THANH CHO SLAVE ---
#include <LittleFS.h>
#include "AudioGeneratorWAV.h"      
#include "AudioOutputI2SNoDAC.h"
#include "AudioFileSourceLittleFS.h"

#define RX_PIN D7
#define TX_PIN D6
#define DE_RE_PIN D3

// --- CHÂN PHẦN CỨNG CHO ỦY QUYỀN ---
#define BUTTON_PIN D5     // Nút nhấn ủy quyền trên ổ cắm
#define RELAY_NEXT_PIN D0 // Chân điều khiển rơ-le cấp nguồn cho thằng cắm đằng sau

#define I2C_ADDR_1 0x50 
#define I2C_ADDR_2 0x51 

const String SECRET_KEY = "MY_SMART_SOCKET_KEY_2026"; 
SoftwareSerial rs485(RX_PIN, TX_PIN);
String myMAC = "";

bool isAuthenticated = false;
bool isChargingID1 = false, isChargingID2 = false;

// --- BIẾN QUẢN LÝ VIỆC CẤP QUYỀN CHO Ổ PHÍA SAU ---
bool isPairingNext = false;
unsigned long pairingTimerStart = 0;
bool lastBtnState = HIGH;

// --- CẤU TRÚC DỮ LIỆU ĐỒNG BỘ VỚI MASTER ---
struct SessionData {
  String sessionId = "";
  float limitKwh = 0.0;
  uint32_t limitSecs = 0;
  
  unsigned long lastTelemetryTime = 0; // Thêm để gửi Telemetry 5s/lần
  unsigned long noLoadStartTime = 0; 
  bool isWarningPhase = false;       
  uint8_t warningCount = 0;          // Thêm để đếm số lần phát cảnh báo
};
SessionData session1, session2;

// --- CÁC HÀNG ĐỢI GỬI DỮ LIỆU VỀ MASTER ---
String pendingEvent1 = "";
String pendingEvent2 = "";
String pendingTelemetry1 = "";
String pendingTelemetry2 = "";

// --- CÁC BIẾN QUẢN LÝ TIẾN TRÌNH OTA ---
bool isOtaMode = false;
int expectedOtaSeq = 0;

// --- QUẢN LÝ ÂM THANH ---
AudioGeneratorWAV *wav = NULL;             
AudioFileSourceLittleFS *file = NULL; 
AudioOutputI2SNoDAC *out = NULL;

void playAudio(String filename) {
  if (wav == NULL || out == NULL) return; 
  
  if (wav->isRunning()) {
    wav->stop();
  }
  if (file != NULL) {
    delete file;
    file = NULL;
  }
  
  file = new AudioFileSourceLittleFS(filename.c_str());
  if (file->isOpen()) {
    Serial.println("[AUDIO SLAVE] Đang phát: " + filename);
    wav->begin(file, out);
  } else {
    Serial.println("[AUDIO SLAVE] LỖI: Không tìm thấy " + filename);
    delete file;
    file = NULL;
  }
}

// ==========================================
// HÀM GIAO TIẾP RS485 CHUẨN CHỈ
// ==========================================
String generateMD5(String payload) {
  MD5Builder md5; 
  md5.begin(); 
  md5.add(payload); 
  md5.calculate(); 
  return md5.toString();
}

void sendRS485(String payload) {
  while(rs485.available()) {
    rs485.read(); 
  }
  digitalWrite(DE_RE_PIN, HIGH); 
  delay(5); 
  rs485.println(payload); 
  rs485.flush(); 
  delay(5); 
  digitalWrite(DE_RE_PIN, LOW);  
}

// ==========================================
// GIAO TIẾP I2C XUỐNG CH32V003
// ==========================================
bool readI2CSafe(uint8_t addr, float &v, float &a, float &p, float &remWh, uint32_t &remS) {
  if (Wire.requestFrom((uint8_t)addr, (uint8_t)20) != 20) return false;
  
  uint8_t rx[20]; 
  bool allFF = true;
  
  for(int i = 0; i < 20; i++) {
    rx[i] = Wire.read(); 
    if(rx[i] != 0xFF) allFF = false;
  }
  if(allFF) return false; 
  
  memcpy(&v, &rx[0], 4); 
  memcpy(&a, &rx[4], 4); 
  memcpy(&p, &rx[8], 4);
  memcpy(&remWh, &rx[12], 4); 
  memcpy(&remS, &rx[16], 4);
  
  if(isnan(remWh) || remS > 100000000) return false; 
  return true;
}

bool sendChargeToI2C(uint8_t address, float kwh, uint32_t secs) {
  float wh_to_send = (kwh > 0.001f) ? (kwh * 1000.0f) : 9999999.0f; 
  uint32_t secs_to_send = (secs > 0) ? secs : 99999999;            
  
  if (kwh <= 0.001f && secs == 0) { 
    wh_to_send = 0.0f; 
    secs_to_send = 0; 
  }

  Wire.beginTransmission(address);
  Wire.write((uint8_t*)&wh_to_send, 4); 
  Wire.write((uint8_t*)&secs_to_send, 4);
  return (Wire.endTransmission() == 0);
}

// ==========================================
// HÀM XỬ LÝ LỖI / HẾT GÓI CỤC BỘ TRÊN SLAVE
// ==========================================
void stopAndQueueEvent(int socketIndex, uint8_t i2cAddr, SessionData &session, String reason) {
  float v = 0.0f, a = 0.0f, p = 0.0f, remWh = 0.0f; 
  uint32_t remS = 0;
  float usedKwh = 0.0f; 
  uint32_t usedSecs = 0;

  if (readI2CSafe(i2cAddr, v, a, p, remWh, remS)) {
      usedKwh = (session.limitKwh > 0.001f) ? (session.limitKwh - (remWh / 1000.0f)) : ((9999999.0f - remWh) / 1000.0f);
      usedSecs = (session.limitSecs > 0) ? (session.limitSecs - remS) : (99999999 - remS);
      if (usedKwh < 0) usedKwh = 0;
  }

  // Lưu gói dữ liệu Telemetry cuối cùng để ném lên MQTT cho tròn số
  StaticJsonDocument<256> docTel;
  docTel["hardwareId"] = myMAC; 
  docTel["socketIndex"] = socketIndex; 
  docTel["sessionId"] = session.sessionId;
  docTel["energyKwh"] = serialized(String(usedKwh, 4)); 
  docTel["uptimeSecs"] = usedSecs;
  docTel["voltage"] = serialized(String(v, 2)); 
  docTel["ampe"] = serialized(String(a, 2));
  
  String telStr; 
  serializeJson(docTel, telStr);
  if (socketIndex == 1) pendingTelemetry1 = telStr; 
  else pendingTelemetry2 = telStr;

  // Lưu gói Event báo ngắt
  StaticJsonDocument<256> docEvent;
  docEvent["event"] = "SESSION_STOPPED";
  docEvent["sessionId"] = session.sessionId;
  docEvent["socketIndex"] = socketIndex;
  docEvent["energyTotalKwh"] = usedKwh;
  docEvent["uptimeTotalSecs"] = usedSecs;
  docEvent["reason"] = reason;

  String evtStr; 
  serializeJson(docEvent, evtStr);
  
  if (socketIndex == 1) pendingEvent1 = evtStr;
  else pendingEvent2 = evtStr;

  session.sessionId = ""; 
}

void handleLocalSocket(int socketIndex, bool &isChargingFlag, uint8_t i2cAddr, SessionData &session) {
  if (!isChargingFlag) return;

  float v, a, p, remWh; uint32_t remS;
  if (readI2CSafe(i2cAddr, v, a, p, remWh, remS)) {
    float usedKwh = (session.limitKwh > 0.001f) ? (session.limitKwh - (remWh / 1000.0f)) : ((9999999.0f - remWh) / 1000.0f);
    if (usedKwh < 0) usedKwh = 0;
    uint32_t usedSecs = (session.limitSecs > 0) ? (session.limitSecs - remS) : (99999999 - remS);

    if (a < 0.05f) { 
      if (session.noLoadStartTime == 0) {
        session.noLoadStartTime = millis(); 
      } 
      else if (millis() - session.noLoadStartTime >= 10000 && !session.isWarningPhase) {
        Serial.printf(" -> [SOCKET %d] Đã bật 10s nhưng không có thiết bị. Bắt đầu cảnh báo!\n", socketIndex);
        session.isWarningPhase = true;
        session.warningCount = 0;
      }
    } else {
      session.noLoadStartTime = 0; 
      session.isWarningPhase = false;
      session.warningCount = 0;
    }

    if (session.isWarningPhase) {
      if (wav == NULL || !wav->isRunning()) {
        if (session.warningCount < 3) {
          playAudio("/4.wav");
          session.warningCount++;
          Serial.printf(" -> [SOCKET %d] Phát cảnh báo không tải lần %d/3\n", socketIndex, session.warningCount);
        } else {
          Serial.printf(" -> [SOCKET %d] Quá giờ không tải. TỰ ĐỘNG NGẮT ĐIỆN!\n", socketIndex);
          isChargingFlag = false;
          sendChargeToI2C(i2cAddr, 0, 0); 
          stopAndQueueEvent(socketIndex, i2cAddr, session, "NO_LOAD_TIMEOUT");
          
          session.noLoadStartTime = 0;
          session.isWarningPhase = false;
          session.warningCount = 0;
          return; 
        }
      }
    }

    if (remWh <= 0.01f || remS == 0) {
      Serial.printf(" -> [SOCKET %d] Đã đạt giới hạn. NGẮT!\n", socketIndex);
      isChargingFlag = false;
      String reason = (remS == 0) ? "TIME_LIMIT_REACHED" : "ENERGY_LIMIT_REACHED";
      stopAndQueueEvent(socketIndex, i2cAddr, session, reason);
      playAudio("/3.wav"); 
    }
    else if (millis() - session.lastTelemetryTime >= 5000) {
      session.lastTelemetryTime = millis();
      
      StaticJsonDocument<256> docTel;
      docTel["hardwareId"] = myMAC;
      docTel["socketIndex"] = socketIndex;
      docTel["sessionId"] = session.sessionId;
      docTel["energyKwh"] = serialized(String(usedKwh, 4)); 
      docTel["uptimeSecs"] = usedSecs;
      docTel["voltage"] = serialized(String(v, 2));        
      docTel["ampe"] = serialized(String(a, 2));        
      
      String telStr; 
      serializeJson(docTel, telStr);
      if (socketIndex == 1) pendingTelemetry1 = telStr; 
      else pendingTelemetry2 = telStr;
    }
  }
}

// ==========================================
// SETUP
// ==========================================
void setup() {
  Serial.begin(115200); 
  rs485.begin(9600); 
  rs485.setTimeout(250); 
  Wire.begin(); 
  
  pinMode(DE_RE_PIN, OUTPUT); digitalWrite(DE_RE_PIN, LOW); 
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(RELAY_NEXT_PIN, OUTPUT); digitalWrite(RELAY_NEXT_PIN, LOW); // Mặc định khóa điện ổ phía sau
  
  WiFi.mode(WIFI_OFF); 
  myMAC = WiFi.macAddress(); 
  myMAC.replace(":", "");

  Serial.println("\n--- SLAVE NODE SẴN SÀNG --- MAC: " + myMAC);
  
  if (!LittleFS.begin()) {
    Serial.println("[LỖI] Không thể mở LittleFS! Tính năng Audio sẽ bị tắt.");
  } else {
    out = new AudioOutputI2SNoDAC();
    out->SetGain(0.8); 
    wav = new AudioGeneratorWAV(); 
  }
}

void respondToMasterPolling() {
  // === Ổ SỐ 1 ===
  if (pendingEvent1 != "") {
    sendRS485("DATA:" + myMAC + ":" + pendingEvent1);
    pendingEvent1 = ""; 
    delay(300); 
  } 
  else if (pendingTelemetry1 != "") {
    sendRS485("DATA:" + myMAC + ":" + pendingTelemetry1);
    pendingTelemetry1 = ""; 
    delay(300); 
  }
  else if (isChargingID1) {
    float v = 0, a = 0, p = 0, remWh = 0; uint32_t remS = 0;
    if (readI2CSafe(I2C_ADDR_1, v, a, p, remWh, remS)) {
      float usedKwh = (session1.limitKwh > 0.001f) ? (session1.limitKwh - (remWh / 1000.0f)) : ((9999999.0f - remWh) / 1000.0f);
      uint32_t usedSecs = (session1.limitSecs > 0) ? (session1.limitSecs - remS) : (99999999 - remS);
      if (usedKwh < 0) usedKwh = 0;

      StaticJsonDocument<256> doc; 
      doc["hardwareId"] = myMAC; 
      doc["socketIndex"] = 1;
      doc["sessionId"] = session1.sessionId;
      doc["energyKwh"] = serialized(String(usedKwh, 4)); 
      doc["uptimeSecs"] = usedSecs;
      doc["voltage"] = serialized(String(v, 2)); 
      doc["ampe"] = serialized(String(a, 2));   
      
      String jsonStr; 
      serializeJson(doc, jsonStr); 
      sendRS485("DATA:" + myMAC + ":" + jsonStr);
      delay(300); 
    }
  }

  // === Ổ SỐ 2 ===
  if (pendingEvent2 != "") {
    sendRS485("DATA:" + myMAC + ":" + pendingEvent2);
    pendingEvent2 = ""; 
    delay(300); 
  } 
  else if (pendingTelemetry2 != "") {
    sendRS485("DATA:" + myMAC + ":" + pendingTelemetry2);
    pendingTelemetry2 = ""; 
    delay(300); 
  }
  else if (isChargingID2) {
    float v = 0, a = 0, p = 0, remWh = 0; uint32_t remS = 0;
    if (readI2CSafe(I2C_ADDR_2, v, a, p, remWh, remS)) {
      float usedKwh = (session2.limitKwh > 0.001f) ? (session2.limitKwh - (remWh / 1000.0f)) : ((9999999.0f - remWh) / 1000.0f);
      uint32_t usedSecs = (session2.limitSecs > 0) ? (session2.limitSecs - remS) : (99999999 - remS);
      if (usedKwh < 0) usedKwh = 0;

      StaticJsonDocument<256> doc; 
      doc["hardwareId"] = myMAC; 
      doc["socketIndex"] = 2;
      doc["sessionId"] = session2.sessionId;
      doc["energyKwh"] = serialized(String(usedKwh, 4)); 
      doc["uptimeSecs"] = usedSecs;
      doc["voltage"] = serialized(String(v, 2)); 
      doc["ampe"] = serialized(String(a, 2));   
      
      String jsonStr; 
      serializeJson(doc, jsonStr); 
      sendRS485("DATA:" + myMAC + ":" + jsonStr);
    }
  }
}

unsigned long lastLocalCheck = 0;

void loop() {
  // --- TẠM DỪNG CÔNG VIỆC CHÍNH KHI ĐANG NẠP OTA ĐỂ BẢO VỆ CHIP ---
  if (!isOtaMode) {
    
    // Duy trì vòng lặp phát nhạc
    if (wav != NULL && wav->isRunning()) {
      if (!wav->loop()) {
        wav->stop();
      }
    }

    // 1. NGƯỜI LÀM TỚ (SLAVE) PHẢI TỰ TÍNH TOÁN CÔNG VIỆC CỦA MÌNH
    if (millis() - lastLocalCheck >= 1000) {
      lastLocalCheck = millis();
      handleLocalSocket(1, isChargingID1, I2C_ADDR_1, session1);
      handleLocalSocket(2, isChargingID2, I2C_ADDR_2, session2);
    }

    // ==========================================================
    // 2. XỬ LÝ NÚT NHẤN - ỦY QUYỀN MỞ CỬA CHO Ổ CẮM TIẾP THEO
    // ==========================================================
    bool currentBtn = digitalRead(BUTTON_PIN);
    if (lastBtnState == HIGH && currentBtn == LOW) {
      delay(50);
      if (digitalRead(BUTTON_PIN) == LOW) { 
        if (isAuthenticated) { 
          Serial.println("[SLAVE] Đã bấm nút! Cấp điện 60s cho ổ phía sau...");
          digitalWrite(RELAY_NEXT_PIN, HIGH);
          isPairingNext = true;
          pairingTimerStart = millis();
          sendRS485("START_PAIRING"); 
        } else {
          Serial.println("[SLAVE CẢNH BÁO] Phải được Master duyệt mới có quyền cấp điện!");
        }
      }
    }
    lastBtnState = currentBtn;

    // 3. KIỂM TRA QUÁ GIỜ 60s (Chống cắm trộm)
    if (isPairingNext && (millis() - pairingTimerStart >= 60000)) {
       Serial.println("[SLAVE LỖI] Quá 60s không thấy Master chốt. CẮT ĐIỆN KẺ GIAN!");
       digitalWrite(RELAY_NEXT_PIN, LOW);
       isPairingNext = false;
    }
  }

  // ==========================================================
  // 4. LẮNG NGHE LỆNH TỪ MASTER TRUYỀN XUỐNG
  // ==========================================================
  if (rs485.available()) {
    String msg = rs485.readStringUntil('\n'); 
    msg.trim();
    if(msg.length() == 0) return; 

    // =========================================================
    // --- ĐÓN LÕNG GÓI TIN OTA TỪ MASTER ---
    // =========================================================
    if (msg.startsWith("OTA_START:" + myMAC + ":")) {
        if (wav != NULL && wav->isRunning()) wav->stop(); // Tắt loa khi nạp OTA

        int firstColon = msg.indexOf(':');
        int secondColon = msg.indexOf(':', firstColon + 1);
        int thirdColon = msg.indexOf(':', secondColon + 1);
        
        String sizeStr = msg.substring(secondColon + 1, thirdColon);
        String md5Str = msg.substring(thirdColon + 1);
        
        uint32_t fwSize = sizeStr.toInt();
        Serial.printf("[SLAVE OTA] Yêu cầu cấp phát: %u bytes\n", fwSize);
        
        if (fwSize > 0 && Update.begin(fwSize)) {
            if (md5Str.length() > 0) {
              Update.setMD5(md5Str.c_str()); 
            }
            isOtaMode = true;
            expectedOtaSeq = 0;
            sendRS485("OTA_ACK_START");
            Serial.println("[SLAVE OTA] Bắt đầu nạp Firmware mới...");
            
            // Tắt tạm thời các relay để an toàn điện trong lúc nạp
            sendChargeToI2C(I2C_ADDR_1, 0, 0); 
            isChargingID1 = false;
            sendChargeToI2C(I2C_ADDR_2, 0, 0); 
            isChargingID2 = false;
        } else {
            sendRS485("OTA_NACK_START");
            Serial.println("[SLAVE OTA LỖI] Không đủ bộ nhớ flash!");
        }
        return;
    }

    if (isOtaMode && msg.startsWith("OTA_DATA:" + myMAC + ":")) {
        int firstColon = msg.indexOf(':');
        int secondColon = msg.indexOf(':', firstColon + 1);
        int thirdColon = msg.indexOf(':', secondColon + 1);
        
        String seqStr = msg.substring(secondColon + 1, thirdColon);
        String hexData = msg.substring(thirdColon + 1);
        int seq = seqStr.toInt();

        if (seq == expectedOtaSeq) {
            int len = hexData.length() / 2;
            uint8_t binBuffer[64];
            for (int i = 0; i < len; i++) {
                String byteStr = hexData.substring(i * 2, i * 2 + 2);
                binBuffer[i] = (uint8_t)strtol(byteStr.c_str(), NULL, 16);
            }
            
            Update.write(binBuffer, len);
            sendRS485("OTA_ACK:" + String(seq));
            expectedOtaSeq++;
        } else {
            // Master gửi nhầm gói, bắt gửi lại gói trước đó
            sendRS485("OTA_ACK:" + String(expectedOtaSeq - 1));
        }
        return;
    }

    if (isOtaMode && msg.startsWith("OTA_END:" + myMAC)) {
        if (Update.end(true)) {
            sendRS485("OTA_ACK_END");
            Serial.println("[SLAVE OTA] Ghi thành công! Đang Reset...");
            delay(1000);
            ESP.restart();
        } else {
            sendRS485("OTA_FAIL_END");
            Serial.println("[SLAVE OTA LỖI] Kết thúc nạp thất bại!");
        }
        isOtaMode = false;
        return;
    }
    // =========================================================

    // --- A. XÁC THỰC BẢN THÂN VỚI MASTER ---
    int challengeIndex = msg.indexOf("CHALLENGE:");
    if (challengeIndex != -1) {
      String challengeStr = msg.substring(challengeIndex + 10);
      String myHash = generateMD5(challengeStr + "_" + SECRET_KEY);
      delay(15); 
      sendRS485("RESPONSE:" + myMAC + ":" + myHash);
      
      if (!isAuthenticated) {
         isAuthenticated = true; 
         Serial.println("[SLAVE OK] Xác thực Master thành công!");
      }
      return; 
    }

    // --- B. LẮNG NGHE LỆNH CHỐT ỦY QUYỀN ---
    if (msg == "PAIRING_SUCCESS" && isPairingNext) {
       Serial.println("[SLAVE OK] Sếp đã duyệt lính mới. GIỮ RƠ-LE VĨNH VIỄN!");
       isPairingNext = false; // Tắt đếm giờ, rơ-le giữ HIGH mãi mãi
       return;
    }

    // NẾU CHƯA ĐƯỢC XÁC THỰC, SẼ KHÔNG XỬ LÝ LỆNH BÊN DƯỚI
    if (!isAuthenticated) return;

    // --- C. BÁO CÁO DỮ LIỆU KHI ĐƯỢC GỌI TÊN ---
    if (msg.startsWith("REQ_DATA:")) {
      String askedMAC = msg.substring(9); 
      askedMAC.trim();
      
      if (askedMAC == myMAC) {
        respondToMasterPolling();
      }
      return;
    }
      
    // --- D. NHẬN LỆNH CẤU HÌNH TỪ MQTT CHUYỂN XUỐNG ---
    if (msg.startsWith("FWD_JSON:")) {
      String jsonPayload = msg.substring(9); 
      Serial.println("\n[SLAVE RX] Đã nhận chuỗi JSON: " + jsonPayload); 

      StaticJsonDocument<512> doc;
      DeserializationError error = deserializeJson(doc, jsonPayload);

      if (!error) {
        String targetMac = doc["targetMac"] | doc["hardwareId"] | "";
        Serial.println("[SLAVE DEBUG] MAC yêu cầu: " + targetMac + " | MAC của tôi: " + myMAC); 

        if (targetMac == myMAC) {
          String cmd = doc["cmd"] | "";
          int socketIndex = doc["socketIndex"] | 1;
          String sessionId = doc["sessionId"] | doc["session_id"] | ""; 

          Serial.println("[SLAVE DEBUG] Lệnh: " + cmd + " | Ổ cắm: " + String(socketIndex));

          if (cmd == "SESSION_START") {
            float limitKwh = doc["energyKwh"] | doc["energyLimitKwh"] | 0.0f;
            uint32_t limitSecs = doc["uptimeSecs"] | doc["timeLimitSecs"] | 0;

            if (socketIndex == 1) {
              session1.sessionId = sessionId; 
              session1.limitKwh = limitKwh; 
              session1.limitSecs = limitSecs;
              session1.noLoadStartTime = 0; 
              session1.isWarningPhase = false;
              session1.warningCount = 0;
              
              bool i2cSuccess = sendChargeToI2C(I2C_ADDR_1, limitKwh, limitSecs);
              if (i2cSuccess) { 
                isChargingID1 = true; 
                Serial.println("[SLAVE OK] Ghi I2C ổ 1 thành công. ĐÃ BẬT SẠC!");
                playAudio("/1.wav");
              } else {
                Serial.println("[SLAVE LỖI] Không tìm thấy IC/Vi điều khiển ở địa chỉ I2C 0x50!"); 
              }
            } 
            else if (socketIndex == 2) {
              session2.sessionId = sessionId; 
              session2.limitKwh = limitKwh; 
              session2.limitSecs = limitSecs;
              session2.noLoadStartTime = 0; 
              session2.isWarningPhase = false;
              session2.warningCount = 0;
              
              bool i2cSuccess = sendChargeToI2C(I2C_ADDR_2, limitKwh, limitSecs);
              if (i2cSuccess) { 
                isChargingID2 = true; 
                Serial.println("[SLAVE OK] Ghi I2C ổ 2 thành công. ĐÃ BẬT SẠC!");
                playAudio("/1.wav");
              } else {
                Serial.println("[SLAVE LỖI] Không tìm thấy IC/Vi điều khiển ở địa chỉ I2C 0x51!");
              }
            }
            
            if (isChargingID1 || isChargingID2) {
              StaticJsonDocument<128> ev; 
              ev["event"] = "SESSION_STARTED"; 
              ev["sessionId"] = sessionId; 
              ev["status"] = "SUCCESS";
              
              String evStr; 
              serializeJson(ev, evStr);
              
              if (socketIndex == 1) pendingEvent1 = evStr; 
              else pendingEvent2 = evStr;
            }
          } 
          
          else if (cmd == "SESSION_STOPPED" || cmd == "SESSION_STOP") {
            Serial.println("[SLAVE DEBUG] Nhận lệnh NGẮT SẠC");
            if (socketIndex == 1 && isChargingID1) {
              sendChargeToI2C(I2C_ADDR_1, 0, 0); 
              isChargingID1 = false;
              stopAndQueueEvent(1, I2C_ADDR_1, session1, "USER_CANCELLED");
              playAudio("/2.wav");
            } else if (socketIndex == 2 && isChargingID2) {
              sendChargeToI2C(I2C_ADDR_2, 0, 0); 
              isChargingID2 = false;
              stopAndQueueEvent(2, I2C_ADDR_2, session2, "USER_CANCELLED");
              playAudio("/2.wav");
            }
          }
        } else {
            Serial.println("[SLAVE DEBUG] Cảnh báo: Sai MAC, lệnh bị từ chối!");
        }
      } else {
          Serial.println("[SLAVE LỖI] Giải mã JSON thất bại!");
      }
    }
  }
}