// bay_fsm.cpp - the bay's state machine.
// style from class: one tick function, a switch on the current state, and every timer done
// with millis() instead of delay(), so nothing ever blocks the radios or the button.
//
// the important design rule (distributed logic): the bay never DECIDES anything system-wide.
// it reports what it sees (RETURN, REMOVED, TAMPER...) and obeys commands (LOCK, UNLOCK...).
// e.g. pressing return doesn't lock the vehicle; it asks the server, and the server answers LOCK.
#include "bay_fsm.h"
#include "config.h"
#include "hardware.h"   // the sensor/actuator functions (latchSet, vehiclePresent, ...)
#include "link.h"       // linkSendStatus / linkSendEvent for uplink

// the current state. `static` at file level = only this file can see or change it
static BayState state = AVAILABLE;

// timestamps (ms since boot, from millis()) used as timers.
// a timer is "has (now - start) reached the limit yet?", checked every tick
static unsigned long stateEnteredMs   = 0;   // when we entered the current state (for the 30 s unlock window)
static unsigned long lastHeartbeatMs  = 0;   // when the last status was sent
static unsigned long absentSinceMs    = 0;   // when the vehicle first looked gone (UNLOCKED). 0 = not gone
static unsigned long lastTamperSentMs = 0;   // for repeating TAMPER in ALARM
static unsigned long lastBeepFlipMs   = 0;   // alarm beep rhythm
static unsigned long returnSentMs     = 0;   // when RETURN was sent (waiting for LOCK)
static unsigned long noticeUntilMs    = 0;   // show the local notice until this time
static unsigned long msgUntilMs       = 0;   // show the server MSG until this time

static bool   irDebug = false;          // "IR" command toggles live ir readings on serial
static unsigned long lastIrPrintMs = 0;
static bool   returnPending = false;   // sent RETURN, waiting for the server's LOCK
static bool   beepOn = false;          // is the buzzer currently in the "on" half of the alarm beep
static String notice;                  // e.g. "no vehicle detected" / "no reply, press again"
static String serverMsg;               // text from a MSG command

// cached readings so the oled and status use the same values the fsm decided on
static bool  lastPresent = false;
static float lastBattery = 0;

// turns the enum value into text. the json and the serial log need words, not 0/1/2/3
const char* stateName(BayState s) {
  switch (s) {
    case AVAILABLE: return "AVAILABLE";
    case LOCKED:    return "LOCKED";
    case UNLOCKED:  return "UNLOCKED";
    case ALARM:     return "ALARM";
  }
  return "?";   // can't happen, but the compiler wants every path to return something
}

// send the current state/occupied/battery as a status message (uplink)
static void sendStatus() {
  linkSendStatus(stateName(state), lastPresent, lastBattery);
  lastHeartbeatMs = millis();   // a status on a state change also counts as the heartbeat
}

// true when the current server message is a claim code, e.g. "CODE 4827" (see CLAIM_CODE_SHOW_MS)
static bool isClaimCode() {
  return serverMsg.startsWith("CODE ");
}

// show a short message on the bottom line of the oled for 2 s (fsmDraw checks noticeUntilMs)
static void showNotice(const String& text) {
  notice = text;
  noticeUntilMs = millis() + 2000;
}

// every state change goes through here, so the "entry actions" for each state live in one place.
// entry action = what has to happen once, the moment we arrive in a state (move the latch, buzzer, ...)
static void enterState(BayState next) {
  Serial.printf("[fsm] %s -> %s\n", stateName(state), stateName(next));
  // a claim code only means something while the vehicle sits locked in this dock: wipe it on the way out
  if (next != LOCKED && isClaimCode()) msgUntilMs = 0;
  state = next;
  stateEnteredMs = millis();   // restart the "time in this state" timer

  switch (next) {
    case AVAILABLE:
      latchSet(false);          // latch open, ready for the next vehicle
      buzzerSet(false);
      returnPending = false;
      break;
    case LOCKED:
      latchSet(true);           // latch closed
      buzzerSet(false);
      returnPending = false;
      tamperReset();            // arm the accelerometer fresh, ignore any shaking from the latch moving
      break;
    case UNLOCKED:
      latchSet(false);          // open for the rider, 30 s countdown starts now
      buzzerSet(false);
      absentSinceMs = 0;
      break;
    case ALARM:
      latchSet(true);           // stays locked during an alarm
      beepOn = true;            // start the beep pattern in the "on" half
      buzzerSet(true);
      lastBeepFlipMs = millis();
      lastTamperSentMs = millis();
      break;
  }
  sendStatus();   // tell the server our new state right away
}

// runs once from setup(). doesn't use enterState() because there's no "previous" state to log
void fsmBegin() {
  lastPresent = vehiclePresent();
  lastBattery = batteryVolts();
  state = AVAILABLE;
  latchSet(false);
  buzzerSet(false);
  stateEnteredMs = millis();
  Serial.println("[fsm] start in AVAILABLE");
  sendStatus();
}

// runs every TICK_MS (50 ms) from loop(). reads the inputs, then lets the current state decide what happens
void fsmTick() {
  unsigned long now = millis();

  // read inputs once per tick, at the top. every decision below uses the same snapshot
  lastPresent  = vehiclePresent(); //is vehicle present rn?
  lastBattery  = batteryVolts(); //whats the battery voltage rn?
  bool pressed = buttonTakePress();   // did we get a button press since last tick? If so, clear it too
  if (pressed) {
    // debug line so i can see every press, even when it doesn't cause a transition
    Serial.printf("[fsm] button pressed in %s (vehicle %s, ir=%d)\n",
                  stateName(state), lastPresent ? "detected" : "NOT detected", irRead());
  }

  // only the case for the current state runs. `break` ends the case so it doesn't fall into the next one
  switch (state) {
    case AVAILABLE:
      if (pressed) {
        if (lastPresent) {
          // vehicle parked + button = rider wants to return it. ask the server
          linkSendEvent("RETURN");
          returnPending = true;
          returnSentMs = now;
        } else {
          showNotice("no vehicle detected");   // nothing parked, don't bother the server
        }
      }
      // if the server never answers, stop showing "returning..." so the rider can try again
      if (returnPending && now - returnSentMs >= RETURN_REPLY_MS) {
        returnPending = false;
        showNotice("no reply, press again");
      }
      break;

    case LOCKED:
      // tamperDetected() reads the accelerometer and only returns true once shaking has lasted 1 s. **IT ONLY CHECKS WHEN WERE IN THIS PART OF THE LOOP!**
      if (tamperDetected()) {
        Serial.println("[fsm] tamper detected!");
        linkSendEvent("TAMPER");
        enterState(ALARM);
      }
      break;

    case UNLOCKED:
      // "removed" only counts once the ir has said "gone" for a whole second
      if (!lastPresent) {
        if (absentSinceMs == 0) absentSinceMs = now;   // first tick it looks gone: start the 1 s timer
        if (now - absentSinceMs >= REMOVED_CONFIRM_MS) {
          linkSendEvent("REMOVED");   // the server starts the trip when it sees this
          enterState(AVAILABLE);
          break;   // leave the switch now, so the timeout check below doesn't also run
        }
      } else {
        absentSinceMs = 0;            // it came back / was just noise, restart the 1 s check
      }
      // rider never took it -> lock again so it isn't left open
      if (now - stateEnteredMs >= UNLOCK_WINDOW_MS) {
        linkSendEvent("RELOCK_TIMEOUT");
        enterState(LOCKED);
      }
      break;

    case ALARM:
      // beep on/off rhythm without delay(): every ALARM_BEEP_MS, flip the buzzer to the opposite state
      if (now - lastBeepFlipMs >= ALARM_BEEP_MS) {
        lastBeepFlipMs = now;
        beepOn = !beepOn;   // ! = not, so true becomes false and false becomes true
        buzzerSet(beepOn);
      }
      // keep shouting until someone clears it (in case a message got lost)
      if (now - lastTamperSentMs >= TAMPER_REPEAT_MS) {
        lastTamperSentMs = now;
        linkSendEvent("TAMPER");
      }
      break;
  }

  // debug: live ir readings twice a second while "IR" mode is on (for calibrating the threshold)
  if (irDebug && now - lastIrPrintMs >= 500) {
    lastIrPrintMs = now;
    Serial.printf("[ir] raw=%d  vehicle=%s  (threshold %d)\n",
                  irRead(), lastPresent ? "YES" : "no", IR_THRESHOLD);
  }

  // heartbeat in every state, so the server can tell the bay is alive (offline after 60 s)
  if (now - lastHeartbeatMs >= HEARTBEAT_MS) {
    sendStatus();
  }
}

// downlink commands, called by linkPoll() when a full command arrives.
// each one is only valid from certain states; anything else is ignored and logged.
// String == "text" compares the contents (it's a String method, unlike comparing two c strings)
void fsmCommand(const String& cmd, const String& arg) {
  if (cmd == "LOCK") {
    // server's answer to RETURN (from AVAILABLE), or a remote relock (from UNLOCKED)
    if (state == AVAILABLE || state == UNLOCKED) enterState(LOCKED);
    else Serial.printf("[fsm] LOCK ignored in %s\n", stateName(state));
  } else if (cmd == "UNLOCK") {
    // server checked the trip code and said yes
    if (state == LOCKED) enterState(UNLOCKED);
    else Serial.printf("[fsm] UNLOCK ignored in %s\n", stateName(state));
  } else if (cmd == "ALARM_ON") {
    // server escalating on its own (e.g. operator or theft rule)
    if (state == LOCKED) enterState(ALARM);
    else Serial.printf("[fsm] ALARM_ON ignored in %s\n", stateName(state));
  } else if (cmd == "ALARM_OFF") {
    // operator cleared the alarm on the dashboard
    if (state == ALARM) enterState(LOCKED);
    else Serial.printf("[fsm] ALARM_OFF ignored in %s\n", stateName(state));
  } else if (cmd == "MSG") {
    // substring(0, 21) = the first 21 characters, because one oled line fits 21 at text size 1
    serverMsg = arg.substring(0, 21);
    // a claim code ("CODE 4827") stays up long enough to type it into the app; any other message 5 s.
    // the next MSG replaces it (the server sends "parked: <name>" once the code is claimed)
    msgUntilMs = millis() + (isClaimCode() ? CLAIM_CODE_SHOW_MS : MSG_SHOW_MS);
  } else if (cmd == "IR") {
    irDebug = !irDebug;                 // debug: type IR to start/stop live ir readings
    Serial.printf("[fsm] ir debug %s\n", irDebug ? "ON" : "OFF");
  } else if (cmd == "STATUS") {
    sendStatus();                       // debug: force a status message now
  } else {
    Serial.printf("[fsm] unknown command: %s\n", cmd.c_str());
  }
}

// runs every DRAW_MS (250 ms) from loop(). builds the 4 lines of text for the current state, then hands
// them to oledShow() in hardware.cpp, which does the actual drawing
void fsmDraw() {
  unsigned long now = millis();

  // top line: bay id + battery (with a warning if low).
  // String(lastBattery, 2) turns the float into text with 2 decimals, and + joins Strings together
  String top = String(BAY_ID) + "   " + String(lastBattery, 2) + "V";
  if (lastBattery < LOW_BATTERY_V) top += " LOW";

  String big, line3;
  switch (state) {
    case AVAILABLE:
      big = "FREE";
      if (returnPending)    line3 = "returning...";
      else if (lastPresent) line3 = "press button to return";
      else                  line3 = "park here";
      break;
    case LOCKED:
      if (isClaimCode() && now < msgUntilMs) {
        // claim code from the server: big digits so the rider can read them and type them into the app
        big = serverMsg.substring(5);   // "CODE 4827" -> "4827"
        line3 = "enter code in app";
      } else {
        big = "OCCUPIED";
        line3 = accelOk() ? "locked, tamper armed" : "locked (no accel!)";
      }
      break;
    case UNLOCKED: {   // the { } give `left` its own scope, c++ doesn't allow declaring a variable straight in a case
      // seconds left = (window - time spent in this state) / 1000. cast to signed long so it can go negative
      long left = ((long)UNLOCK_WINDOW_MS - (long)(now - stateEnteredMs)) / 1000;
      if (left < 0) left = 0;
      big = "UNLOCKED";
      line3 = "take it: " + String(left) + " s";
      break;
    }
    case ALARM:
      big = "ALARM!";
      line3 = "tamper reported";
      break;
  }

  // bottom line: server message wins, then a local notice, otherwise empty
  String line4 = "";
  if (now < msgUntilMs && !isClaimCode()) line4 = serverMsg;   // a claim code is already drawn big above
  else if (now < noticeUntilMs) line4 = notice;

  oledShow(top, big, line3, line4);
}
