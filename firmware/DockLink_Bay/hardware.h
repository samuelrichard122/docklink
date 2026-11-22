// hardware.h - one function per thing the bay can sense or do.
// the state machine only calls these, it never touches pins directly.
// that's what lets talar reuse the fsm on bay2 without caring how the parts are wired.
//
// a .h file only DECLARES the functions (name, inputs, output) so other files know they exist.
// the actual code is in hardware.cpp. any file that #includes this can call them
#pragma once
#include <Arduino.h>   // for String

void hwBegin();               // set up every part, scan both i2c buses, print what was found

// latch (servo)
void latchSet(bool closed);   // true = close the latch, false = open it
bool latchIsClosed();         // what i last told the servo (a hobby servo can't report its real position)

// button
bool buttonTakePress();       // true once per real press (then resets itself)

// ir sensor
int  irRead();                // averaged raw adc value 0-4095
bool vehiclePresent();        // irRead() compared against the threshold

// battery
float batteryVolts();         // battery voltage in volts (divider already undone)

// accelerometer / tamper
bool accelOk();               // false if the lsm303 didn't answer at boot (bay still runs, just no tamper)
void tamperReset();           // call when arming, so old shaking doesn't count
bool tamperDetected();        // call often; true once shaking has lasted TAMPER_HOLD_MS

// buzzer
void buzzerSet(bool on);

// oled: a small line on top, one big word, two small lines under it.
// `const String&` = pass the text by reference (no copy) and promise not to change it
void oledShow(const String& top, const String& big, const String& line3, const String& line4);
