// LoRa_TestGateway - test tool (talar, T3): a spare TTGO pretending to be the bay1 gateway, so bay2's
// link_lora.cpp can be tested without bay1, wifi or the broker. it speaks the same protocol as lora_bridge.cpp
// (LORA_PROTOCOL.md) but prints to the serial monitor instead of publishing on mqtt. it is NOT the gateway firmware.
//
//   from bay2:  ST  -> printed (no ACK, like the real gateway)
//               EV  -> ACKed right away, printed once; a resend with the same seq is ACKed again but marked DUPLICATE
//   to bay2:    commands typed in the serial monitor -> CMD packets, resent every 1 s until ACKed (4 sends max)
//
// serial monitor: 115200 baud, line ending "New Line". commands:
//   unlock | lock | alarm_on | alarm_off | msg <text>    send a command to bay2
//   noack     toggle: stop / start ACKing bay2's events (bay2 should resend 3 times, then give up)
//   drop1     don't ACK the next event once (bay2 resends it, and the resend must NOT count as a second event)
//   dupcmd    resend the last command with the SAME seq (bay2 must ACK it but not act on it twice)
//   stats     print the counters
// the screen shows the same counters, so it also works on a power bank.
//
// board: "TTGO LoRa32-OLED", upload speed 115200. library: "LoRa" by Sandeep Mistry.
// SCREW THE ANTENNA ON BEFORE POWERING.

#include <SPI.h>
#include <LoRa.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// lora chip pins (TTGO LoRa32 V1.0 / V1.3) and radio settings: must match config.h exactly
const int PIN_LORA_SCK = 5, PIN_LORA_MISO = 19, PIN_LORA_MOSI = 27, PIN_LORA_CS = 18, PIN_LORA_RST = 14, PIN_LORA_DIO0 = 26;
const long FREQ_HZ = 915E6;
const int SF = 7, CR = 5, SYNC_WORD = 0x12, TX_POWER = 17;
const long BW_HZ = 125E3;
const unsigned long ACK_TIMEOUT_MS = 1000;
const int RETRIES = 3;
const char* SAT_ID = "bay2";

Adafruit_SSD1306 display(128, 64, &Wire, -1);
bool oledOk = false;

// counters shown on screen
unsigned long stCount = 0, evNew = 0, evDup = 0, cmdAcked = 0, cmdGaveUp = 0;
String lastEvent = "-", lastState = "-";
int lastRssi = 0;

// options
bool noAck = false;
bool dropNext = false;

// duplicate filter for bay2's events
int lastEvSeq = -1;

// the command in the air
bool waitingAck = false;
String inFlightPacket;
uint8_t inFlightSeq = 0;
int sends = 0;
unsigned long lastSendMs = 0;
uint8_t nextCmdSeq = 0;
String lastCmdPacket;   // for dupcmd

String rxLine;

bool findOled(int sda, int scl, int rst) {
  if (rst >= 0) { pinMode(rst, OUTPUT); digitalWrite(rst, LOW); delay(20); digitalWrite(rst, HIGH); delay(20); }
  Wire.end();
  Wire.begin(sda, scl);
  Wire.beginTransmission(0x3C);
  return Wire.endTransmission() == 0;
}

void show() {
  if (!oledOk) return;
  display.clearDisplay();
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println(noAck ? "TEST GATEWAY  NOACK" : "TEST GATEWAY");
  display.printf("bay2 %s\n", lastState.c_str());
  display.printf("ST %lu  EV %lu  dup %lu\n", stCount, evNew, evDup);
  display.printf("last EV %s\n", lastEvent.c_str());
  display.printf("CMD ok %lu  fail %lu\n", cmdAcked, cmdGaveUp);
  display.printf("RSSI %d\n", lastRssi);
  display.display();
}

void sendPacket(const String& p) {
  LoRa.beginPacket();
  LoRa.print(p);
  LoRa.endPacket();
  Serial.printf("-> %s\n", p.c_str());
}

// pulls the value of "key" out of a tiny flat json like {"state":"LOCKED",...}, enough for printing
String jsonField(const String& json, const String& key) {
  int k = json.indexOf("\"" + key + "\":\"");
  if (k < 0) return "";
  int start = k + key.length() + 4;
  int end = json.indexOf('"', start);
  return end < 0 ? "" : json.substring(start, end);
}

void handlePacket(const String& p) {
  int p1 = p.indexOf('|'), p2 = p.indexOf('|', p1 + 1), p3 = p.indexOf('|', p2 + 1);
  if (p1 <= 0 || p2 < 0 || p3 < 0) { Serial.printf("<- (not ours) %s\n", p.c_str()); return; }
  String bay = p.substring(0, p1), type = p.substring(p1 + 1, p2), body = p.substring(p3 + 1);
  int seq = p.substring(p2 + 1, p3).toInt();
  if (bay != SAT_ID) return;
  Serial.printf("<- %s   (rssi %d)\n", p.c_str(), lastRssi);

  if (type == "ST") {
    stCount++;
    lastState = jsonField(body, "state");
    Serial.printf("   STATUS #%lu: %s\n", stCount, body.c_str());

  } else if (type == "EV") {
    if (noAck) { Serial.println("   (noack mode: not ACKing, bay2 should resend)"); show(); return; }
    if (dropNext) { dropNext = false; Serial.println("   (drop1: not ACKing this one, bay2 should resend it)"); show(); return; }
    sendPacket(String(SAT_ID) + "|ACK|" + String(seq) + "|");   // ACK first, always
    if (seq == lastEvSeq) {
      evDup++;
      Serial.printf("   DUPLICATE event seq %d: ACKed again, NOT counted\n", seq);
    } else {
      lastEvSeq = seq;
      evNew++;
      lastEvent = jsonField(body, "event");
      Serial.printf("   EVENT #%lu: %s  (would be published on dock/bay2/event)\n", evNew, lastEvent.c_str());
    }

  } else if (type == "ACK") {
    if (waitingAck && seq == inFlightSeq) {
      waitingAck = false;
      cmdAcked++;
      Serial.printf("   bay2 ACKed CMD seq %d after %d send%s\n", seq, sends, sends == 1 ? "" : "s");
    }
  }
  show();
}

void sendCommand(const String& json) {
  if (waitingAck) { Serial.println("a command is still waiting for its ACK, try again in a second"); return; }
  inFlightSeq = nextCmdSeq++;
  inFlightPacket = String(SAT_ID) + "|CMD|" + String(inFlightSeq) + "|" + json;
  lastCmdPacket = inFlightPacket;
  sendPacket(inFlightPacket);
  sends = 1;
  lastSendMs = millis();
  waitingAck = true;
}

void handleSerial(String line) {
  line.trim();
  if (line.length() == 0) return;
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp);
  String arg = sp < 0 ? "" : line.substring(sp + 1);
  cmd.toLowerCase();
  if (cmd == "unlock" || cmd == "lock" || cmd == "alarm_on" || cmd == "alarm_off") {
    String up = cmd; up.toUpperCase();
    sendCommand("{\"cmd\":\"" + up + "\"}");
  } else if (cmd == "msg") {
    arg.replace("\"", "'");
    sendCommand("{\"cmd\":\"MSG\",\"text\":\"" + arg.substring(0, 21) + "\"}");
  } else if (cmd == "noack") {
    noAck = !noAck;
    Serial.printf("noack is now %s\n", noAck ? "ON (bay2's events won't be ACKed)" : "OFF");
  } else if (cmd == "drop1") {
    dropNext = true;
    Serial.println("the next event won't be ACKed once");
  } else if (cmd == "dupcmd") {
    if (lastCmdPacket.length() == 0) Serial.println("no command sent yet");
    else { Serial.println("resending the last command with the same seq:"); sendPacket(lastCmdPacket); }
  } else if (cmd == "stats") {
    Serial.printf("ST %lu | EV new %lu, duplicates %lu | CMD acked %lu, gave up %lu | last state %s\n",
                  stCount, evNew, evDup, cmdAcked, cmdGaveUp, lastState.c_str());
  } else {
    Serial.println("commands: unlock, lock, alarm_on, alarm_off, msg <text>, noack, drop1, dupcmd, stats");
  }
  show();
}

void setup() {
  Serial.begin(115200);
  delay(300);
  oledOk = findOled(21, 22, -1) || findOled(4, 15, 16);
  if (oledOk) { display.begin(SSD1306_SWITCHCAPVCC, 0x3C, true, false); display.setTextColor(SSD1306_WHITE); }

  SPI.begin(PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, PIN_LORA_CS);
  LoRa.setPins(PIN_LORA_CS, PIN_LORA_RST, PIN_LORA_DIO0);
  if (!LoRa.begin(FREQ_HZ)) {
    Serial.println("LoRa init FAILED");
    while (true) delay(1000);
  }
  LoRa.setSpreadingFactor(SF);
  LoRa.setSignalBandwidth(BW_HZ);
  LoRa.setCodingRate4(CR);
  LoRa.setSyncWord(SYNC_WORD);
  LoRa.setTxPower(TX_POWER);
  LoRa.enableCrc();
  Serial.println("Test gateway ready. Commands: unlock, lock, alarm_on, alarm_off, msg <text>, noack, drop1, dupcmd, stats");
  show();
}

void loop() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { handleSerial(rxLine); rxLine = ""; }
    else if (rxLine.length() < 100) rxLine += c;
  }

  int size = LoRa.parsePacket();
  if (size > 0) {
    String p;
    while (LoRa.available()) p += (char)LoRa.read();
    lastRssi = LoRa.packetRssi();
    handlePacket(p);
  }

  if (waitingAck && millis() - lastSendMs >= ACK_TIMEOUT_MS) {
    if (sends < 1 + RETRIES) {
      Serial.printf("   no ACK yet, resend %d of %d\n", sends, RETRIES);
      sendPacket(inFlightPacket);
      sends++;
      lastSendMs = millis();
    } else {
      waitingAck = false;
      cmdGaveUp++;
      Serial.printf("   bay2 never ACKed, gave up after %d sends\n", sends);
      show();
    }
  }
}
