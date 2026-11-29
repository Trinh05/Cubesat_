#include <Arduino.h>
#include <TinyGPSPlus.h>

TinyGPSPlus gps;

constexpr int GPS_RX_PIN = 1;  // Noi voi TX cua GPS
constexpr int GPS_TX_PIN = 2;  // Noi voi RX cua GPS (co the bo day)
constexpr uint32_t GPS_BAUD = 9600;
constexpr uint32_t FRESH_MS = 3000;

// Doi thanh true neu muon xem chuoi NMEA goc de kiem tra.
constexpr bool SHOW_RAW_NMEA = false;

uint32_t lastReport = 0;
uint32_t lastByteTime = 0;
bool receivedBytes = false;

void setup() {
  Serial.begin(115200);
  Serial1.begin(GPS_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);

  delay(1000);
  Serial.println("\nESP32-S3 + NEO-6M");
  Serial.println("GPS TX -> GPIO1, GPS RX -> GPIO2");
  Serial.println("Dat anten ngoai troi, mat gom huong len.");
}

void loop() {
  // Doc lien tuc, khong delay dai de tranh mat du lieu.
  while (Serial1.available() > 0) {
    char c = static_cast<char>(Serial1.read());
    receivedBytes = true;
    lastByteTime = millis();

    if (SHOW_RAW_NMEA) {
      Serial.write(c);
    }

    gps.encode(c);
  }

  uint32_t now = millis();
  if (now - lastReport < 1000) {
    return;
  }
  lastReport = now;

  Serial.println("\n--------------------------------");

  if (!receivedBytes || now - lastByteTime > FRESH_MS) {
    Serial.println("Khong nhan du lieu tu GPS.");
    Serial.println("Kiem tra nguon, GND va TX GPS -> GPIO1.");
    return;
  }

  if (gps.passedChecksum() == 0) {
    Serial.println("Co byte UART, nhung chua co ban tin GPS hop le.");
    Serial.println("Kiem tra baud GPS (mac dinh thu 9600).");
    Serial.println("Bat SHOW_RAW_NMEA de xem du lieu goc.");
    return;
  }

  Serial.print("So ve tinh: ");
  if (gps.satellites.isValid() &&
      gps.satellites.age() < FRESH_MS) {
    Serial.println(gps.satellites.value());
  } else {
    Serial.println("Chua co du lieu");
  }

  Serial.print("HDOP: ");
  if (gps.hdop.isValid() && gps.hdop.age() < FRESH_MS) {
    Serial.println(gps.hdop.hdop(), 2);
  } else {
    Serial.println("Chua co du lieu");
  }

  bool freshLocation =
      gps.location.isValid() &&
      gps.location.age() < FRESH_MS;

  if (!freshLocation) {
    Serial.println("Chua co toa do moi. Dang cho GPS bat ve tinh...");
    return;
  }
Serial.print("Thoi gian (UTC): ");
  if (gps.time.isValid() && gps.time.age() < FRESH_MS) {
    char tbuf[16];
    snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d",
             gps.time.hour(), gps.time.minute(), gps.time.second());
    Serial.println(tbuf);
  } else {
    Serial.println("Chua co du lieu");
  }
  double lat = gps.location.lat();
  double lng = gps.location.lng();

  Serial.print("Vi do: ");
  Serial.println(lat, 6);

  Serial.print("Kinh do: ");
  Serial.println(lng, 6);

  Serial.print("Do cao (m): ");
  if (gps.altitude.isValid() && gps.altitude.age() < FRESH_MS) {
    Serial.println(gps.altitude.meters(), 2);
  } else {
    Serial.println("Chua co du lieu");
  }

  Serial.print("Toc do (km/h): ");
  if (gps.speed.isValid() && gps.speed.age() < FRESH_MS) {
    Serial.println(gps.speed.kmph(), 2);
  } else {
    Serial.println("Chua co du lieu");
  }

  Serial.print("Google Maps: https://www.google.com/maps?q=");
  Serial.print(lat, 6);
  Serial.print(",");
  Serial.println(lng, 6);
}