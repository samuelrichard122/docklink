// lora_bridge.cpp - m6: bay1 is the gateway between bay2 (lora only) and the mqtt broker.
//
// every lora packet is plain text: bayId|type|seq|body      e.g.  bay2|EV|17|{"event":"TAMPER"}
//   bayId = always the satellite's id (bay2), in both directions, ACKs too
//   type  = ST (status), EV (event), CMD (command), ACK
//   seq   = 0-255, wraps around. bay2 numbers its ST/EV packets, we number our CMD packets
//   body  = exactly the mqtt json, passed through untouched (empty for ACK)
//
// what we do with each packet from bay2:
//   ST  -> publish the body on dock/bay2/status. no ACK (the next heartbeat replaces a lost one)
//   EV  -> ACK it right away, then publish on dock/bay2/event, unless we already handled that seq
//          (bay2 resends when our ACK got lost, so the same EV can arrive twice)
//   ACK -> bay2 got our command, we can send the next one
// and the other way: a command for bay2 arrives on mqtt -> queue it -> send it as CMD -> wait ~1 s for the ACK
// -> resend up to 3 times -> give up. after an ACK we wait 300 ms before the next command so bay2's status gets through. only one command in the air at a time (lora is half-duplex: a radio
// can either talk or listen, never both)
//
// the full rules are in LORA_PROTOCOL.md (and the shared doc), that's what talar builds bay2 against.
// library: "LoRa" by Sandeep Mistry (arduino library manager)

#include "config.h"
#if IS_GATEWAY   // only bay1 has a bridge. the matching #endif is at the very bottom

#include <SPI.h>    // the lora chip talks to the esp32 over spi (4 wires: clock, data in, data out, chip select)
#include <LoRa.h>   // sandeep mistry's library: turns "send these bytes" into the chip's register writes
#include "lora_bridge.h"
#include "link.h"   // linkPublish(): we don't own an mqtt client, link.cpp does

static bool radioOk = false;   // false if the chip didn't answer at startup -> bridge disabled, bay1 still works

// ---------------- commands waiting for bay2 ----------------
// a tiny "circular" queue: an array where the start position moves instead of shifting everything over.
// qHead = index of the oldest command, qCount = how many are waiting
struct QueuedCmd {
  String bay;
  String json;
};
static QueuedCmd queue[LORA_QUEUE_LEN];
static int qHead = 0;
static int qCount = 0;

// the command currently "in the air" (sent, waiting for its ACK)
static bool waitingAck = false;
static String inFlightBay;
static String inFlightPacket;    // the whole packet text, so a resend is exactly the same bytes
static uint8_t inFlightSeq = 0;
static int sends = 0;            // how many times this packet went out so far
static unsigned long lastSendMs = 0;
static unsigned long retryWaitMs = LORA_ACK_TIMEOUT_MS;   // this packet's ack timeout: 1 s + a random bit (see config.h)
static unsigned long lastAckMs = 0;   // when bay2 last ACKed a command. the next one waits LORA_GAP_AFTER_ACK_MS after it
static uint8_t nextCmdSeq = 0;   // uint8_t goes 255 -> 0 by itself (it can't hold 256), so the wrap is free

// ---------------- duplicate filter ----------------
// the last EV seq we handled from each satellite (-1 = nothing yet), and when we handled it.
// the time matters: same seq within LORA_DUP_WINDOW_MS = a resend, later = bay2 rebooted and reused the number.
// only bay2 exists, but 4 slots means a bay3 would just work
struct SeenSeq {
  String bay;
  int lastEvSeq;
  unsigned long lastEvMs;
};
static SeenSeq seen[4];
static int seenCount = 0;

static SeenSeq* seenFor(const String& bay) {
  // returns a pointer to that bay's slot so the caller can read AND change it
  for (int i = 0; i < seenCount; i++) {
    if (seen[i].bay == bay) return &seen[i];
  }
  if (seenCount < 4) {
    seen[seenCount] = { bay, -1, 0 };   // first packet from this bay
    return &seen[seenCount++];
  }
  return nullptr;   // table full (5+ satellites), no duplicate filtering for this one
}

// ---------------- sending ----------------
static void sendPacket(const String& packet) {
  // beginPacket / print / endPacket = fill the chip's buffer, then transmit.
  // endPacket() waits until the chip finished sending (~50-100 ms at SF7). that's the only wait in here.
  // afterwards the next LoRa.parsePacket() in bridgePoll() puts the radio back to listening
  LoRa.beginPacket();
  LoRa.print(packet);
  LoRa.endPacket();
  Serial.printf("[lora] -> %s\n", packet.c_str());
}

// send (or resend) the command in the air and start its ack timer.
// random(n) = a random number from 0 to n-1, so each wait is 1000-1199 ms instead of exactly 1000 every time
static void sendInFlight() {
  sendPacket(inFlightPacket);
  lastSendMs = millis();
  retryWaitMs = LORA_ACK_TIMEOUT_MS + random(LORA_RETRY_JITTER_MS);
}

static void sendAck(const String& bay, int seq) {
  sendPacket(bay + "|ACK|" + String(seq) + "|");   // empty body, the seq says which packet we're acknowledging
}

// ---------------- receiving ----------------
static void handlePacket(const String& packet, int rssi) {
  Serial.printf("[lora] <- %s  (rssi %d dBm)\n", packet.c_str(), rssi);   // rssi = signal strength, closer to 0 = stronger

  // split "bay2|EV|17|{...}" at the first three '|'. the body is everything after the third one,
  // so a '|' inside the json (a MSG text could have one) doesn't break anything
  int p1 = packet.indexOf('|');
  int p2 = packet.indexOf('|', p1 + 1);   // indexOf(c, from) = search starting at position from
  int p3 = packet.indexOf('|', p2 + 1);
  if (p1 <= 0 || p2 < 0 || p3 < 0) {
    Serial.println("[lora] not one of our packets (needs bayId|type|seq|body), ignored");
    return;
  }
  String bay  = packet.substring(0, p1);
  String type = packet.substring(p1 + 1, p2);
  String seqText = packet.substring(p2 + 1, p3);
  String body = packet.substring(p3 + 1);
  int seq = seqText.toInt();   // "17" -> 17. toInt() gives 0 for junk, so check it's really digits
  if (seqText.length() == 0 || seqText.length() > 3 || (seq == 0 && seqText != "0") || seq > 255) {
    Serial.println("[lora] bad seq, ignored");
    return;
  }
  if (bay == BAY_ID) return;   // a packet claiming to be from us: not possible normally, ignore it

  if (type == "ST") {
    if (!body.startsWith("{")) return;   // body must be json
    linkPublish(("dock/" + bay + "/status").c_str(), body.c_str());

  } else if (type == "EV") {
    sendAck(bay, seq);   // ACK first, ALWAYS, even for a duplicate: a duplicate means our last ACK got lost
    SeenSeq* s = seenFor(bay);
    // s->x = "the x field of the slot s points at". same seq AND recent = a resend, skip it
    if (s && s->lastEvSeq == seq && millis() - s->lastEvMs < LORA_DUP_WINDOW_MS) {
      Serial.printf("[lora] duplicate EV seq %d from %s, ACKed again but not published\n", seq, bay.c_str());
      return;
    }
    if (s && s->lastEvSeq == seq) {
      // same number but long after: bay2 must have rebooted and its counter came back around. it's new
      Serial.printf("[lora] EV seq %d from %s again but %lu s later, treating it as new\n",
                    seq, bay.c_str(), (millis() - s->lastEvMs) / 1000);
    }
    if (s) {
      s->lastEvSeq = seq;
      s->lastEvMs = millis();
    }
    if (body.startsWith("{")) linkPublish(("dock/" + bay + "/event").c_str(), body.c_str());

  } else if (type == "ACK") {
    if (waitingAck && bay == inFlightBay && seq == inFlightSeq) {
      waitingAck = false;   // delivered, the queue can move on (after a short gap, see bridgePoll)
      lastAckMs = millis();
      Serial.printf("[lora] %s ACKed CMD seq %d (after %d send%s)\n", bay.c_str(), seq, sends, sends == 1 ? "" : "s");
    }
    // an ACK for something we're not waiting on = a late duplicate ACK, nothing to do

  } else {
    Serial.printf("[lora] type %s isn't for the gateway, ignored\n", type.c_str());   // e.g. a CMD from another gateway
  }
}

// ---------------- public functions ----------------
void bridgeBegin() {
  // tell the esp32 which pins the spi bus uses on this board, then tell the library which pins
  // are chip select, reset and DIO0
  SPI.begin(LORA_SCK_PIN, LORA_MISO_PIN, LORA_MOSI_PIN, LORA_CS_PIN);
  LoRa.setPins(LORA_CS_PIN, LORA_RST_PIN, LORA_DIO0_PIN);
  // begin() resets the chip and checks it answers. it fails if the pins are wrong for this board
  if (!LoRa.begin(LORA_FREQ_HZ)) {
    Serial.println("[lora] radio didn't answer: bridge OFF (check the LORA_* pins in config.h). bay1 itself still works");
    return;
  }
  LoRa.setSpreadingFactor(LORA_SF);
  LoRa.setSignalBandwidth(LORA_BW_HZ);
  LoRa.setCodingRate4(LORA_CR);
  LoRa.setSyncWord(LORA_SYNC_WORD);
  LoRa.setTxPower(LORA_TX_POWER);
  LoRa.enableCrc();   // the chip adds a checksum, a corrupted packet gets thrown away instead of read as garbage
  radioOk = true;
  Serial.printf("[lora] bridge ready: %.0f MHz, SF%d, sync 0x%02X\n", LORA_FREQ_HZ / 1e6, LORA_SF, LORA_SYNC_WORD);
}

void bridgeCommand(const char* bayId, const char* json) {
  if (!radioOk) {
    Serial.printf("[lora] command for %s dropped: radio is off\n", bayId);
    return;
  }
  if (strchr(bayId, '|') || strlen(json) > 200) {   // a '|' in the id would break the packet format
    Serial.println("[lora] command dropped: bad bay id or too long");
    return;
  }
  if (qCount == LORA_QUEUE_LEN) {
    Serial.printf("[lora] queue full, command for %s dropped: %s\n", bayId, json);
    return;
  }
  // the slot after the last waiting command. % LORA_QUEUE_LEN wraps it back to 0 at the end of the array
  int slot = (qHead + qCount) % LORA_QUEUE_LEN;
  queue[slot].bay = bayId;
  queue[slot].json = json;
  qCount++;
}

void bridgePoll() {
  if (!radioOk) return;
  unsigned long now = millis();

  // 1. anything received? parsePacket() returns the packet's size, or 0 if nothing arrived.
  // it also (re)starts listening, so calling it every loop is what keeps the radio receiving
  int size = LoRa.parsePacket();
  if (size > 0) {
    String packet;
    while (LoRa.available()) packet += (char)LoRa.read();   // read the bytes one by one into a String
    handlePacket(packet, LoRa.packetRssi());
  }

  // 2. command in the air but no ACK yet: resend, or give up after LORA_RETRIES resends
  if (waitingAck && now - lastSendMs >= retryWaitMs) {
    if (sends < 1 + LORA_RETRIES) {
      sendInFlight();
      sends++;
    } else {
      Serial.printf("[lora] no ACK from %s after %d sends, gave up on: %s\n",
                    inFlightBay.c_str(), sends, inFlightPacket.c_str());
      waitingAck = false;   // the server will notice: the bay's state won't change, and offline after 60 s if it's dead
    }
  }

  // 3. nothing in the air and something queued: send the oldest command,
  // but not right after an ACK: bay2 is probably sending its new status right then, give it the air first.
  // millis() (not now) because handlePacket above may have just set lastAckMs, after now was read
  if (!waitingAck && qCount > 0 && millis() - lastAckMs >= LORA_GAP_AFTER_ACK_MS) {
    QueuedCmd& c = queue[qHead];   // & = work on the queue slot itself, not a copy
    inFlightBay = c.bay;
    inFlightSeq = nextCmdSeq++;
    inFlightPacket = c.bay + "|CMD|" + String(inFlightSeq) + "|" + c.json;
    qHead = (qHead + 1) % LORA_QUEUE_LEN;
    qCount--;
    sendInFlight();
    sends = 1;
    waitingAck = true;
  }
}

#endif  // IS_GATEWAY
