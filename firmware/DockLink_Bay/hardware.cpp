// hardware.cpp - the actual pin-level code for every part.
// everything that touches a pin or a library lives here, so the state machine never has to.
#include "hardware.h"
#include "config.h"
#include <Wire.h>                    // arduino's i2c library. gives me Wire (i2c controller 0) and Wire1 (controller 1)
#include <Adafruit_GFX.h>            // generic drawing library: text, lines, fonts. the ssd1306 library builds on it
#include <Adafruit_SSD1306.h>        // driver for the oled's controller chip (ssd1306): sends pixels to the screen over i2c
#include <Adafruit_LSM303_Accel.h>   // driver for the lsm303dlhc accelerometer: reads x/y/z acceleration over i2c
#include <ESP32Servo.h>              // servo control for the esp32 (the normal arduino Servo library doesn't work on it).
                                     // also gives me ESP32PWM, used for a passive buzzer

// ---------------- objects ----------------
// these are created once, before setup() runs. creating them doesn't touch the hardware yet,
// that only happens when i call .attach() / .begin() in hwBegin()
static Servo latch;
// 128x64 pixel screen, talking over the Wire bus. -1 = no reset pin to drive (the library skips the reset pulse)
static Adafruit_SSD1306 oled(128, 64, &Wire, -1);
// the number is just an id the adafruit "unified sensor" system attaches to readings. any number works
static Adafruit_LSM303_Accel_Unified accel(54321);
#if BUZZER_IS_PASSIVE
// ESP32PWM is a pwm channel helper from the servo library. using it (instead of ledcAttach directly)
// means the servo and the buzzer get handed different hardware timers and don't interfere
static ESP32PWM buzzerPwm;
#endif

static bool latchClosed = false;   // what i last told the servo to do (the servo can't report its position back)
static bool haveAccel = false;     // did the lsm303 answer at boot? if not, tamper detection is skipped
static bool haveOled = false;      // did the screen answer at boot? if not, drawing is skipped

// ---------------- button interrupt ----------------
// volatile = the isr changes these behind loop()'s back, so the compiler must always re-read them from memory
// instead of keeping a stale copy in a cpu register
static volatile bool buttonFlag = false;
static volatile unsigned long lastPressMs = 0;

// runs the instant pin 23 goes low -> high (attachInterrupt below sets that up).
// IRAM_ATTR = store this function in the esp32's internal ram instead of flash. flash can be busy
// (e.g. wifi writing to it) and an interrupt that can't load its code from flash crashes the board.
// isr rule: do almost nothing. i just raise a flag and the state machine handles it on its next tick
static void IRAM_ATTR onButton() {
  unsigned long now = millis();   // ms since boot. safe to call in an isr on the esp32
  // debounce: a mechanical button "bounces", so one press looks like several quick low/high flips.
  // i only accept an edge if the last accepted one was more than DEBOUNCE_MS ago
  if (now - lastPressMs > DEBOUNCE_MS) {
    lastPressMs = now;
    buttonFlag = true;
  }
}

// ---------------- i2c helpers ----------------
// true if a device answers at this address on the given bus.
// beginTransmission(addr) starts a message to that address, endTransmission() actually sends it
// and returns 0 if a device acknowledged (pulled the line low to say "i'm here"), non-zero if nobody did.
// i send zero data bytes, so this is just a "ping"
static bool i2cPresent(TwoWire& bus, uint8_t addr) {
  bus.beginTransmission(addr);
  return bus.endTransmission() == 0;
}

// pings every possible 7-bit address (1-126) and prints who answers.
// if something's missing here it's a wiring problem, not a code problem
static void i2cScan(TwoWire& bus, const char* name) {
  Serial.printf("[hw] i2c scan %s:", name);
  int found = 0;
  for (uint8_t addr = 1; addr < 127; addr++) {
    if (i2cPresent(bus, addr)) {
      Serial.printf(" 0x%02X", addr);   // print it as hex, like datasheets list i2c addresses
      found++;
    }
  }
  Serial.println(found ? "" : " nothing found! check sda/scl/power");
}

// ---------------- setup ----------------
void hwBegin() {
  // button: INPUT_PULLDOWN makes the pin an input AND turns on the esp32's internal pull-down resistor (~45k).
  // that holds the pin at 0 V until the button connects it to 3.3 V, so i don't need an external 10k.
  // (an external 10k pull-down as well would be fine, they just work together)
  pinMode(BUTTON_PIN, INPUT_PULLDOWN);
  // digitalPinToInterrupt turns a pin number into its interrupt number (on the esp32 they're the same).
  // attachInterrupt tells the chip: whenever this pin goes from LOW to HIGH (RISING), pause whatever
  // is running and call onButton() right away
  attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), onButton, RISING);

  // buzzer. there are two kinds, and config.h says which one i have.
  // #if is decided BEFORE compiling: only one of these two branches ends up in the program
#if BUZZER_IS_PASSIVE
  // passive buzzer: no oscillator inside, steady voltage just clicks it once. i have to make the tone myself
  // by switching the pin on/off very fast (pwm). attachPin sets up a pwm channel on the pin at 2000 hz
  // (= a 2 khz tone) with 10-bit duty resolution (1024 steps between fully off and fully on)
  buzzerPwm.attachPin(BUZZER_PIN, 2000, 10);
  buzzerPwm.writeScaled(0.0);   // duty cycle as a fraction: 0.0 = pin always off = silent
#else
  // active buzzer (mine): has its own oscillator, beeps by itself whenever it gets voltage.
  // so it's just a normal digital output: HIGH = beep, LOW = quiet. start LOW so it's silent at boot
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
#endif

  // adc (analog-to-digital converter, the thing behind analogRead): on its own it can only measure about 0-1.1 V.
  // attenuation is an adjustable divider inside the chip that shrinks the input voltage before measuring it.
  // 11 db = the widest range, about 0-3.1 V, which covers the ir sensor's output (up to ~3 V) and the halved
  // battery voltage (up to ~2.1 V). it's already the default, i'm setting it so the assumption is visible.
  // applies to every analog pin
  analogSetAttenuation(ADC_11db);

  // servo. a hobby servo expects one pulse every 20 ms (= 50 hz), and the pulse WIDTH sets the angle.
  // setPeriodHertz(50) sets that 20 ms frame. attach(pin, 500, 2400) grabs a pwm channel for the pin and tells
  // the library my servo's range: a 500 us pulse = 0 degrees, 2400 us = 180 degrees.
  // after this, latch.write(angle) converts the angle into the right pulse width for me
  latch.setPeriodHertz(50);
  latch.attach(SERVO_PIN, 500, 2400);

  // --- the more complex stuff --  
  // the oled and the accelerometer aren't simple on/off parts like the buzzer. they're little chips that
  // exchange messages of many bits (bytes), sent one bit at a time, in both directions with the esp32.
  // they only speak i2c: a protocol that uses 2 wires (sda = data, scl = clock) and puts an address on every
  // message. Wire / Wire1 are the esp32's two i2c controllers and handle that protocol for me, and the adafruit
  // libraries handle what the bytes mean for each chip (pixels, x/y/z readings, setup commands).
  // i2c is designed so several chips can share the same 2 wires (addresses + pull-up resistors), so an i2c
  // connection is called a bus, even here where each bus only has one device on it.

  // i2c bus 0 (Wire): the oled, soldered to 21/22 on my board.
  // Wire.begin(sda, scl) sets those two pins up as the i2c data and clock lines.
  // setClock(400000) = 400 khz "fast mode" (default is 100 khz). a full screen redraw is ~1 kb, so faster helps
#ifdef OLED_RST_PIN
  // bay2's V1.0 board: the oled's reset line is wired to a gpio and the screen stays dark until it goes high.
  // a short low pulse then high = a clean reset (same as the reset pin of any ssd1306 module)
  pinMode(OLED_RST_PIN, OUTPUT);
  digitalWrite(OLED_RST_PIN, LOW);
  delay(20);
  digitalWrite(OLED_RST_PIN, HIGH);
  delay(20);
#endif
  Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN);
  Wire.setClock(400000);
  i2cScan(Wire, "oled bus (OLED_SDA/SCL pins), expect 0x3C");

  // i2c bus 1 (Wire1): the lsm303 on 4/15. the esp32 has two separate i2c controllers,
  // so the screen and the accelerometer each get their own bus and their own pins
#ifdef ACCEL_ON_OLED_BUS
  // bay2: the lsm303 sits on the oled's bus (one bus, two addresses), so Wire1 isn't used
  Serial.println("[hw] lsm303 shares the oled bus (the scan above should also list 0x19 0x1E)");
#else
  Wire1.begin(ACCEL_SDA_PIN, ACCEL_SCL_PIN);
  Wire1.setClock(400000);
  i2cScan(Wire1, "accel bus (ACCEL_SDA/SCL pins), expect 0x19 0x1E");
#endif

  // oled. begin() allocates the 1 kb pixel buffer in ram and sends the ssd1306 its startup commands.
  //   SSD1306_SWITCHCAPVCC = the screen makes its own high voltage from 3.3 V (standard for these modules)
  //   true  = do the reset step (skipped anyway since i passed -1 as the reset pin)
  //   false = don't call Wire.begin() again, i already started it on the right pins (it would default to 21/22,
  //           which happens to be fine here, but this keeps it explicit)
  // begin() can return true even when no screen answered, so i also ping it with i2cPresent to be sure
  haveOled = oled.begin(SSD1306_SWITCHCAPVCC, OLED_I2C_ADDR, true, false) && i2cPresent(Wire, OLED_I2C_ADDR);
  Serial.println(haveOled ? "[hw] oled ok" : "[hw] oled NOT found");
  if (haveOled) {
    oled.clearDisplay();               // blank the buffer in ram (the adafruit splash logo is in it at start)
    oled.setTextColor(SSD1306_WHITE);  // text is drawn as lit pixels (it's a one-colour screen)
    oled.display();                    // send the buffer to the screen, so it's blank right away
  }

  // accelerometer. begin(address, bus) checks the chip answers at 0x19 on Wire1, then configures it
  // (turns it on, sets the sample rate and range). returns false if it doesn't answer.
  // if it's missing the bay still works, it just can't detect tamper
#ifdef ACCEL_ON_OLED_BUS
  haveAccel = accel.begin(LSM303_ADDRESS_ACCEL, &Wire);
#else
  haveAccel = accel.begin(LSM303_ADDRESS_ACCEL, &Wire1);
#endif
  Serial.println(haveAccel ? "[hw] lsm303 accel ok" : "[hw] lsm303 accel NOT found (tamper disabled)");
}

// ---------------- latch ----------------
void latchSet(bool closed) {
  latchClosed = closed;
  // write(angle) converts the angle into a pulse width (500-2400 us, set in attach) and keeps sending it every 20 ms.
  // the servo then moves there by itself; this call returns immediately, it doesn't wait for the movement
  latch.write(closed ? LATCH_CLOSED_ANGLE : LATCH_OPEN_ANGLE);
}

bool latchIsClosed() { return latchClosed; }

// ---------------- button ----------------
// called by the state machine every tick. returns true once per press, then clears the flag
bool buttonTakePress() {
  if (!buttonFlag) return false;
  buttonFlag = false;   // "take" it, so one press is handled once
  return true;
}

// ---------------- ir ----------------
int irRead() {
  long sum = 0;
  // analogRead returns 0-4095 (12-bit) for 0 V up to the attenuation range (~3.1 V).
  // the sharp sensor's output is noisy, so i take IR_SAMPLES readings and average them
  for (int i = 0; i < IR_SAMPLES; i++) sum += analogRead(IR_PIN);
  return sum / IR_SAMPLES;
}

bool vehiclePresent() {
  int v = irRead();
  // compare against the calibrated threshold. which side means "close" depends on the sensor (config.h)
#if IR_CLOSER_IS_HIGHER
  return v >= IR_THRESHOLD;
#else
  return v <= IR_THRESHOLD;
#endif
}

// ---------------- battery ----------------
float batteryVolts() {
  // analogReadMilliVolts reads the pin and converts it to millivolts using the calibration values burned into
  // each esp32 at the factory. the esp32 adc isn't linear (especially near the ends), so this is more accurate
  // than doing raw * 3.3 / 4095 myself. i average 10 readings to smooth out noise
  long mv = 0;
  for (int i = 0; i < 10; i++) mv += analogReadMilliVolts(BATTERY_PIN);
  // /10 = average, /1000 = mV to V, * DIVIDER_RATIO = undo the 10k/10k divider (pin sees half the battery)
  return (mv / 10) / 1000.0 * DIVIDER_RATIO;
}

// ---------------- tamper ----------------
bool accelOk() { return haveAccel; }

static unsigned long shakeStartMs = 0;   // when the current shaking started (0 = not shaking)
static unsigned long lastShakeMs  = 0;   // last sample that was "shaky"
static unsigned long lastSampleMs = 0;   // when i last read the accelerometer

// forget any shaking in progress. called when the bay locks, so the latch moving doesn't count as tamper
void tamperReset() {
  shakeStartMs = 0;
  lastShakeMs = 0;
}

bool tamperDetected() {
  if (!haveAccel) return false;
  unsigned long now = millis();
  if (now - lastSampleMs < 20) return false;   // only sample every 20 ms (~50 hz), plenty to catch shaking
  lastSampleMs = now;

  // sensors_event_t is the adafruit "unified sensor" struct: one reading with a timestamp and values.
  // getEvent reads the 3 axes over i2c and fills e.acceleration.x/y/z, already converted to m/s^2
  sensors_event_t e;
  accel.getEvent(&e);
  // magnitude of the acceleration vector (pythagoras in 3d). sitting still it's ~9.81 (just gravity)
  // whatever way it's tilted, so tilt alone doesn't trigger it, only movement does
  float mag = sqrt(e.acceleration.x * e.acceleration.x +
                   e.acceleration.y * e.acceleration.y +
                   e.acceleration.z * e.acceleration.z);
  // fabs = absolute value for floats. shaky = more than TAMPER_DEVIATION away from gravity, either direction
  bool shaky = fabs(mag - 9.81) > TAMPER_DEVIATION;

  if (shaky) {
    if (shakeStartMs == 0) shakeStartMs = now;   // shaking just started
    lastShakeMs = now;
  } else if (shakeStartMs != 0 && now - lastShakeMs > TAMPER_GAP_MS) {
    // shaking swings back through ~1 g between movements, so a short calm gap is allowed.
    // calm for longer than TAMPER_GAP_MS -> that was just a bump, reset
    shakeStartMs = 0;
  }

  // shaking has lasted long enough -> tamper
  if (shakeStartMs != 0 && now - shakeStartMs >= TAMPER_HOLD_MS) {
    tamperReset();   // so it fires once, not on every sample after
    return true;
  }
  return false;
}

// ---------------- buzzer ----------------
void buzzerSet(bool on) {
#if BUZZER_IS_PASSIVE
  // 0.5 = pin on half the time = a square wave at 2 khz, the loudest tone. 0.0 = always off = silent
  buzzerPwm.writeScaled(on ? 0.5 : 0.0);
#else
  // active buzzer: just power it or not
  digitalWrite(BUZZER_PIN, on ? HIGH : LOW);
#endif
}

// ---------------- oled ----------------
// the library never draws straight to the screen. every call below changes a 128x64 pixel buffer in the esp32's
// ram, and only display() sends that whole buffer to the screen over i2c. that way the screen never shows a
// half-drawn frame
void oledShow(const String& top, const String& big, const String& line3, const String& line4) {
  if (!haveOled) return;
  oled.clearDisplay();               // turn every pixel in the buffer off
  oled.setTextSize(1);               // size 1 = the built-in 6x8 px font -> 21 chars per line
  oled.setCursor(0, 0);              // where the next text starts: x, y in pixels from the top-left corner
  oled.print(top);                   // draw the text into the buffer at the cursor
  oled.drawLine(0, 10, 127, 10, SSD1306_WHITE);   // horizontal divider line from (0,10) to (127,10)
  oled.setTextSize(2);               // size 2 = font scaled x2 = 12x16 px -> 10 chars per line
  oled.setCursor(0, 16);
  oled.print(big);
  oled.setTextSize(1);
  oled.setCursor(0, 40);
  oled.print(line3);
  oled.setCursor(0, 52);
  oled.print(line4);
  oled.display();                    // now push the whole buffer to the screen in one go
}
