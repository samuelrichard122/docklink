// link_lora.cpp - T3 (talar): bay2's link to the server, over LoRa through the bay1 gateway.
// bay2 has no wifi, so this replaces link.cpp on bay2. same 4 functions (link.h), so the state machine
// doesn't know the difference. the gateway side is lora_bridge.cpp; the rules are in LORA_PROTOCOL.md.
//
// every packet is plain text: bayId|type|seq|body      e.g.  bay2|EV|5|{"event":"RETURN"}
//   uplink   ST  = status heartbeat, same json as dock/<id>/status. fire and forget (the next one replaces a lost one)
//   (we never start a ST or EV less than 200 ms after our previous packet, so the gateway is listening again)
//            EV  = event, same json as dock/<id>/event. the gateway ACKs it; no ACK within ~1 s -> resend,
//                  up to 3 resends (4 sends max), then give up. events queue up so none is lost while one is in the air
//   downlink CMD = command, same json as dock/<id>/cmd. we ACK right away, drop duplicates (same seq as the last
//                  one we handled, within 10 s = our ACK got lost and the gateway resent it), then hand it to fsmCommand()
//   ACK          = "bay2|ACK|<seq>|", empty body, seq = the packet being acknowledged
// bay2 numbers its ST and EV packets with one counter (0-255, wraps). the gateway numbers its CMD packets.
//
// serial monitor (115200, "New Line"): the m3 commands still work (LOCK, UNLOCK, ALARM_ON, ALARM_OFF, MSG <text>,
// STATUS, IR), plus EVENT <name> to send a test event over lora without touching the sensors (e.g. EVENT RETURN).
//
// library: "LoRa" by Sandeep Mistry, ArduinoJson 7

#include "config.h"
#if !IS_GATEWAY   // bay2 only. on bay1 this whole file compiles to nothing. the matching #endif is at the bottom

#include <SPI.h>
#include <LoRa.h>
#include <ArduinoJson.h>
#include "link.h"
#include "bay_fsm.h"

static bool radioOk = false;
static uint8_t nextSeq = 0;      // our ST/EV counter. uint8_t wraps 255 -> 0 by itself

// ---------------- events waiting to be sent ----------------
// same circular queue as the gateway's command queue: qHead = oldest, qCount = how many
static String evQueue[LORA_QUEUE_LEN];
static int qHead = 0;
static int qCount = 0;

// the event currently in the air (sent, waiting for the gateway's ACK)
static bool waitingAck = false;
static String inFlightPacket;    // whole packet text, so a resend is exactly the same bytes (same seq)
static uint8_t inFlightSeq = 0;
static int sends = 0;
static unsigned long lastSendMs = 0;
static unsigned long retryWaitMs = LORA_ACK_TIMEOUT_MS;   // this event's ack timeout: 1 s + a random bit (see config.h)

// spacing between our own packets (see LORA_MIN_TX_GAP_MS in config.h): when we last transmitted anything
static unsigned long lastTxMs = 0;

// a status waiting for the gap to pass. only the newest one matters (it describes the bay right now),
// so a second status before the first went out just replaces it
static bool stPending = false;
static String pendingStJson;

// duplicate filter for commands: the last CMD seq we acted on (-1 = none yet) and when.
// same seq within LORA_DUP_WINDOW_MS = the gateway resent it; later = the gateway rebooted and reused the number
static int lastCmdSeq = -1;
static unsigned long lastCmdMs = 0;

static String rxLine;            // serial input

static void pollSerial();
static void handlePacket(const String& packet, int rssi);

// ---------------- radio helpers ----------------
static void sendPacket(const String& packet) {
  // fill the chip's buffer and transmit. endPacket() waits until it's sent (~50 ms at SF7), the only wait here.
  // the next LoRa.parsePacket() in linkPoll() puts the radio back to listening
  LoRa.beginPacket();
  LoRa.print(packet);
  LoRa.endPacket();
  lastTxMs = millis();   // ACKs count too: what follows an ACK is exactly what the gateway was missing
  Serial.printf("[lora] -> %s\n", packet.c_str());
}

// true once enough time passed since our last packet that the gateway is listening again
static bool gapPassed() {
  return millis() - lastTxMs >= LORA_MIN_TX_GAP_MS;
}

// send the waiting status, if there is one and the gap has passed. the seq is picked now, at send time
static void flushStatus() {
  if (!stPending || !gapPassed()) return;
  stPending = false;
  sendPacket(String(BAY_ID) + "|ST|" + String(nextSeq++) + "|" + pendingStJson);
}

// send (or resend) the event in the air and start its ack timer.
// random(n) = 0 to n-1, so each wait is 1000-1199 ms. stops us and the gateway retrying in lockstep
static void sendInFlight() {
  sendPacket(inFlightPacket);
  lastSendMs = millis();
  retryWaitMs = LORA_ACK_TIMEOUT_MS + random(LORA_RETRY_JITTER_MS);
}

static void sendAck(int seq) {
  sendPacket(String(BAY_ID) + "|ACK|" + String(seq) + "|");
}

// ---------------- link.h ----------------
void linkBegin() {
  SPI.begin(LORA_SCK_PIN, LORA_MISO_PIN, LORA_MOSI_PIN, LORA_CS_PIN);
  LoRa.setPins(LORA_CS_PIN, LORA_RST_PIN, LORA_DIO0_PIN);
  if (!LoRa.begin(LORA_FREQ_HZ)) {
    Serial.println("[lora] radio didn't answer: link OFF (check the LORA_* pins in config.h). the bay still runs from serial");
  } else {
    // must match the gateway exactly (config.h, shared doc)
    LoRa.setSpreadingFactor(LORA_SF);
    LoRa.setSignalBandwidth(LORA_BW_HZ);
    LoRa.setCodingRate4(LORA_CR);
    LoRa.setSyncWord(LORA_SYNC_WORD);
    LoRa.setTxPower(LORA_TX_POWER);
    LoRa.enableCrc();
    radioOk = true;
    Serial.printf("[lora] %s link ready: %.0f MHz, SF%d, sync 0x%02X\n", BAY_ID, LORA_FREQ_HZ / 1e6, LORA_SF, LORA_SYNC_WORD);
  }
  Serial.println("[link] serial commands: LOCK, UNLOCK, ALARM_ON, ALARM_OFF, MSG <text>, STATUS, IR, EVENT <name>");
}

void linkPoll() {
  pollSerial();
  if (!radioOk) return;
  unsigned long now = millis();

  // 1. anything received? parsePacket() also (re)starts listening, so calling it every loop keeps us receiving
  int size = LoRa.parsePacket();
  if (size > 0) {
    String packet;
    while (LoRa.available()) packet += (char)LoRa.read();
    handlePacket(packet, LoRa.packetRssi());
  }

  // 2. a status waiting for the gap? it goes first: it's what the dashboard shows
  flushStatus();

  // 3. event in the air but no ACK yet: resend the same packet, or give up after LORA_RETRIES resends.
  // && gapPassed() = if we just sent something, the resend waits a few more ms (it's never more than 200)
  if (waitingAck && now - lastSendMs >= retryWaitMs && gapPassed()) {
    if (sends < 1 + LORA_RETRIES) {
      Serial.printf("[lora] no ACK for seq %d yet, resend %d of %d\n", inFlightSeq, sends, LORA_RETRIES);
      sendInFlight();
      sends++;
    } else {
      Serial.printf("[lora] no ACK after %d sends, gave up on: %s\n", sends, inFlightPacket.c_str());
      waitingAck = false;   // same as the gateway: the fsm's own timeouts cover it (TAMPER repeats, RETURN times out)
    }
  }

  // 4. nothing in the air and an event waiting: send the oldest one, once the gap has passed
  // (e.g. TAMPER right after the ALARM status: before, the two went out back to back and the first TAMPER got lost)
  if (!waitingAck && qCount > 0 && gapPassed()) {
    inFlightSeq = nextSeq++;
    inFlightPacket = String(BAY_ID) + "|EV|" + String(inFlightSeq) + "|" + evQueue[qHead];
    qHead = (qHead + 1) % LORA_QUEUE_LEN;
    qCount--;
    sendInFlight();
    sends = 1;
    waitingAck = true;
  }
}

void linkSendStatus(const char* state, bool occupied, float batteryV) {
  char json[128];
  snprintf(json, sizeof(json), "{\"state\":\"%s\",\"occupied\":%s,\"battery_v\":%.2f}",
           state, occupied ? "true" : "false", batteryV);
  Serial.printf("UP   dock/%s/status %s\n", BAY_ID, json);
  if (!radioOk) return;
  // ST is never ACKed or retried. it goes out right away if we've been quiet for 200 ms, otherwise
  // linkPoll() sends it once the gap has passed (a newer status before then replaces this one)
  pendingStJson = json;
  stPending = true;
  flushStatus();
}

void linkSendEvent(const char* event) {
  char json[64];
  snprintf(json, sizeof(json), "{\"event\":\"%s\"}", event);
  Serial.printf("UP   dock/%s/event %s\n", BAY_ID, json);
  if (!radioOk) return;
  if (qCount == LORA_QUEUE_LEN) {
    // 4 events already waiting: keep the newest picture of what happened, drop the oldest
    Serial.printf("[lora] event queue full, dropped the oldest: %s\n", evQueue[qHead].c_str());
    qHead = (qHead + 1) % LORA_QUEUE_LEN;
    qCount--;
  }
  evQueue[(qHead + qCount) % LORA_QUEUE_LEN] = json;
  qCount++;
  // linkPoll() sends it as soon as nothing else is waiting for an ACK and the 200 ms gap has passed
}

void linkPublish(const char*, const char*) {}   // gateway only, never called on bay2

// ---------------- receiving ----------------
static void handlePacket(const String& packet, int rssi) {
  Serial.printf("[lora] <- %s  (rssi %d dBm)\n", packet.c_str(), rssi);

  // split at the first three '|' only: the body (json) may contain '|' (a MSG text could)
  int p1 = packet.indexOf('|');
  int p2 = packet.indexOf('|', p1 + 1);
  int p3 = packet.indexOf('|', p2 + 1);
  if (p1 <= 0 || p2 < 0 || p3 < 0) {
    Serial.println("[lora] not one of our packets, ignored");
    return;
  }
  String bay = packet.substring(0, p1);
  String type = packet.substring(p1 + 1, p2);
  String seqText = packet.substring(p2 + 1, p3);
  String body = packet.substring(p3 + 1);
  int seq = seqText.toInt();
  if (seqText.length() == 0 || seqText.length() > 3 || (seq == 0 && seqText != "0") || seq > 255) {
    Serial.println("[lora] bad seq, ignored");
    return;
  }
  if (bay != BAY_ID) return;   // for another satellite

  if (type == "ACK") {
    if (waitingAck && seq == inFlightSeq) {
      waitingAck = false;
      Serial.printf("[lora] gateway ACKed EV seq %d (after %d send%s)\n", seq, sends, sends == 1 ? "" : "s");
    }
    // an ACK we're not waiting for = a late duplicate, nothing to do

  } else if (type == "CMD") {
    sendAck(seq);   // ACK first, always, even a duplicate: a duplicate means our last ACK got lost
    if (seq == lastCmdSeq && millis() - lastCmdMs < LORA_DUP_WINDOW_MS) {
      Serial.printf("[lora] duplicate CMD seq %d, ACKed again but not acted on\n", seq);
      return;
    }
    if (seq == lastCmdSeq) {
      // same number but long after: the gateway rebooted and its counter started over. it's a new command
      Serial.printf("[lora] CMD seq %d again but %lu s later, treating it as new\n", seq, (millis() - lastCmdMs) / 1000);
    }
    lastCmdSeq = seq;
    lastCmdMs = millis();

    JsonDocument doc;
    if (deserializeJson(doc, body)) {
      Serial.println("[lora] bad json in CMD, ignored");
      return;
    }
    String cmd = doc["cmd"] | "";
    String text = doc["text"] | "";
    cmd.toUpperCase();
    if (cmd.length() == 0) {
      Serial.println("[lora] CMD json has no \"cmd\", ignored");
      return;
    }
    Serial.printf("DOWN lora %s %s\n", cmd.c_str(), text.c_str());
    fsmCommand(cmd, text);   // same entry point as serial and bay1's mqtt commands

  } else {
    Serial.printf("[lora] type %s isn't for a satellite, ignored\n", type.c_str());
  }
}

// ---------------- serial input (same as link.cpp, plus EVENT <name>) ----------------
static void pollSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      rxLine.trim();
      if (rxLine.length() > 0) {
        int space = rxLine.indexOf(' ');
        String cmd = (space < 0) ? rxLine : rxLine.substring(0, space);
        String arg = (space < 0) ? "" : rxLine.substring(space + 1);
        cmd.toUpperCase();
        Serial.printf("DOWN serial %s %s\n", cmd.c_str(), arg.c_str());
        if (cmd == "EVENT") {
          // test only: send an event over lora without the sensors, e.g. EVENT RETURN
          arg.toUpperCase();
          if (arg.length() > 0) linkSendEvent(arg.c_str());
        } else {
          fsmCommand(cmd, arg);
        }
      }
      rxLine = "";
    } else if (rxLine.length() < 100) {
      rxLine += c;
    }
  }
}

#endif  // !IS_GATEWAY
