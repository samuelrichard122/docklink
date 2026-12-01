// config.h - everything i might want to change lives here
// talar: this is the only file you should need to edit for bay2 (BAY_ID, IS_GATEWAY 0, SERVO_PIN + calibration numbers)
//
// #pragma once = only include this file once per .cpp, even if several headers include it
// (otherwise the compiler would see every constant twice and complain)
#pragma once
#include <Arduino.h>   // brings in the arduino basics (types like uint8_t, String, pin functions)

// which board this build is for: 1 = bay1 (samuel, gateway), 2 = bay2 (talar, satellite).
// this is the one line to change before uploading: everything bay-specific below follows from it
#ifndef BAY_NUMBER   // (lets a build tool pass -DBAY_NUMBER=2 too)
#define BAY_NUMBER 1
#endif

#if BAY_NUMBER == 2
#define BAY_ID "bay2"
#define IS_GATEWAY 0   // lora only: link_lora.cpp is compiled, link.cpp + lora_bridge.cpp compile to nothing
#else
// which bay this board is. bay1 = gateway (me), bay2 = satellite (talar).
// #define = a text replacement done before compiling: everywhere the code says BAY_ID, it becomes "bay1"
#define BAY_ID "bay1"

// m6: is this bay the gateway? 1 = bay1 (wifi + mqtt + relays bay2 over lora). 0 = bay2 (lora only).
// it picks which files get compiled: link.cpp + lora_bridge.cpp for the gateway, link_lora.cpp for bay2
#define IS_GATEWAY 1
#endif

// ---------------- pins (matches the pin map in our shared doc) ----------------
// my board is a ttgo lora32 V1.3 (says "LORA V1.3 20190614" on the back), not the v1 i planned for (screen on 21/22).
// `const int` = a named number the code can't change. using names means changing a pin is a one-line edit
#if BAY_NUMBER == 2
const int SERVO_PIN   = 13;  // bay2: 33 is the lora chip's DIO1 on these boards, so 13 (see the shared doc)
#else
const int SERVO_PIN   = 12;  // bay1 only: same pin as lab 3 so i never rewire. 12 is a boot pin, if uploads/boots fail unplug the servo signal first. bay2 uses 33, BUT on a V1.3 board 33 is the lora chip's DIO1 -> bay2 should use 13 if it's also a V1.3
#endif
const int BUTTON_PIN  = 23;  // return button, uses the esp32 internal pull-down (no resistor needed). fine on my V1.3 (its lora reset is 14). on a T3 V1.6 board 23 IS the lora reset -> move the button off 23 there
const int IR_PIN      = 34;  // adc1, input only. adc1 keeps working with wifi on, adc2 doesn't (the wifi radio uses adc2)
const int BATTERY_PIN = 35;  // adc1, middle of the 10k/10k voltage divider. (the V1.3 also has its own divider on 35 for the battery connector)
const int BUZZER_PIN  = 25;

// two separate i2c buses, so nothing on the breadboard has to move:
//   bus 0 (Wire)  = the oled, soldered to sda 21 / scl 22 on my board (found with the OLED_Debug sweep)
//   bus 1 (Wire1) = the lsm303 on the breadboard, sda 4 / scl 15
// nothing else may be plugged into 21 or 22 (the lab 3 red led on 21 kills the screen!)
#if BAY_NUMBER == 2
// bay2 is an older TTGO LoRa32 V1.0: its oled is soldered to sda 4 / scl 15 and needs its reset pin (16)
// pulled high (hardware.cpp does that when OLED_RST_PIN is defined). this board has no pin 22 on its header,
// so the lsm303 shares the oled's bus on 4/15 instead (different addresses: oled 0x3C, lsm303 0x19/0x1E).
// ACCEL_ON_OLED_BUS tells hardware.cpp to use Wire for both instead of starting Wire1
const int OLED_SDA_PIN  = 4;
const int OLED_SCL_PIN  = 15;
#define OLED_RST_PIN 16
#define ACCEL_ON_OLED_BUS 1
const int ACCEL_SDA_PIN = 4;
const int ACCEL_SCL_PIN = 15;
#else
const int OLED_SDA_PIN  = 21;
const int OLED_SCL_PIN  = 22;
const int ACCEL_SDA_PIN = 4;
const int ACCEL_SCL_PIN = 15;
#endif
// uint8_t = an 8-bit unsigned number (0-255). i2c addresses are 7 bits, so they fit.
// 0x3C is hex for 60, the address almost every ssd1306 oled ships with
const uint8_t OLED_I2C_ADDR = 0x3C;

// ---------------- hardware tuning ----------------
const int LATCH_OPEN_ANGLE   = 0;    // servo angle in degrees. tune both to the physical latch
const int LATCH_CLOSED_ANGLE = 90;

#if BAY_NUMBER == 2
const int IR_THRESHOLD = 1500;       // bay2's sensor: ~130-260 with nothing in front, 2200-3300 close (talar's calibration)
#define IR_CLOSER_IS_HIGHER 1        // bay2's sensor reads HIGHER when something is closer
#else
const int IR_THRESHOLD = 1100;       // raw adc value (0-4095) where "vehicle" starts. check it with the IR serial command
#define IR_CLOSER_IS_HIGHER 0        // 0 = a reading BELOW the threshold means "vehicle", 1 = ABOVE means "vehicle".
                                     // #define (not const) because the code picks a branch with #if before compiling
#endif
const int IR_SAMPLES   = 10;         // readings averaged per measurement because the sensor is noisy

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
const unsigned long CLAIM_CODE_SHOW_MS = 120000; // a claim code ("CODE 4827", sent by the server after a RETURN) stays up
                                                 // this long, big, so the rider can type it into the app. it goes away
                                                 // sooner when the server sends the next MSG or the dock leaves LOCKED
const unsigned long DEBOUNCE_MS       = 200;     // ignore extra button edges within 200 ms of a press

// ---------------- network (m4, bay1 only) ----------------
// the passwords and the broker address are NOT here, they're in secrets.h (never shared)
const int MQTT_PORT = 8883;                      // mqtt over tls. 1883 would be plain text, emqx serverless doesn't even offer it
const unsigned long WIFI_RETRY_MS = 15000;       // no wifi for this long -> kick the radio and try joining again
const unsigned long MQTT_RETRY_MS = 5000;        // wifi up but broker not connected -> one connect attempt this often
const int TLS_TIMEOUT_S = 5;                     // SECONDS (not ms!): longest one connect attempt can freeze the bay

// ---------------- lora (m6) ----------------
// pins of the sx1276 lora chip, soldered on the board (from lilygo's pin table for the LoRa32 V1.3).
// a T3 V1.6 board is the same except LORA_RST_PIN = 23
const int LORA_SCK_PIN  = 5;
const int LORA_MISO_PIN = 19;
const int LORA_MOSI_PIN = 27;
const int LORA_CS_PIN   = 18;
const int LORA_RST_PIN  = 14;   // don't connect anything else to 14 (it's on the header but the lora chip uses it)
const int LORA_DIO0_PIN = 26;   // the chip raises this when a packet arrived / finished sending

// radio settings. BOTH bays must use exactly these, or they can't hear each other at all (see the shared doc)
const long LORA_FREQ_HZ    = 915E6;   // 915 MHz, the lora band allowed in canada/us
const int  LORA_SF         = 7;       // spreading factor: 7 = fastest (~0.1 s per packet), shortest range. plenty for one room
const long LORA_BW_HZ      = 125E3;   // bandwidth 125 kHz
const int  LORA_CR         = 5;       // coding rate 4/5 (extra error-correction bits)
const int  LORA_SYNC_WORD  = 0x12;    // "private network". lorawan uses 0x34, so we never mix with ttn traffic
const int  LORA_TX_POWER   = 17;      // dBm

// reliable delivery (same numbers on both sides)
const unsigned long LORA_ACK_TIMEOUT_MS = 1000;   // wait this long for an ACK...
const int LORA_RETRIES = 3;                       // ...then resend, up to 3 more times (4 sends max), then give up
const int LORA_QUEUE_LEN = 4;                     // gateway: commands waiting for bay2 (the server sends LOCK + MSG back to back)

// extra wait added to each ACK timeout, random between 0 and this. if both radios happen to be on the same
// 1 s retry rhythm, their resends would keep landing on top of each other forever. a bit of randomness breaks that
const unsigned long LORA_RETRY_JITTER_MS = 200;

// duplicate filter: the same seq again only counts as a duplicate if it shows up within this long.
// a real duplicate (our ACK got lost, they resent) always comes within ~4 s (4 sends, ~1 s apart).
// later than that it's a NEW packet that happens to reuse the number, e.g. the other board rebooted and its
// counter started over at 0 (that's what ate a LOCK on nov 24: bay1 was reflashed, bay2 wasn't)
const unsigned long LORA_DUP_WINDOW_MS = 10000;

// bay2: never start a packet less than this long after our previous one (ACKs excepted, they go right away).
// after the gateway receives a packet its radio stops listening until its loop() calls parsePacket() again
// (it's reading the packet, printing, doing mqtt...). a packet that starts in that gap is lost completely.
// that's what ate bay2's LOCKED status on nov 24: sent ~ms after its ACK, the gateway never heard it,
// and the dashboard waited ~30 s for the next heartbeat. 200 ms is plenty for the gateway to be listening again
const unsigned long LORA_MIN_TX_GAP_MS = 200;

// gateway: after bay2 ACKs a command, stay quiet this long before sending the next queued one,
// so bay2's new status (which now starts ~200 ms after its ACK and takes ~0.12 s on air at SF7) gets the air.
// was 300 ms, too tight once bay2 waits LORA_MIN_TX_GAP_MS before that status
const unsigned long LORA_GAP_AFTER_ACK_MS = 500;

// the button and the lora reset can't share a pin (they do on a T3 V1.6 if nobody moves the button).
// static_assert = the compiler checks this and refuses to build with this message if it's false
static_assert(BUTTON_PIN != LORA_RST_PIN, "BUTTON_PIN is the lora chip's reset pin on this board, move the button");
