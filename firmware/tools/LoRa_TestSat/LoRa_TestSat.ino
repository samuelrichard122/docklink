// LoRa_TestSat.ino - m6 TEST TOOL for the spare ttgo: pretends to be bay2 over lora so i can test bay1's bridge.
// this is NOT the bay2 firmware (talar writes that: link_lora.cpp inside DockLink_Bay). no state machine here,
// i just type packets by hand in the serial monitor and watch what the gateway does.
//
// serial monitor: 115200 baud, "New Line". commands:
//   st LOCKED       send a status packet (ST) with that state (AVAILABLE / LOCKED / UNLOCKED / ALARM)
//   ev RETURN       send an event packet (EV) and retry until the gateway ACKs it (RETURN / REMOVED / TAMPER ...)
//   dup             resend the last EV with the SAME seq -> the gateway should ACK it but not publish it again
//   noack           toggle: stop/start ACKing commands -> the gateway should resend 3 times, then give up
//   quiet           toggle: stop/start the 30 s heartbeat -> the server should mark bay2 offline after 60 s
// incoming CMD packets get printed and ACKed automatically.
//
// board: same settings as DockLink_Bay ("TTGO LoRa32-OLED", 115200). library: "LoRa" by Sandeep Mistry.
// the radio settings MUST match config.h in DockLink_Bay, or the two boards can't hear each other

#include <SPI.h>
#include <LoRa.h>

// lora pins: same on a ttgo lora32 v1 and v1.3. on a T3 V1.6 board change RST to 23
const int LORA_SCK = 5, LORA_MISO = 19, LORA_MOSI = 27, LORA_CS = 18, LORA_RST = 14, LORA_DIO0 = 26;

const char* BAY = "bay2";
const unsigned long HEARTBEAT_MS = 30000;
const unsigned long ACK_TIMEOUT_MS = 1000;
const int RETRIES = 3;

uint8_t nextSeq = 0;          // our ST/EV numbering, wraps 255 -> 0 by itself
int lastCmdSeq = -1;          // last CMD seq we handled from the gateway (duplicate filter)
String lastEvPacket;          // for "dup"
bool ackCommands = true;
bool heartbeat = true;
String state = "LOCKED";
unsigned long lastHeartbeatMs = 0;

// the EV waiting for its ACK
bool waitingAck = false;
String evPacket;
uint8_t evSeq = 0;
int evSends = 0;
unsigned long evSentMs = 0;

String rxLine;

void sendPacket(const String& p) {
  LoRa.beginPacket();
  LoRa.print(p);
  LoRa.endPacket();   // waits until it's sent (~0.1 s), then parsePacket() in loop() listens again
  Serial.printf("-> %s\n", p.c_str());
}

void sendStatus() {
  sendPacket(String(BAY) + "|ST|" + String(nextSeq++) + "|{\"state\":\"" + state + "\",\"occupied\":true,\"battery_v\":3.90}");
  lastHeartbeatMs = millis();
}

void sendEvent(const String& ev) {
  if (waitingAck) {
    Serial.println("still waiting for the last EV's ACK, try again in a few seconds");
    return;
  }
  evSeq = nextSeq++;
  evPacket = String(BAY) + "|EV|" + String(evSeq) + "|{\"event\":\"" + ev + "\"}";
  lastEvPacket = evPacket;
  sendPacket(evPacket);
  evSends = 1;
  evSentMs = millis();
  waitingAck = true;
}

void handlePacket(const String& p) {
  Serial.printf("<- %s  (rssi %d)\n", p.c_str(), LoRa.packetRssi());
  int p1 = p.indexOf('|'), p2 = p.indexOf('|', p1 + 1), p3 = p.indexOf('|', p2 + 1);
  if (p1 <= 0 || p2 < 0 || p3 < 0) return;
  if (p.substring(0, p1) != BAY) return;   // for another bay
  String type = p.substring(p1 + 1, p2);
  int seq = p.substring(p2 + 1, p3).toInt();
  String body = p.substring(p3 + 1);

  if (type == "ACK" && waitingAck && seq == evSeq) {
    waitingAck = false;
    Serial.printf("   EV seq %d ACKed after %d send(s)\n", seq, evSends);
  } else if (type == "CMD") {
    if (!ackCommands) {
      Serial.println("   (noack is ON: not answering)");
      return;
    }
    sendPacket(String(BAY) + "|ACK|" + String(seq) + "|");
    if (seq == lastCmdSeq) {
      Serial.println("   duplicate CMD (our ACK got lost), ACKed again, not handled twice");
      return;
    }
    lastCmdSeq = seq;
    Serial.printf("   COMMAND: %s\n", body.c_str());
    // fake the state change so the next status looks right (a real bay would run its state machine)
    if (body.indexOf("\"UNLOCK\"") >= 0) state = "UNLOCKED";
    else if (body.indexOf("\"LOCK\"") >= 0 || body.indexOf("\"ALARM_OFF\"") >= 0) state = "LOCKED";
    else if (body.indexOf("\"ALARM_ON\"") >= 0) state = "ALARM";
  }
}

void handleSerial(String line) {
  line.trim();
  if (line.startsWith("st")) {
    if (line.length() > 3) state = line.substring(3);
    sendStatus();
  } else if (line.startsWith("ev ")) {
    sendEvent(line.substring(3));
  } else if (line == "dup") {
    if (lastEvPacket.length()) sendPacket(lastEvPacket);
  } else if (line == "noack") {
    ackCommands = !ackCommands;
    Serial.printf("ACKing commands: %s\n", ackCommands ? "ON" : "OFF");
  } else if (line == "quiet") {
    heartbeat = !heartbeat;
    Serial.printf("heartbeat: %s\n", heartbeat ? "ON" : "OFF (server should mark bay2 offline in ~60 s)");
  } else if (line.length()) {
    Serial.println("commands: st <STATE>, ev <EVENT>, dup, noack, quiet");
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_CS);
  LoRa.setPins(LORA_CS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(915E6)) {
    Serial.println("lora radio didn't answer, check the pins");
    while (true) delay(1000);
  }
  // MUST match DockLink_Bay's config.h
  LoRa.setSpreadingFactor(7);
  LoRa.setSignalBandwidth(125E3);
  LoRa.setCodingRate4(5);
  LoRa.setSyncWord(0x12);
  LoRa.setTxPower(17);
  LoRa.enableCrc();
  Serial.println("LoRa_TestSat ready as bay2. commands: st <STATE>, ev <EVENT>, dup, noack, quiet");
  sendStatus();
}

void loop() {
  int size = LoRa.parsePacket();
  if (size > 0) {
    String p;
    while (LoRa.available()) p += (char)LoRa.read();
    handlePacket(p);
  }

  if (waitingAck && millis() - evSentMs >= ACK_TIMEOUT_MS) {
    if (evSends < 1 + RETRIES) {
      sendPacket(evPacket);   // same seq: the gateway drops it if it already got the first one
      evSends++;
      evSentMs = millis();
    } else {
      Serial.println("   no ACK after 4 sends, gave up");
      waitingAck = false;
    }
  }

  if (heartbeat && millis() - lastHeartbeatMs >= HEARTBEAT_MS) sendStatus();

  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      handleSerial(rxLine);
      rxLine = "";
    } else if (rxLine.length() < 80) {
      rxLine += c;
    }
  }
}
