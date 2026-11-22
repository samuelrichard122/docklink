// bay_fsm.h - the bay state machine from the proposal:
//   AVAILABLE -> (vehicle + button: RETURN, server says LOCK) -> LOCKED
//   LOCKED    -> (server UNLOCK after a valid trip code)      -> UNLOCKED
//   LOCKED    -> (shaking > 1 s, or server ALARM_ON)           -> ALARM
//   UNLOCKED  -> (vehicle removed)                             -> AVAILABLE
//   UNLOCKED  -> (not removed within 30 s)                     -> LOCKED
//   ALARM     -> (operator clears it: ALARM_OFF)               -> LOCKED
#pragma once
#include <Arduino.h>

// enum = a type whose only possible values are these names. under the hood they're just 0, 1, 2, 3,
// but the names make the code readable and the compiler stops me from using a made-up state
enum BayState { AVAILABLE, LOCKED, UNLOCKED, ALARM };

void fsmBegin();   // call once in setup(): start in AVAILABLE and send the first status
void fsmTick();    // call every TICK_MS: reads inputs, decides transitions
void fsmDraw();    // call every DRAW_MS: redraws the oled for the current state
void fsmCommand(const String& cmd, const String& arg);   // a downlink command arrived
const char* stateName(BayState s);   // AVAILABLE -> "AVAILABLE", for printing and the status json
