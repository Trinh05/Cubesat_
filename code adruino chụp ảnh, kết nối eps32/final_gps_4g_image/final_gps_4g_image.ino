#include <Arduino.h>
#include "esp_camera.h"
#include <mbedtls/base64.h>
#include <TinyGPSPlus.h>

// --- PHẦN CỨNG ---
// 4G A7680C -> Serial1:  TX của A7680C -> GPIO 42, RX của A7680C -> GPIO 41
#define SIM_RX_PIN 42
#define SIM_TX_PIN 41
// GPS NEO-6M -> Serial2: TX của GPS -> GPIO 1, RX của GPS -> GPIO 2
#define GPS_RX_PIN 1
#define GPS_TX_PIN 2
#define GPS_BAUD   9600

TinyGPSPlus gps;

// Thông tin Server EMQX Cloud
const char* MQTT_HOST       = "x71f888c.ala.eu-central-1.emqxsl.com";
const uint16_t MQTT_PORT    = 8883;
const char* MQTT_USER       = "your-name";
const char* MQTT_PASSWORD   = "your-pass";
const char* TOPIC_TELEMETRY = "cubesat/nhom-7f29/telemetry";
const char* TOPIC_IMAGE     = "cubesat/nhom-7f29/image";
const char* TOPIC_CMD       = "cubesat/nhom-7f29/cmd";

// AT+CMQTTPAYLOAD chỉ nhận tối đa 10240 byte mỗi lần
constexpr size_t MQTT_MAX_PAYLOAD = 10240;
static char imgPayload[MQTT_MAX_PAYLOAD];

char clientId[32];
unsigned long seq = 0;
unsigned long lastSend = 0;
unsigned long lastCapture = 0;
unsigned long lastGpsLog = 0;
bool mqttConnected = false;
bool cameraOk = false;
int jpegQuality = 12;

// Trạng thái điều khiển từ Trạm mặt đất (Telecommand)
bool autoCapture = false;     // Mặc định OFF khớp với giao diện web
bool pendingCapture = false;  // Cờ bật lên khi nhận lệnh CAPTURE

// Bộ đệm bắt lệnh MQTT gửi từ A7680C (+CMQTTRXPAYLOAD)
String simLineBuf = "";
bool expectCmdPayload = false;

// ---------------------------------------------------------------------
// GPS & BẮT LỆNH TELECOMMAND TỪ SERIAL1
// ---------------------------------------------------------------------
void pollGPS() {
  while (Serial2.available() > 0) gps.encode(Serial2.read());
}

void handleSimLine(String line) {
  line.trim();
  if (line.length() == 0) return;

  if (line.startsWith("+CMQTTRXPAYLOAD:")) {
    expectCmdPayload = true;
    return;
  }

  if (expectCmdPayload) {
    expectCmdPayload = false;
    String cmd = line;
    cmd.toUpperCase();
    Serial.println("[TC DOWNLINK] Nhan lenh tu Tram mat dat: " + cmd);

    if (cmd.indexOf("CAPTURE") != -1) {
      pendingCapture = true;
    } else if (cmd.indexOf("AUTO_ON") != -1) {
      autoCapture = true;
      lastCapture = millis();
      Serial.println("-> Che do tu chup: ON (15s/anh)");
    } else if (cmd.indexOf("AUTO_OFF") != -1) {
      autoCapture = false;
      Serial.println("-> Che do tu chup: OFF (chi chup khi bam nut)");
    }
  }
}

void feedSimChar(char c) {
  if (c == '\n') {
    handleSimLine(simLineBuf);
    simLineBuf = "";
  } else if (c != '\r') {
    if (simLineBuf.length() < 160) simLineBuf += c;
  }
}

void pollSIM() {
  while (Serial1.available()) {
    feedSimChar((char)Serial1.read());
  }
}

// Ghi các trường GPS dạng JSON (bổ sung alt và speed m/s)
int gpsFields(char* out, size_t n) {
  bool fix = gps.location.isValid() && gps.location.age() < 10000;
  double lat = fix ? gps.location.lat() : 0.0;
  double lng = fix ? gps.location.lng() : 0.0;
  int sats = gps.satellites.isValid() ? (int)gps.satellites.value() : 0;
  double hdop = gps.hdop.isValid() ? gps.hdop.hdop() : 99.9;
  double alt = gps.altitude.isValid() ? gps.altitude.meters() : 0.0;
  double spd = gps.speed.isValid() ? gps.speed.mps() : 0.0;
  return snprintf(out, n,
                  "\"fix\":%d,\"lat\":%.6f,\"lng\":%.6f,\"sats\":%d,\"hdop\":%.2f,\"alt\":%.1f,\"speed\":%.2f",
                  fix ? 1 : 0, lat, lng, sats, hdop, alt, spd);
}

// ---------------------------------------------------------------------
// Hàm gửi lệnh AT (vừa chờ vừa đọc GPS và không làm mất lệnh MQTT)
// ---------------------------------------------------------------------
bool sendAT(String cmd, String expected, uint32_t timeout = 3000, bool silent = false) {
  pollSIM();
  Serial1.println(cmd);

  uint32_t start = millis();
  String response = "";
  while (millis() - start < timeout) {
    pollGPS();
    while (Serial1.available()) {
      char c = (char)Serial1.read();
      feedSimChar(c);
      response += c;
      if (response.length() > 512) response.remove(0, 256);
    }
    if (response.indexOf(expected) != -1) {
      return true;
    }
    delay(1);
  }
  if (!silent) {
    Serial.println("[Loi AT] " + cmd + " -> Phan hoi: " + response);
  }
  return false;
}

String queryAT(const char* cmd, uint32_t timeout = 400) {
  pollSIM();
  Serial1.println(cmd);
  uint32_t start = millis();
  String resp = "";
  while (millis() - start < timeout) {
    pollGPS();
    while (Serial1.available()) {
      char c = (char)Serial1.read();
      feedSimChar(c);
      resp += c;
    }
    if (resp.indexOf("OK") != -1 || resp.indexOf("ERROR") != -1) break;
    delay(1);
  }
  return resp;
}

// Đọc điện áp pin (AT+CBC) và cường độ sóng 4G (AT+CSQ) từ A7680C
void readSimMetrics(float &battV, int &rssiDbm) {
  String cbc = queryAT("AT+CBC", 400);
  int idx = cbc.indexOf("+CBC:");
  if (idx != -1) {
    String line = cbc.substring(idx + 5);
    int eol = line.indexOf('\n');
    if (eol != -1) line = line.substring(0, eol);
    int comma = line.lastIndexOf(',');
    String val = (comma != -1) ? line.substring(comma + 1) : line;
    val.replace("V", "");
    val.replace("v", "");
    val.trim();
    float v = val.toFloat();
    if (v > 20.0f) v /= 1000.0f;  // Đổi mV sang V nếu module trả về mV
    if (v > 1.0f && v < 15.0f) battV = v;
  }

  String csq = queryAT("AT+CSQ", 400);
  int cIdx = csq.indexOf("+CSQ:");
  if (cIdx != -1) {
    int raw = csq.substring(cIdx + 5).toInt();
    if (raw >= 0 && raw <= 31) rssiDbm = -113 + 2 * raw;
  }
}

// Đăng ký nghe topic lệnh điều khiển từ Trạm mặt đất
bool subscribeCmdTopic() {
  String subTopicCmd = "AT+CMQTTSUBTOPIC=0," + String(strlen(TOPIC_CMD)) + ",1";
  if (!sendAT(subTopicCmd, ">", 2000)) return false;
  if (!sendAT(TOPIC_CMD, "OK", 2000)) return false;
  if (!sendAT("AT+CMQTTSUB=0", "+CMQTTSUB: 0,0", 5000)) return false;
  Serial.println("---> Da dang ky nhan lenh (Subscribe): " + String(TOPIC_CMD));
  return true;
}

// Khởi tạo mạng 4G và kết nối MQTT
bool connect4G_EMQX() {
  Serial.println("\n1. Dang kiem tra module A7680C va SIM...");
  if (!sendAT("AT", "OK", 2000)) return false;
  if (!sendAT("AT+CPIN?", "READY", 3000)) {
    Serial.println("-> Chua nhan SIM!");
    return false;
  }

  Serial.println("2. Dang cho dang ky song 4G...");
  if (!sendAT("AT+CEREG?", "0,1", 3000, true) &&
      !sendAT("AT+CEREG?", "0,5", 3000, true) &&
      !sendAT("AT+CREG?", "0,1", 3000, true)) {
    Serial.println("-> Chua bat duoc song 4G...");
    return false;
  }

  Serial.println("3. Kich hoat mang Data 4G (APN: v-internet)...");
  sendAT("AT+CGDCONT=1,\"IP\",\"v-internet\"", "OK", 3000);
  sendAT("AT+CGACT=1,1", "OK", 5000, true);

  Serial.println("4. Cau hinh SSL (Bat SNI) va khoi dong MQTT...");
  sendAT("AT+CSSLCFG=\"sslversion\",0,4", "OK", 2000);
  sendAT("AT+CSSLCFG=\"authmode\",0,0", "OK", 2000);
  sendAT("AT+CSSLCFG=\"enableSNI\",0,1", "OK", 2000);

  sendAT("AT+CMQTTDISC=0,60", "OK", 1000, true);
  sendAT("AT+CMQTTREL=0", "OK", 1000, true);
  sendAT("AT+CMQTTSTOP", "OK", 1000, true);
  delay(500);

  sendAT("AT+CMQTTSTART", "+CMQTTSTART: 0", 5000, true);
  delay(500);

  String accqCmd = "AT+CMQTTACCQ=0,\"" + String(clientId) + "\",1";
  if (!sendAT(accqCmd, "OK", 3000)) return false;

  sendAT("AT+CMQTTSSLCFG=0,0", "OK", 2000);

  Serial.println("5. Dang dang nhap vao EMQX Cloud...");
  String connCmd = "AT+CMQTTCONNECT=0,\"tcp://" + String(MQTT_HOST) + ":" + String(MQTT_PORT) +
                   "\",60,1,\"" + String(MQTT_USER) + "\",\"" + String(MQTT_PASSWORD) + "\"";

  if (sendAT(connCmd, "+CMQTTCONNECT: 0,0", 15000)) {
    Serial.println("---> Da ket noi EMQX Cloud qua 4G thanh cong!");
    subscribeCmdTopic();
    return true;
  }

  Serial.println("---> Ket noi EMQX that bai!");
  return false;
}

// Hàm publish dữ liệu tổng quát lên MQTT
bool publish4G(const char* topic, const uint8_t* data, size_t len) {
  String topicCmd = "AT+CMQTTTOPIC=0," + String(strlen(topic));
  if (!sendAT(topicCmd, ">", 2000)) return false;
  if (!sendAT(topic, "OK", 2000)) return false;

  String payloadCmd = "AT+CMQTTPAYLOAD=0," + String(len);
  if (!sendAT(payloadCmd, ">", 2000)) return false;

  pollSIM();

  size_t sent = 0;
  while (sent < len) {
    size_t n = len - sent;
    if (n > 256) n = 256;
    Serial1.write(data + sent, n);
    sent += n;
    pollGPS();
  }
  Serial1.println();

  uint32_t start = millis();
  String resp = "";
  while (millis() - start < 3000) {
    pollGPS();
    while (Serial1.available()) {
      char c = (char)Serial1.read();
      feedSimChar(c);
      resp += c;
    }
    if (resp.indexOf("OK") != -1) break;
    delay(1);
  }

  return sendAT("AT+CMQTTPUB=0,1,60", "+CMQTTPUB: 0,0", 15000);
}

bool publish4G_String(const char* topic, const char* payload) {
  return publish4G(topic, (const uint8_t*)payload, strlen(payload));
}

// ---------------------------------------------------------------------
// Chụp ảnh OV2640, mã hóa Base64 thẳng vào buffer tĩnh và gửi lên MQTT
// ---------------------------------------------------------------------
bool captureAndSendImage() {
  camera_fb_t *frame = esp_camera_fb_get();
  if (!frame) {
    Serial.println("Khong lay duoc khung hinh tu camera!");
    return false;
  }
  if (frame->format != PIXFORMAT_JPEG) {
    esp_camera_fb_return(frame);
    return false;
  }

  char gpsBuf[192];
  gpsFields(gpsBuf, sizeof(gpsBuf));
  int head = snprintf(imgPayload, sizeof(imgPayload),
                      "{\"source\":\"ov2640_4g\",%s,\"image\":\"", gpsBuf);

  size_t olen = 0;
  int rc = mbedtls_base64_encode((unsigned char*)imgPayload + head,
                                 sizeof(imgPayload) - head - 3,
                                 &olen, frame->buf, frame->len);
  size_t jpegLen = frame->len;
  esp_camera_fb_return(frame);

  if (rc != 0) {
    Serial.printf("Anh qua lon (%u byte JPEG) -> tang muc nen cho lan sau\n",
                  (unsigned)jpegLen);
    sensor_t *s = esp_camera_sensor_get();
    if (s && jpegQuality < 40) {
      jpegQuality += 4;
      s->set_quality(s, jpegQuality);
      Serial.printf("jpeg_quality -> %d\n", jpegQuality);
    }
    return false;
  }

  imgPayload[head + olen]     = '"';
  imgPayload[head + olen + 1] = '}';
  imgPayload[head + olen + 2] = '\0';
  size_t total = head + olen + 2;

  Serial.printf("Dang day goi tin anh len MQTT (%u byte JPEG, %u byte payload)...\n",
                (unsigned)jpegLen, (unsigned)total);
  return publish4G(TOPIC_IMAGE, (const uint8_t*)imgPayload, total);
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("\nKhoi dong 1U CubeSat (Camera + 4G MQTT 2-Chieu + GPS)...");
  Serial.printf("psramFound=%d, heap=%u, psram=%u\n", psramFound(),
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());

  Serial1.setRxBufferSize(2048);
  Serial1.begin(115200, SERIAL_8N1, SIM_RX_PIN, SIM_TX_PIN);
  Serial2.setRxBufferSize(2048);
  Serial2.begin(GPS_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);

  camera_config_t cfg = {};
  cfg.ledc_channel = LEDC_CHANNEL_0;
  cfg.ledc_timer = LEDC_TIMER_0;
  cfg.pin_d0 = 11;
  cfg.pin_d1 = 9;
  cfg.pin_d2 = 8;
  cfg.pin_d3 = 10;
  cfg.pin_d4 = 12;
  cfg.pin_d5 = 18;
  cfg.pin_d6 = 17;
  cfg.pin_d7 = 16;
  cfg.pin_xclk = 15;
  cfg.pin_pclk = 13;
  cfg.pin_vsync = 6;
  cfg.pin_href = 7;
  cfg.pin_sccb_sda = 4;
  cfg.pin_sccb_scl = 5;
  cfg.pin_pwdn = -1;
  cfg.pin_reset = -1;
  cfg.xclk_freq_hz = 20000000;
  cfg.pixel_format = PIXFORMAT_JPEG;

  const bool hasPsram = psramFound();
  cfg.frame_size = hasPsram ? FRAMESIZE_QVGA : FRAMESIZE_QQVGA;
  cfg.jpeg_quality = jpegQuality;
  cfg.fb_count = hasPsram ? 2 : 1;
  cfg.fb_location = hasPsram ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  cfg.grab_mode = hasPsram ? CAMERA_GRAB_LATEST : CAMERA_GRAB_WHEN_EMPTY;

  esp_err_t err = esp_camera_init(&cfg);
  if (err != ESP_OK) {
    Serial.printf("Khoi tao camera that bai: 0x%x (%s)\n", err, esp_err_to_name(err));
  } else {
    cameraOk = true;
    Serial.println("Khoi tao camera thanh cong!");
  }

  snprintf(clientId, sizeof(clientId), "cubesat-%012llx", (unsigned long long)ESP.getEfuseMac());
  delay(3000);
}

void loop() {
  pollGPS();
  pollSIM();

  // Log GPS mỗi 5 giây
  if (millis() - lastGpsLog >= 5000) {
    lastGpsLog = millis();
    bool fix = gps.location.isValid() && gps.location.age() < 10000;
    Serial.printf("[GPS] fix=%d sats=%d chars=%lu loi_checksum=%lu\n",
                  fix ? 1 : 0,
                  gps.satellites.isValid() ? (int)gps.satellites.value() : 0,
                  (unsigned long)gps.charsProcessed(),
                  (unsigned long)gps.failedChecksum());
  }

  if (!mqttConnected) {
    mqttConnected = connect4G_EMQX();
    if (!mqttConnected) {
      delay(5000);
      return;
    }
  }

  // 1. Ưu tiên xử lý lệnh CAPTURE từ Trạm mặt đất ngay lập tức
  if (pendingCapture) {
    pendingCapture = false;
    if (cameraOk) {
      Serial.println("[TC] Thuc thi chup anh theo lenh tu Tram mat dat...");
      if (captureAndSendImage()) {
        Serial.println("[TC] Da gui anh theo lenh thanh cong!");
      } else {
        Serial.println("[TC] Chup hoac gui anh that bai!");
      }
    }
  }

  // 2. Gửi Telemetry (Pin thật + Nhiệt độ chip + Sóng 4G + GPS) mỗi 2 giây
  if (millis() - lastSend >= 2000) {
    lastSend = millis();

    static float battV = 0.0f;
    static int rssiDbm = 0;
    readSimMetrics(battV, rssiDbm);
    float obcTemp = temperatureRead();

    char gpsBuf[192];
    gpsFields(gpsBuf, sizeof(gpsBuf));

    char payload[512];
    snprintf(payload, sizeof(payload),
             "{\"source\":\"cubesat_4g\",\"seq\":%lu,\"batt\":%.2f,\"temp\":%.1f,\"rssi\":%d,%s}",
             seq + 1, battV, obcTemp, rssiDbm, gpsBuf);

    if (publish4G_String(TOPIC_TELEMETRY, payload)) {
      ++seq;
      Serial.printf("Gui Telemetry #%lu (batt=%.2fV, temp=%.1fC, rssi=%ddBm)\n",
                    seq, battV, obcTemp, rssiDbm);
    } else {
      Serial.println("Gui Telemetry that bai -> Ket noi lai...");
      mqttConnected = false;
    }
  }

  // 3. Tự động chụp mỗi 15 giây (CHỈ chạy khi web bật AUTO: ON)
  if (autoCapture && cameraOk && millis() - lastCapture >= 15000) {
    lastCapture = millis();
    if (captureAndSendImage()) {
      Serial.println("[AUTO] Chup va gui anh thanh cong!");
    } else {
      Serial.println("[AUTO] Chup hoac gui anh that bai!");
    }
  }
}