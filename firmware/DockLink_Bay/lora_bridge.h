// lora_bridge.h - m6: bay1 relays bay2's lora packets to mqtt and the server's commands back to bay2.
// gateway only (IS_GATEWAY 1 in config.h). the protocol is written down in LORA_PROTOCOL.md and the shared doc
#pragma once
#include <Arduino.h>

void bridgeBegin();   // call once in setup(), after linkBegin(): starts the lora radio
void bridgePoll();    // call every loop: receives packets, sends ACKs, (re)sends queued commands
// a command for another bay arrived on mqtt (dock/<bayId>/cmd). json = the payload, e.g. {"cmd":"UNLOCK"}.
// it gets queued and radioed over when the previous command is done
void bridgeCommand(const char* bayId, const char* json);
