// link.h - how the bay talks to the server.
// m4 (bay1): link.cpp speaks mqtt over wifi + tls to our emqx serverless broker:
//   uplink   = publish on dock/bay1/status and dock/bay1/event (exactly the json we agreed on in the doc)
//   downlink = subscribed to dock/bay1/cmd, e.g. {"cmd":"UNLOCK"} or {"cmd":"MSG","text":"hi"}
//   the m3 serial commands still work alongside it (LOCK, UNLOCK, ALARM_ON, ALARM_OFF, MSG <text>, STATUS, IR)
// bay2 (no wifi) uses link_lora.cpp instead (talar), selected by IS_GATEWAY in config.h. same functions.
// the state machine never knows the difference
#pragma once
#include <Arduino.h>

void linkBegin();  // start joining wifi and set up tls + mqtt (returns right away, linkPoll finishes the job)
void linkPoll();   // call every loop: keeps wifi/mqtt alive, hands incoming commands (mqtt or serial) to the fsm
// `const char*` = a plain c string (pointer to the first character), like "LOCKED"
void linkSendStatus(const char* state, bool occupied, float batteryV);   // uplink on dock/<id>/status
void linkSendEvent(const char* event);                                   // uplink on dock/<id>/event
void linkPublish(const char* topic, const char* json);   // gateway only (m6): lets the lora bridge publish bay2's messages
