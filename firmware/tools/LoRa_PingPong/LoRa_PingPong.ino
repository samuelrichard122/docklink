// LoRa_PingPong - T2 (talar): LoRa point-to-point ping between bay2 and another TTGO LoRa32 (V1.0 or V1.3).
// Same file on both boards. The role is picked at compile time:
//   default            -> PING board (bay2): sends "bay2|PING|<seq>|" every 2 s and waits up to 1 s for the answer
//   -DROLE_PONG        -> PONG board: answers every PING with "bay2|PONG|<seq>|"
// Radio settings are the ones agreed in the shared doc (must match the gateway exactly):
//   915 MHz, SF7, BW 125 kHz, CR 4/5, sync word 0x12, CRC on, 17 dBm.
// SCREW THE ANTENNA ON BEFORE POWERING: transmitting without one can damage the radio.
// ===== CHOOSE THE ROLE =====
// Leave the next line commented out for the PING board (bay2).
// Remove the two slashes (//) at its start for the PONG board (the responder), then upload.
// #define ROLE_PONG
// ===========================

#include <SPI.h>
#include <LoRa.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// LoRa chip pins on the TTGO LoRa32 V1.3
const int PIN_LORA_SCK = 5, PIN_LORA_MISO = 19, PIN_LORA_MOSI = 27, PIN_LORA_CS = 18, PIN_LORA_RST = 14, PIN_LORA_DIO0 = 26;

const unsigned long PING_EVERY_MS = 2000;
const unsigned long PONG_TIMEOUT_MS = 1000;

Adafruit_SSD1306 display(128, 64, &Wire, -1);
bool oledOk = false;

// The OLED is on SDA 21 / SCL 22 on a V1.3, and on SDA 4 / SCL 15 (reset 16) on an older V1.0.
// Try both so the screen works on either board.
bool findOled(int sda, int scl, int rst) {
  if (rst >= 0) { pinMode(rst, OUTPUT); digitalWrite(rst, LOW); delay(20); digitalWrite(rst, HIGH); delay(20); }
  Wire.end();
  Wire.begin(sda, scl);
  Wire.beginTransmission(0x3C);
  return Wire.endTransmission() == 0;
}

#ifdef ROLE_PONG
const bool IS_PING = false;
#else
const bool IS_PING = true;
#endif

uint8_t seq = 0;
unsigned long sent = 0, answered = 0, received = 0;
unsigned long lastPingMs = 0, waitingSince = 0;
bool waiting = false;
int lastRssi = 0;
float lastSnr = 0;
unsigned long lastRttMs = 0;
String lastLine = "";

void show() {
  if (!oledOk) return;
  display.clearDisplay();
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println(IS_PING ? "T2 PING (bay2)" : "T2 PONG (responder)");
  display.println("915MHz SF7 sync 0x12");
  display.println();
  if (IS_PING) {
    display.printf("Sent:     %lu\n", sent);
    display.printf("Answered: %lu\n", answered);
    display.printf("RTT: %lu ms\n", lastRttMs);
  } else {
    display.printf("Pings:    %lu\n", received);
    display.println();
    display.println();
  }
  display.printf("RSSI %d  SNR %.1f", lastRssi, lastSnr);
  display.display();
}

void sendPacket(const String &p) {
  LoRa.beginPacket();
  LoRa.print(p);
  LoRa.endPacket();  // blocks only while this short packet is on air
}

// Packet format from the shared doc: bayId|type|seq|body
bool parse(const String &p, String &type, int &s) {
  int a = p.indexOf('|');
  int b = p.indexOf('|', a + 1);
  int c = p.indexOf('|', b + 1);
  if (a < 0 || b < 0 || c < 0) return false;
  if (p.substring(0, a) != "bay2") return false;
  type = p.substring(a + 1, b);
  s = p.substring(b + 1, c).toInt();
  return true;
}

void setup() {
  Serial.begin(115200);
  delay(300);
  oledOk = findOled(21, 22, -1) || findOled(4, 15, 16);
  if (oledOk) {
    display.begin(SSD1306_SWITCHCAPVCC, 0x3C, true, false);
    display.setTextColor(SSD1306_WHITE);
  }
  Serial.println(oledOk ? "Screen found" : "No screen found (continuing without it)");

  SPI.begin(PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, PIN_LORA_CS);
  LoRa.setPins(PIN_LORA_CS, PIN_LORA_RST, PIN_LORA_DIO0);
  if (!LoRa.begin(915E6)) {
    Serial.println("LoRa init FAILED. Check the board is a TTGO LoRa32 V1.3.");
    if (oledOk) { display.clearDisplay(); display.setCursor(0, 0); display.println("LoRa init FAILED"); display.display(); }
    while (true) delay(1000);
  }
  LoRa.setSpreadingFactor(7);
  LoRa.setSignalBandwidth(125E3);
  LoRa.setCodingRate4(5);
  LoRa.setSyncWord(0x12);
  LoRa.enableCrc();
  LoRa.setTxPower(17);

  Serial.println(IS_PING ? "T2 PING board (bay2) ready" : "T2 PONG board ready");
  show();
}

void loop() {
  unsigned long now = millis();

  // 1) PING board: send a ping every 2 s
  if (IS_PING && !waiting && now - lastPingMs >= PING_EVERY_MS) {
    seq++;
    String p = "bay2|PING|" + String(seq) + "|";
    sendPacket(p);
    sent++;
    waiting = true;
    waitingSince = lastPingMs = millis();
    Serial.println("-> " + p);
    show();
  }
  if (IS_PING && waiting && millis() - waitingSince > PONG_TIMEOUT_MS) {
    waiting = false;
    Serial.printf("   no answer to PING %u (timeout)\n", seq);
  }

  // 2) Both boards: poll the radio, never block
  int size = LoRa.parsePacket();
  if (size > 0) {
    String p;
    while (LoRa.available()) p += (char)LoRa.read();
    lastRssi = LoRa.packetRssi();
    lastSnr = LoRa.packetSnr();
    String type; int s;
    if (!parse(p, type, s)) {
      Serial.println("   ignored: " + p);
    } else if (!IS_PING && type == "PING") {
      received++;
      Serial.printf("<- %s  (RSSI %d, SNR %.1f)\n", p.c_str(), lastRssi, lastSnr);
      String reply = "bay2|PONG|" + String(s) + "|";
      sendPacket(reply);
      Serial.println("-> " + reply);
      show();
    } else if (IS_PING && type == "PONG" && waiting && s == seq) {
      waiting = false;
      answered++;
      lastRttMs = millis() - waitingSince;
      Serial.printf("<- %s  RTT %lu ms (RSSI %d, SNR %.1f)  answered %lu/%lu\n",
                    p.c_str(), lastRttMs, lastRssi, lastSnr, answered, sent);
      show();
    }
  }
}
