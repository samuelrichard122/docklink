// config.h - everything i might want to change lives here
// talar: this is the only file you should need to edit for bay2 (BAY_ID + calibration numbers)
//
// #pragma once = only include this file once per .cpp, even if several headers include it
// (otherwise the compiler would see every constant twice and complain)
#pragma once
#include <Arduino.h>   // brings in the arduino basics (types like uint8_t, String, pin functions)

// which bay this board is. bay1 = gateway (me), bay2 = satellite (talar).
// #define = a text replacement done before compiling: everywhere the code says BAY_ID, it becomes "bay1"
#define BAY_ID "bay1"

// ---------------- pins (matches the pin map in our shared doc) ----------------
// my boards turned out to be a newer ttgo lora32 revision than the v1 i planned for (the screen is on 21/22).
// `const int` = a named number the code can't change. using names means changing a pin is a one-line edit
const int SERVO_PIN   = 12;  // bay1 only: same pin as lab 3 so i never rewire. 12 is a boot pin, if uploads/boots fail unplug the servo signal first. bay2 uses 33
const int BUTTON_PIN  = 23;  // return button, uses the esp32 internal pull-down (no resistor needed). on some board revisions 23 is the lora chip's reset -> check before m6
const int IR_PIN      = 34;  // adc1, input only. adc1 keeps working with wifi on, adc2 doesn't (the wifi radio uses adc2)
const int BATTERY_PIN = 35;  // adc1, middle of the 10k/10k voltage divider
const int BUZZER_PIN  = 25;

// two separate i2c buses, so nothing on the breadboard has to move:
//   bus 0 (Wire)  = the oled, soldered to sda 21 / scl 22 on my board (found with the OLED_Debug sweep)
//   bus 1 (Wire1) = the lsm303 on the breadboard, sda 4 / scl 15
// nothing else may be plugged into 21 or 22 (the lab 3 red led on 21 kills the screen!)
const int OLED_SDA_PIN  = 21;
const int OLED_SCL_PIN  = 22;
const int ACCEL_SDA_PIN = 4;
const int ACCEL_SCL_PIN = 15;
// uint8_t = an 8-bit unsigned number (0-255). i2c addresses are 7 bits, so they fit.
// 0x3C is hex for 60, the address almost every ssd1306 oled ships with
const uint8_t OLED_I2C_ADDR = 0x3C;

// ---------------- hardware tuning ----------------
const int LATCH_OPEN_ANGLE   = 0;    // servo angle in degrees. tune both to the physical latch
const int LATCH_CLOSED_ANGLE = 90;

const int IR_THRESHOLD = 1100;       // raw adc value (0-4095) where "vehicle" starts. check it with the IR serial command
const int IR_SAMPLES   = 10;         // readings averaged per measurement because the sensor is noisy
#define IR_CLOSER_IS_HIGHER 0        // 0 = a reading BELOW the threshold means "vehicle", 1 = ABOVE means "vehicle".
                                     // #define (not const) because the code picks a branch with #if before compiling

#define BUZZER_IS_PASSIVE 0          // 0 = active buzzer (beeps on its own, mine), 1 = passive (needs a pwm tone)

const float DIVIDER_RATIO = 2.0;     // 10k/10k halves the battery voltage, so x2 to get it back
const float LOW_BATTERY_V = 3.4;     // just for the oled warning, the server makes the real decision

// tamper = the acceleration magnitude is more than this far from gravity (9.81 m/s^2)...
const float TAMPER_DEVIATION = 3.0;  // m/s^2. lower = more sensitive
// ...continuously for this long. a single bump doesn't count, shaking does
const unsigned long TAMPER_HOLD_MS = 1000;
// shaking passes through ~1 g between swings, so a short "calm" gap doesn't reset the timer
const unsigned long TAMPER_GAP_MS  = 300;

// ---------------- timing (all from the proposal) ----------------
// `unsigned long` because millis() returns an unsigned long, and mixing types in the timer math causes bugs
const unsigned long TICK_MS           = 50;      // state machine runs every 50 ms
const unsigned long DRAW_MS           = 250;     // oled redraw rate
const unsigned long HEARTBEAT_MS      = 30000;   // status every 30 s
const unsigned long UNLOCK_WINDOW_MS  = 30000;   // rider has 30 s to take the vehicle
const unsigned long REMOVED_CONFIRM_MS = 1000;   // vehicle must be gone for 1 s (ignores ir noise)
const unsigned long TAMPER_REPEAT_MS  = 5000;    // resend TAMPER every 5 s until the alarm is cleared
const unsigned long ALARM_BEEP_MS     = 300;     // alarm beep on/off rhythm
const unsigned long RETURN_REPLY_MS   = 10000;   // give up waiting for the server's LOCK after 10 s
const unsigned long MSG_SHOW_MS       = 5000;    // how long a MSG from the server stays on the oled
const unsigned long DEBOUNCE_MS       = 200;     // ignore extra button edges within 200 ms of a press

// ---------------- network (m4, bay1 only) ----------------
// the passwords and the broker address are NOT here, they're in secrets.h (never shared)
const int MQTT_PORT = 8883;                      // mqtt over tls. 1883 would be plain text, emqx serverless doesn't even offer it
const unsigned long WIFI_RETRY_MS = 15000;       // no wifi for this long -> kick the radio and try joining again
const unsigned long MQTT_RETRY_MS = 5000;        // wifi up but broker not connected -> one connect attempt this often
const int TLS_TIMEOUT_S = 5;                     // SECONDS (not ms!): longest one connect attempt can freeze the bay
