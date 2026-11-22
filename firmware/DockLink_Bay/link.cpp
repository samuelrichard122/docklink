// link.cpp - mqtt version of the link (m4). bay1 only: talks to our emqx serverless broker over wifi + tls.
// (we planned on hivemq cloud, but its free hosted plan is gone, so we moved to emqx serverless. same mqtt, same topics)
// (bay2 has no wifi, so talar's bay uses a lora version of the link instead, link_lora.cpp. same 4 functions)
// m6: bay1 is also the lora gateway. we subscribe to dock/+/cmd (every bay's commands): commands for bay1 go to
// our own fsm like before, commands for any other bay get handed to the lora bridge (lora_bridge.cpp) to radio over.
// and the bridge publishes bay2's packets through linkPublish()
//
// the whole file is wrapped in #if IS_GATEWAY (set in config.h), so the same sketch folder builds bay2 too:
// with IS_GATEWAY 0 this file compiles to nothing and talar's link_lora.cpp takes over
//
// the big picture:
//   uplink   = linkSendStatus / linkSendEvent build the same json as before and PUBLISH it
//              on dock/bay1/status and dock/bay1/event
//   downlink = we SUBSCRIBE to dock/bay1/cmd. when the broker pushes a message there,
//              onMqttMessage() turns {"cmd":"MSG","text":"hi"} into fsmCommand("MSG", "hi")
//   the serial monitor commands from m3 still work too (debugging + demo backup if the hotspot dies)
//
// the state machine still has no idea any of this exists. it calls the same functions as in m3
//
// libraries: PubSubClient 2.8 (the mqtt part), ArduinoJson 7 (reading the cmd json).
// WiFi.h and WiFiClientSecure.h come with the esp32 board package, nothing to install

#include "config.h"            // first, because IS_GATEWAY lives in there
#if IS_GATEWAY                 // everything below only exists on the gateway (bay1). the matching #endif is at the very bottom

#include <WiFi.h>              // the esp32's wifi radio: join a network, check if we're connected
#include <WiFiClientSecure.h>  // a tcp connection wrapped in tls (encrypted + checks the server's certificate)
#include <PubSubClient.h>      // mqtt client: connect to the broker, publish, subscribe
#include <ArduinoJson.h>       // parses the json in incoming commands
#include "link.h"
#include "secrets.h"           // wifi + broker passwords. NOT shared, see secrets.example.h
#include "bay_fsm.h"           // for fsmCommand(), where incoming commands get handed off
#include "lora_bridge.h"       // m6: bridgeCommand(), for commands meant for bay2

// ---------------- the broker's root certificate ----------------
// this is how the bay knows it's talking to the real emqx broker and not some laptop on the same hotspot
// pretending to be it. emqx's certificate for *.emqxsl.com is signed by digicert, and that chain ends at
// this root: "DigiCert Global Root G2" (it's the emqxsl-ca.crt file the emqx console links to).
// during the tls handshake the broker sends its certificate chain, and the esp32 checks that it really
// leads back to this root. if not -> connection refused.
// i only store the root (not emqx's own certificate) because theirs gets renewed regularly,
// the root is valid until 2038.
// sha256 fingerprint, if a ta asks: CB:3C:CB:B7:60:31:E5:E0:13:8F:8D:D3:9A:23:F9:DE:47:FF:C3:5E:43:C1:14:4C:EA:27:D4:6A:5A:B1:CB:5F
// R"EOF( ... )EOF" = a "raw string": everything between the brackets is taken as-is,
// new lines included, so i can paste the .crt file without adding \n and quotes on every line
static const char BROKER_ROOT_CA[] = R"EOF(
-----BEGIN CERTIFICATE-----
MIIDjjCCAnagAwIBAgIQAzrx5qcRqaC7KGSxHQn65TANBgkqhkiG9w0BAQsFADBh
MQswCQYDVQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3
d3cuZGlnaWNlcnQuY29tMSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBH
MjAeFw0xMzA4MDExMjAwMDBaFw0zODAxMTUxMjAwMDBaMGExCzAJBgNVBAYTAlVT
MRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMxGTAXBgNVBAsTEHd3dy5kaWdpY2VydC5j
b20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBSb290IEcyMIIBIjANBgkqhkiG
9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuzfNNNx7a8myaJCtSnX/RrohCgiN9RlUyfuI
2/Ou8jqJkTx65qsGGmvPrC3oXgkkRLpimn7Wo6h+4FR1IAWsULecYxpsMNzaHxmx
1x7e/dfgy5SDN67sH0NO3Xss0r0upS/kqbitOtSZpLYl6ZtrAGCSYP9PIUkY92eQ
q2EGnI/yuum06ZIya7XzV+hdG82MHauVBJVJ8zUtluNJbd134/tJS7SsVQepj5Wz
tCO7TG1F8PapspUwtP1MVYwnSlcUfIKdzXOS0xZKBgyMUNGPHgm+F6HmIcr9g+UQ
vIOlCsRnKPZzFBQ9RnbDhxSJITRNrw9FDKZJobq7nMWxM4MphQIDAQABo0IwQDAP
BgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIBhjAdBgNVHQ4EFgQUTiJUIBiV
5uNu5g/6+rkS7QYXjzkwDQYJKoZIhvcNAQELBQADggEBAGBnKJRvDkhj6zHd6mcY
1Yl9PMWLSn/pvtsrF9+wX3N3KjITOYFnQoQj8kVnNeyIv/iPsGEMNKSuIEyExtv4
NeF22d+mQrvHRAiGfzZ0JFrabA0UWTW98kndth/Jsw1HKj2ZL7tcu7XUIOGZX1NG
Fdtom/DzMNU+MeKNhJ7jitralj41E6Vf8PlwUHBHQRFXGU7Aj64GxJUTFy8bJZ91
8rGOmaFvE7FBcf6IKshPECBV1/MUReXgRPTqh5Uykw7+U0b6LJ3/iyK5S9kJRaTe
pLiaWN0bfVKfjllDiIGknibVb63dDcY3fe0Dkhvld1927jyNxF1WW6LZZm6zNTfl
MrY=
-----END CERTIFICATE-----
)EOF";

// ---------------- the objects that do the work ----------------
// layers, bottom to top: wifi radio -> tls connection (tlsClient) -> mqtt on top of it (mqtt).
// PubSubClient doesn't care how bytes travel, it just gets handed a "client" to read/write through.
// giving it a WiFiClientSecure instead of a plain WiFiClient is the whole difference between port 1883 and 8883
static WiFiClientSecure tlsClient;
static PubSubClient mqtt(tlsClient);

// topic strings, built once in linkBegin() from BAY_ID (so bay ids never get typed by hand)
static char topicStatus[40];   // "dock/bay1/status"
static char topicEvent[40];    // "dock/bay1/event"
static char topicCmd[40];      // "dock/bay1/cmd"
// the client id is how the broker tells clients apart. two clients with the same id kick each other off,
// so it has to be unique per board (the python server will use a different one).
static const char* CLIENT_ID = "docklink-" BAY_ID;   // two "strings" side by side get glued together by the compiler

// timers for the retry logic (ms since boot, same millis() pattern as the scheduler in the .ino)
static unsigned long lastWifiTryMs = 0;
static unsigned long lastMqttTryMs = 0;
static bool wifiWasUp = false;   // so i only print "wifi up/down" when it changes, not every loop

static String rxLine;   // serial input, same as m3

// forward declarations: "these functions exist further down", so i can use them before they're written
static void pollSerial();
static void pollNetwork();
static void tryMqttConnect();
static void onMqttMessage(char* topic, byte* payload, unsigned int length);
static void publishJson(const char* topic, const char* json);

// ---------------- setup ----------------
void linkBegin() {
  // snprintf = printf, but into a char array instead of the serial port. the size stops it from
  // writing past the end of the array if the text is ever too long
  snprintf(topicStatus, sizeof(topicStatus), "dock/%s/status", BAY_ID);
  snprintf(topicEvent,  sizeof(topicEvent),  "dock/%s/event",  BAY_ID);
  snprintf(topicCmd,    sizeof(topicCmd),    "dock/%s/cmd",    BAY_ID);

  // catch the classic mistake: forgot to fill in secrets.h. strcmp returns 0 when two strings are equal
  if (strcmp(WIFI_SSID, "your-hotspot-name") == 0) {
    Serial.println("[link] !!! secrets.h still has the placeholder values, fill it in !!!");
  }

  // WIFI_STA = "station" mode: join an existing network (as opposed to making our own access point)
  WiFi.mode(WIFI_STA);
  // begin() only STARTS joining, it returns right away. the radio does the rest in the background
  // and pollNetwork() checks WiFi.status() to find out when it's done. that's what keeps boot non-blocking
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiTryMs = millis();
  Serial.printf("[link] joining wifi \"%s\"...\n", WIFI_SSID);

  // tls: check the broker's certificate against the root above (instead of setInsecure(), which trusts anyone)
  tlsClient.setCACert(BROKER_ROOT_CA);
  // give up on a tls handshake after this many SECONDS (the default is way too long, the bay would
  // freeze for ages if the hotspot has no internet)
  tlsClient.setHandshakeTimeout(TLS_TIMEOUT_S);

  mqtt.setServer(MQTT_HOST, MQTT_PORT);  // where the broker is. hostname, not ip: tls checks the name too
  mqtt.setCallback(onMqttMessage);       // "call this function whenever a message arrives on a topic i subscribed to"
  mqtt.setSocketTimeout(TLS_TIMEOUT_S);  // same idea for waiting on the broker's replies (seconds)
  // keepalive: if nothing else is sent, PubSubClient pings the broker this often (seconds) so both
  // sides notice a dead connection. 15 s is the default, i'm just making it visible
  mqtt.setKeepAlive(15);

  Serial.println("[link] serial commands still work: LOCK, UNLOCK, ALARM_ON, ALARM_OFF, MSG <text>, STATUS, IR");
}

// ---------------- called every loop ----------------
void linkPoll() {
  pollSerial();    // typed commands (m3 path, unchanged)
  pollNetwork();   // wifi + mqtt upkeep, and receiving mqtt messages
}

// keeps wifi and mqtt alive without ever waiting in a loop.
// the one exception is tryMqttConnect(): the tls handshake itself blocks for ~1-3 s.
// that's the freeze we agreed to accept: it only happens while offline, at most once every MQTT_RETRY_MS
static void pollNetwork() {
  unsigned long now = millis();
  bool wifiUp = (WiFi.status() == WL_CONNECTED);   // WL_CONNECTED = joined and got an ip address

  // only print when it changes
  if (wifiUp != wifiWasUp) {
    wifiWasUp = wifiUp;
    if (wifiUp) Serial.printf("[link] wifi up, ip %s, signal %d dBm\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    else        Serial.println("[link] wifi down");
  }

  if (!wifiUp) {
    // the esp32 retries by itself after a drop, but if the hotspot was off at boot it can give up.
    // so every WIFI_RETRY_MS i kick it again. disconnect() first clears the half-finished attempt
    if (now - lastWifiTryMs >= WIFI_RETRY_MS) {
      lastWifiTryMs = now;
      Serial.println("[link] still no wifi, trying again");
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
    return;   // no wifi = no point touching mqtt
  }

  if (mqtt.connected()) {
    // loop() does all of PubSubClient's housekeeping: reads incoming bytes, calls onMqttMessage()
    // when a full message arrived, and sends the keepalive ping. it returns right away if nothing's there.
    // without this call we'd never receive anything and the broker would think we died
    mqtt.loop();
    return;
  }

  // wifi is up but mqtt isn't: try to connect, but not more often than every MQTT_RETRY_MS.
  // lastMqttTryMs starts at 0, so the very first try happens as soon as wifi comes up
  if (lastMqttTryMs == 0 || now - lastMqttTryMs >= MQTT_RETRY_MS) {
    lastMqttTryMs = now;
    tryMqttConnect();
  }
}

// one connection attempt. this is the part that blocks for a moment (dns lookup + tls handshake + mqtt login)
static void tryMqttConnect() {
  Serial.printf("[link] connecting to %s:%d as %s...\n", MQTT_HOST, MQTT_PORT, MQTT_USER);
  unsigned long t0 = millis();

  // connect(id, user, password). returns true if the broker said yes.
  // under the hood: open tcp to port 8883 -> tls handshake (certificate check happens here)
  // -> send mqtt CONNECT with the username/password -> wait for CONNACK
  if (mqtt.connect(CLIENT_ID, MQTT_USER, MQTT_PASSWORD)) {
    Serial.printf("[link] mqtt connected (%lu ms)\n", millis() - t0);

    // subscribe to our command topic with qos 1: the broker keeps resending a command until
    // the bay acknowledges it, so a command can't get silently lost on the way down.
    // (side effect: a command could arrive twice. that's harmless here, the fsm ignores
    // UNLOCK when already UNLOCKED and so on)
    // m6: dock/+/cmd instead of dock/bay1/cmd. + = "any one level", so we also get dock/bay2/cmd
    // and can relay it over lora (see onMqttMessage)
    mqtt.subscribe("dock/+/cmd", 1);
    Serial.println("[link] subscribed to dock/+/cmd (bay1's own commands + the ones we relay over lora)");

    // anything sent while offline got dropped (see publishJson), so tell the server where we're at now.
    // reusing the STATUS debug command means the fsm builds the status like always and resets its heartbeat timer
    fsmCommand("STATUS", "");
  } else {
    // state() = why it failed. the useful ones:
    //   -2 = couldn't even open the connection (wrong host, no internet, OR the certificate check failed)
    //   -4 = timed out    4 = bad username/password    5 = not authorized (check the authentication/acl pages in the emqx console)
    Serial.printf("[link] mqtt connect failed, state %d (%lu ms), retrying in %lu s\n",
                  mqtt.state(), millis() - t0, MQTT_RETRY_MS / 1000);
  }
}

// ---------------- downlink (mqtt) ----------------
// PubSubClient calls this from inside mqtt.loop() when a message arrives.
// payload is NOT a normal c string: it's raw bytes with no '\0' at the end, that's why length is passed separately
static void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  // %.*s = print exactly `length` characters from this pointer (because there's no '\0' to stop at)
  Serial.printf("DOWN %s %.*s\n", topic, (int)length, (const char*)payload);

  // m6: whose command is it? the topic is "dock/<bay>/cmd", so the bay id sits between the 1st and 2nd '/'.
  // strchr(text, c) = pointer to the first c in text (or NULL). sscanf would work too, this is easier to read
  const char* idStart = strchr(topic, '/');                        // points at "/bay2/cmd"
  const char* idEnd   = idStart ? strchr(idStart + 1, '/') : NULL;  // points at "/cmd"
  if (!idStart || !idEnd) return;                                  // not a dock/<bay>/cmd topic, ignore it
  String bayId = String(idStart + 1).substring(0, idEnd - idStart - 1);   // "bay2"

  if (bayId != BAY_ID) {
    // not for us: copy the json into a normal '\0'-terminated string and hand it to the lora bridge.
    // (copy, because PubSubClient reuses the payload buffer as soon as we publish anything)
    char json[200];
    unsigned int n = length < sizeof(json) - 1 ? length : sizeof(json) - 1;   // cap it so it fits
    memcpy(json, payload, n);   // memcpy(to, from, how many bytes)
    json[n] = '\0';
    bridgeCommand(bayId.c_str(), json);
    return;
  }

  // parse the json. JsonDocument (arduinojson 7) grows as needed, our commands are tiny
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, (const byte*)payload, length);
  if (err) {
    // err.c_str() = a human-readable reason, like "InvalidInput"
    Serial.printf("[link] bad json in command (%s), ignored\n", err.c_str());
    return;
  }

  // doc["cmd"] | "" = "the value of cmd, or an empty string if it's missing / not text".
  // it means a weird message like {"foo":1} can't crash anything
  const char* cmd  = doc["cmd"]  | "";
  const char* text = doc["text"] | "";   // only MSG uses this

  // copy into String objects BEFORE calling the fsm. why: the fsm may publish a status right away
  // (e.g. UNLOCK -> enterState -> linkSendStatus), and PubSubClient reuses the same internal buffer
  // that `payload` points into. copying first means nothing gets overwritten under our feet
  String cmdStr(cmd);
  String textStr(text);
  cmdStr.toUpperCase();
  if (cmdStr.length() == 0) {
    Serial.println("[link] command json has no \"cmd\", ignored");
    return;
  }
  fsmCommand(cmdStr, textStr);   // exact same entry point as the serial commands
}

// ---------------- uplink ----------------
// same json as m3, but built into a char array first so it can be both printed and published.
// 128 bytes is plenty: the longest status is ~60 characters. (PubSubClient's own limit is 256 bytes per message)
void linkSendStatus(const char* state, bool occupied, float batteryV) {
  char json[128];
  snprintf(json, sizeof(json), "{\"state\":\"%s\",\"occupied\":%s,\"battery_v\":%.2f}",
           state, occupied ? "true" : "false", batteryV);
  publishJson(topicStatus, json);
}

void linkSendEvent(const char* event) {
  char json[64];
  snprintf(json, sizeof(json), "{\"event\":\"%s\"}", event);
  publishJson(topicEvent, json);
}

// m6: the lora bridge publishes bay2's packets through this (it doesn't own an mqtt client itself).
// same as publishJson below: prints the UP line, then publishes if connected, otherwise drops it
void linkPublish(const char* topic, const char* json) {
  publishJson(topic, json);
}

// prints the same "UP ..." line as m3 (so the serial monitor still shows everything),
// then publishes if we're connected. if we're not: dropped, like we decided. a lost status is replaced
// by the next heartbeat, a lost TAMPER is resent every 5 s by the fsm, a lost RETURN times out after 10 s
static void publishJson(const char* topic, const char* json) {
  Serial.printf("UP   %s %s", topic, json);
  if (mqtt.connected()) {
    // publish(topic, payload) = qos 0 (fire and forget) and not retained. PubSubClient can't publish at qos 1.
    // not retained on purpose: the server publishes the retained dock/<id>/state for the dashboard
    bool ok = mqtt.publish(topic, json);
    Serial.println(ok ? "" : "   (publish failed)");
  } else {
    Serial.println("   (offline, dropped)");
  }
}

// ---------------- serial input (same as m3) ----------------
// read characters without blocking, act when a full line arrived. see the m3 version for the details
static void pollSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      rxLine.trim();
      if (rxLine.length() > 0) {
        // split "MSG hello there" into cmd = "MSG" and arg = "hello there"
        int space = rxLine.indexOf(' ');
        String cmd = (space < 0) ? rxLine : rxLine.substring(0, space);
        String arg = (space < 0) ? "" : rxLine.substring(space + 1);
        cmd.toUpperCase();
        Serial.printf("DOWN serial %s %s\n", cmd.c_str(), arg.c_str());
        fsmCommand(cmd, arg);
      }
      rxLine = "";
    } else if (rxLine.length() < 100) {   // cap so junk can't eat the ram
      rxLine += c;
    }
  }
}

#endif  // IS_GATEWAY
