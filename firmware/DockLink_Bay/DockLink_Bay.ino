// docklink bay firmware - check-in release (milestones 1-3)
// samuel richard (bay1, gateway) / talar mustafa (bay2, satellite) - soen422 f26
//
// what works in this release:
//   - every sensor + actuator (servo latch, button, ir, battery adc, buzzer, lsm303, oled)
//   - the full bay state machine from the proposal (AVAILABLE / LOCKED / UNLOCKED / ALARM)
//   - uplink/downlink in the exact format we agreed on, but over SERIAL for now:
//     i play the server by typing commands. m4 swaps link.cpp for mqtt, nothing else changes.
//
// files:
//   config.h     pins, bay id, every tunable number
//   hardware.*   pin-level code, one function per part
//   bay_fsm.*    the state machine (shared by both bays)
//   link.*       talking to the server (serial now, mqtt in m4, lora on bay2)
//
// libraries (library manager): PubSubClient, ArduinoJson, LoRa (by Sandeep Mistry), ESP32Servo, Adafruit SSD1306, Adafruit GFX,
//   Adafruit LSM303 Accel (+ Adafruit Unified Sensor and Adafruit BusIO, it asks for them)
// board: "TTGO LoRa32-OLED", upload speed 115200 (921600 failed in lab 3).
//   (not "Heltec WiFi LoRa 32(V2)": that setting assumes 8 mb of flash, my chip has 4 mb -> boot loop)
// serial monitor: 115200 baud, line ending "New Line"
//
// the arduino ide turns this .ino into normal c++ and compiles it together with every .cpp in the folder.
// arduino calls setup() once at power-on/reset, then calls loop() over and over forever

#include "soc/soc.h"           // low-level esp32 register names (needed for the brownout fix below)
#include "soc/rtc_cntl_reg.h"  // the address of the brownout detector's control register
#include "config.h"
#include "hardware.h"
#include "link.h"
#include "bay_fsm.h"
#if IS_GATEWAY
#include "lora_bridge.h"     // m6: bay1 relays bay2 over lora (gateway only)
#endif

// when each periodic job last ran (ms since boot). loop() compares these to millis() to know when to run again
static unsigned long lastTickMs = 0;
static unsigned long lastDrawMs = 0;

void setup() {
  // the brownout detector (safety circuit built into the ESP32 that keeps an eye on its supply voltage) resets the esp32 if its supply voltage dips. 
  // the servo draws a big current spike when it starts moving, which dips the voltage for a moment and caused random resets in lab 3.
  // WRITE_PERI_REG writes straight into a hardware register: 0 = detector off. done first, before the servo moves
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);

  // start the usb serial port at 115200 bits per second (the serial monitor must be set to the same speed)
  Serial.begin(115200);
  delay(500);   // the only delay() in the whole program, gives the serial monitor time to reconnect after reset
  Serial.println();
  // printf-style: %s gets replaced by BAY_ID. \n = new line
  Serial.printf("=== docklink %s, check-in release ===\n", BAY_ID);

  hwBegin();    // pins, both i2c buses, oled, accelerometer (hardware.cpp)
  linkBegin();  // start wifi + mqtt to the broker (link.cpp), doesn't wait for it
#if IS_GATEWAY
  bridgeBegin();  // m6: start the lora radio for bay2 (lora_bridge.cpp)
#endif
  fsmBegin();   // start in AVAILABLE and send the first status (bay_fsm.cpp)
}

// the loop is a tiny scheduler: commands are checked as fast as possible,
// the fsm ticks every 50 ms and the screen redraws every 250 ms.
// nothing here waits, so a slow part (like the oled redraw) can't make the bay miss a button press.
// "now - lastTickMs >= TICK_MS" is the standard millis() timer: has enough time passed since the last run?
// (it keeps working even when millis() wraps back to 0 after ~49 days, because it's unsigned subtraction)
void loop() {
  unsigned long now = millis();   // ms since the board started

  linkPoll();                     // wifi/mqtt upkeep + any command from mqtt or the serial monitor
#if IS_GATEWAY
  bridgePoll();                   // m6: lora packets from bay2 + commands waiting for it
#endif

  if (now - lastTickMs >= TICK_MS) {
    lastTickMs = now;
    fsmTick();                    // read sensors, decide state transitions
  }

  if (now - lastDrawMs >= DRAW_MS) {
    lastDrawMs = now;
    fsmDraw();                    // redraw the screen for the current state
  }
}
