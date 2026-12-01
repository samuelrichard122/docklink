# DockLink

**SOEN422 Embedded Systems, Fall 2026, final project**

| Team member | Student ID | Main parts |
|---|---|---|
| Samuel Richard | 40262098 | bay1 (Wi-Fi bay and LoRa gateway), shared bay firmware, LoRa-to-MQTT bridge, Python server |
| Talar Mustafa | 40284214 | bay2 (LoRa-only bay), web dashboard, dock tags, claim-code flow |

DockLink is a set of smart docks where people park **their own bike**. A rider docks the bike and presses the return button. The dock locks it and shows a 4-digit code on its screen. The rider types that code into the DockLink web app, which proves they're standing at that dock and makes the bike theirs. Only that rider (or an operator) can unlock it later. If someone shakes or forces a locked dock, it sounds an alarm and the operator sees it live on the dashboard.

There are two docks. **bay1** is connected to Wi-Fi and the cloud. **bay2** has no Wi-Fi at all: it talks to bay1 over a LoRa radio link, and bay1 relays its messages. A Python server makes every decision (who may unlock, who owns which dock, alarms, offline docks), and the docks and the dashboard only report and request.

---

## Contents

1. [How it works](#how-it-works)
2. [Hardware](#hardware)
3. [What's in this repository](#whats-in-this-repository)
4. [Running it](#running-it)
5. [Messages between the parts](#messages-between-the-parts)
6. [Testing](#testing)
7. [Known limitations](#known-limitations)
8. [Security notes](#security-notes)

---

## How it works

```
  Rider / operator (phone or laptop)          Laptop running server.py
  dashboard in a browser                      decides everything
            │ secure WebSockets (port 8084)          │ MQTT over TLS (port 8883)
            └───────────────►  EMQX cloud MQTT broker  ◄───────────┘
                                         ▲
                                         │ MQTT over TLS (port 8883), over Wi-Fi
                                         │
                             bay1: dock + LoRa gateway
                                         ▲
                                         │ LoRa radio, 915 MHz (no Wi-Fi)
                                         │
                             bay2: dock, LoRa only
```

### A rider's visit

1. **Park.** The rider puts the bike in a free dock (the IR sensor sees it) and presses the return button. The dock sends a `RETURN` event.
2. **Lock + claim code.** The server tells the dock to lock (the servo closes the latch) and sends it a random 4-digit claim code, which the dock shows in big digits on its OLED for 2 minutes.
3. **Claim.** The rider signs in to the dashboard and enters the code. If it matches, the dock now belongs to that rider and the screen shows `parked: <name>`. Five wrong guesses lock the claim. If nobody claims the bike within 2 minutes, the dock shows `unclaimed: see staff` and only an operator can release it.
4. **Unlock.** Later, the rider taps "Unlock my bike". The server checks that this rider owns the dock, then tells the dock to unlock. The rider has 30 s to take the bike; otherwise the dock locks itself again.
5. **Leave.** When the IR sensor sees the bike gone for 1 s, the dock reports `REMOVED`, goes back to FREE, and forgets its owner.

### Tamper alarm

A locked dock watches its accelerometer. Shaking it for more than 1 s puts it in ALARM: the buzzer beeps, the OLED says ALARM, and the dock repeats a `TAMPER` event every 5 s until it's cleared. The server flags the alarm on the dashboard and sends `ALARM: operator told` to the dock's screen. The operator (or the bike's owner) presses **Clear alarm**, and the server sends `ALARM_OFF`.

### Each dock's state machine

The same state machine (`bay_fsm.cpp`) runs on both docks:

| State | OLED shows | Leaves it when |
|---|---|---|
| AVAILABLE | FREE, "press button to return" | return button pressed with a vehicle in front of the IR sensor → sends RETURN, waits for the server's LOCK (gives up after 10 s) |
| LOCKED | OCCUPIED (or the claim code in big digits) | server sends UNLOCK; or the accelerometer detects tampering → ALARM |
| UNLOCKED | countdown | vehicle gone for 1 s → REMOVED → AVAILABLE; or 30 s pass → locks again (RELOCK_TIMEOUT) |
| ALARM | ALARM, buzzer | server sends ALARM_OFF → back to LOCKED |

Every dock also sends a status heartbeat every 30 s. If the server hears nothing from a dock for 60 s, it marks it offline.

---

## Hardware

### Devices

| Device | Board / service | Role |
|---|---|---|
| **bay1** | LilyGO TTGO LoRa32 **V1.3** (ESP32, SX1276 LoRa radio, 0.96" OLED) | A dock, and the gateway: connects to Wi-Fi and the broker, and relays bay2's LoRa packets to MQTT and the server's commands back to bay2 |
| **bay2** | LilyGO TTGO LoRa32 **V1.0** | A dock with no Wi-Fi: everything goes over LoRa to bay1. Runs on a USB power bank |
| **Broker** | EMQX Serverless (cloud, free tier) | Passes MQTT messages between the docks, the server and the dashboard. TLS only |
| **Server** | Any laptop with Python 3.9+ | Runs `server/server.py` |
| **Dashboard** | Any browser | `dashboard/index.html` |

### Parts on each dock

Both docks run the same firmware and have the same parts; only the board version, a few pins and the power differ.

| Part | Job | bay1 pins | bay2 pins |
|---|---|---|---|
| OLED (SSD1306, on the board) | State, claim code, server messages | SDA 21, SCL 22 | SDA 4, SCL 15, reset 16 |
| LoRa radio (SX1276, on the board) + antenna | bay2 ↔ bay1 link | SCK 5, MISO 19, MOSI 27, CS 18, RST 14, DIO0 26 | same |
| Servo | The latch | 12 | 13 |
| Push button | "I've returned my bike" | 23 (internal pull-down) | 23 |
| Sharp GP2Y0A41SK IR distance sensor | Is a vehicle in the dock? | 34 (analog) | 34 (analog) |
| LSM303 accelerometer | Tamper detection | own I²C bus, SDA 4, SCL 15 | shares the OLED's bus, SDA 4, SCL 15 |
| Active buzzer | Alarm sound | 25 | 25 |
| 10k/10k voltage divider | Battery voltage (low-battery warning) | 35 | 35 (not wired: reads as "no battery") |

**Power.** bay1 has an 18650 cell in a holder plugged into the board's battery connector (the board charges it from USB). On this V1.3 board, pin 35 doesn't read that connector, so the breadboard divider is wired battery + → 10k → pin 35 → 10k → GND. The servo and the IR sensor run from the board's 5V pin, which only has power from USB, so for the demo both docks run from USB or a power bank.

Always screw the antenna on before powering a board: transmitting without one can damage the LoRa chip.

---

## What's in this repository

| Path | What it is |
|---|---|
| `firmware/DockLink_Bay/` | The dock firmware, for **both** docks. One line in `config.h` (`#define BAY_NUMBER 1` or `2`) picks which dock it builds |
| `firmware/DockLink_Bay/config.h` | Every pin, threshold and timing, per dock |
| `firmware/DockLink_Bay/hardware.cpp/.h` | One small function per part: latch, IR, button, buzzer, OLED, accelerometer, battery |
| `firmware/DockLink_Bay/bay_fsm.cpp/.h` | The state machine above (shared by both docks) |
| `firmware/DockLink_Bay/link.cpp/.h` | bay1: Wi-Fi + MQTT over TLS (+ Serial commands for debugging) |
| `firmware/DockLink_Bay/lora_bridge.cpp/.h` | bay1: the LoRa gateway for bay2 (ACKs, retries, duplicate filter, command queue) |
| `firmware/DockLink_Bay/link_lora.cpp` | bay2: the same `link.h` interface, over LoRa instead of Wi-Fi |
| `firmware/DockLink_Bay/secrets.example.h` | Template for `secrets.h` (Wi-Fi and broker password, never committed) |
| `firmware/tools/` | Test sketches for a spare board: `LoRa_TestSat` (pretends to be bay2), `LoRa_TestGateway` (pretends to be bay1), `LoRa_PingPong` (range test) |
| `LORA_PROTOCOL.md` | The LoRa protocol between bay2 and the gateway |
| `server/server.py` | The server: claim codes, ownership, unlock rules, trips, alarms, offline and battery rules |
| `server/fake_bay.py` | A simulated dock for testing the server and dashboard without hardware |
| `server/.env.example` | Template for `.env` (the server's broker password, never committed) |
| `server/emqxsl-ca.crt` | The broker's root certificate (DigiCert Global Root G2) |
| `dashboard/index.html` | The web app: rider and operator views, one file, no build step |
| `dashboard/docks.html` | Printable QR codes and NFC links that open the app at a given dock |

---

## Running it

You need the broker passwords for the `bay1`, `server` and `dashboard` accounts. They are deliberately not in this repository (see [Security notes](#security-notes)).

### 1. Server

```bash
cd server
python3 -m venv .venv
source .venv/bin/activate        # windows: .venv\Scripts\activate
pip install -r requirements.txt  # paho-mqtt 2.x
cp .env.example .env             # then put the server password in .env
python3 server.py
```

It prints one line for everything it receives and does. **Run only one copy at a time:** it always connects with the client ID `docklink-server`, so a second copy kicks the first one off. Everything is kept in memory: restarting the server forgets ownership and trips, and dock states come back with the next heartbeat (within 30 s).

Codes used by the demo accounts (in `server.py`): riders Alex `4821` and Sam `1234` (plus `2580`), operator `7777`.

### 2. Docks

1. Arduino IDE with the ESP32 boards package. Board: **TTGO LoRa32-OLED**, upload speed 115200.
2. Libraries (Library Manager): PubSubClient, ArduinoJson, LoRa (by Sandeep Mistry), ESP32Servo, Adafruit SSD1306, Adafruit GFX, Adafruit LSM303 Accel (it pulls in Adafruit Unified Sensor and BusIO).
3. Open `firmware/DockLink_Bay/DockLink_Bay.ino`.
4. In `config.h`, set `#define BAY_NUMBER 1` for bay1 or `2` for bay2.
5. **bay1 only:** copy `secrets.example.h` to `secrets.h` and fill in the Wi-Fi network (2.4 GHz) and the `bay1` broker password. bay2 needs no secrets.
6. Upload, and open the Serial Monitor at 115200. bay1 prints `[lora] bridge ready` and its MQTT connection; bay2 prints its LoRa link starting.

The Serial Monitor also takes commands for debugging without the server: `LOCK`, `UNLOCK`, `ALARM_ON`, `ALARM_OFF`, `MSG <text>`, `STATUS`, `IR` (live IR readings, for calibrating `IR_THRESHOLD`), and on bay2 `EVENT <name>`.

### 3. Dashboard

Open `dashboard/index.html` in a browser (or serve the folder with `python3 -m http.server` and go to http://localhost:8000). A hosted copy is at https://docklink-two.vercel.app.

- Sign in with a demo account: `alex@docklink.demo` / `ride-alex`, `sam@docklink.demo` / `ride-sam`, or the operator `ops@docklink.demo` / `ops-docklink`. These accounts live in the page for the demo; they aren't real authentication.
- The first time, enter the broker's `dashboard` password as the access key. It's kept in memory only, never saved.
- **Rider view:** "Park your bike" (enter the code from the dock's screen), "Unlock my bike", clear an alarm on your own bike, and add a photo of the parked bike. A rider only sees their own dock, free docks, and docks waiting for a claim, never which dock holds someone else's bike.
- **Operator view:** every dock's state, owner, connection and battery; unlock any dock; set or clear a dock's owner; tamper alerts with Clear alarm; an activity feed; and a "Technical log" with the raw MQTT messages.
- `index.html?dock=bay2` opens the app at Dock 2. `docks.html` prints a QR card per dock and can write the same link to an NFC sticker.
- "Use simulated docks" on the sign-in screen runs the whole flow with two simulated docks and no broker.

### 4. Testing without hardware

With the server running, in a second terminal in `server/`:

```bash
python3 fake_bay.py        # pretends to be bay2 (or: python3 fake_bay.py bay1)
```

Then type what a rider does: `return`, `take`, `shake`, `battery 3.2`, `status`, `offline`, `online`, `quit`. It follows the same state machine and timings as the firmware. Don't run a fake dock with the same ID as a real one that's switched on.

---

## Messages between the parts

All MQTT topics are per dock (`<id>` = `bay1` or `bay2`). The docks never talk to the dashboard directly: everything goes through the server.

| Topic | From → to | Example |
|---|---|---|
| `dock/<id>/status` | dock → server | `{"state":"LOCKED","occupied":true,"battery_v":3.92}`, every 30 s and on every change |
| `dock/<id>/event` | dock → server | `{"event":"RETURN"}`; also `REMOVED`, `TAMPER`, `RELOCK_TIMEOUT` |
| `dock/<id>/cmd` | server → dock | `{"cmd":"LOCK"}`; also `UNLOCK`, `ALARM_ON`, `ALARM_OFF`, `{"cmd":"MSG","text":"CODE 4827"}` |
| `dock/<id>/request` | dashboard → server | `{"action":"unlock","code":"4821"}`; also `claim`, `show_code`, `clear_alarm`, `assign`, `photo` |
| `dock/<id>/reply` | server → dashboard | `{"action":"unlock","ok":false,"reason":"this vehicle belongs to another rider"}` |
| `dock/<id>/state` | server → dashboard (retained) | `{"state":"LOCKED","online":true,"battery_v":3.9,"low_battery":false,"alarm":false,"owner":"Alex","claim_pending":false,"last_seen":"..."}` |
| `dock/<id>/photo` | server → dashboard (retained) | the parking photo, deleted when the bike leaves |

The claim code and riders' codes are never published on any topic the dashboard listens to: `state` carries the owner's name only.

**Server rules, in short:**
- **Unlock:** the code must be valid, the dock online and LOCKED, and the code must belong to the dock's owner. The operator code unlocks any dock.
- **Clear alarm:** only the owner or an operator.
- **Alarm flag:** set by a dock in ALARM.
- **Offline:** after 60 s of silence.
- **Battery:** below 3.4 V is low; below 1.5 V means no battery is connected, which is not low.

### LoRa (bay2 ↔ bay1)

915 MHz, spreading factor 7, 125 kHz bandwidth, coding rate 4/5, sync word 0x12, CRC on, 17 dBm. Packets are plain text: `bayId|type|seq|body`, where the body is the same JSON as on MQTT.

| Type | Direction | Delivery |
|---|---|---|
| `ST` (status) | bay2 → bay1 | Fire and forget; the next heartbeat replaces a lost one |
| `EV` (event) | bay2 → bay1 | Acknowledged; resent up to 3 times |
| `CMD` (command) | bay1 → bay2 | Acknowledged; resent up to 3 times. The gateway queues up to 4 |
| `ACK` | both | — |

Duplicates are filtered by sequence number. The full rules, with the reasons behind the timings, are in [`LORA_PROTOCOL.md`](LORA_PROTOCOL.md).

---

## Testing

- **Each milestone on hardware:**
  - the parts and the state machine, from the Serial Monitor
  - bay1 ↔ broker over TLS
  - the server against the real bay1 and against `fake_bay.py` (every refusal reason, relock timeout, repeated alarms, low and missing battery, offline/online, a second server taking over)
  - the LoRa link with the test sketches
- **Full integration (Nov 24), both real docks + server + dashboard:**
  - the rider cycle on each dock
  - both docks in use at once
  - refusals
  - tamper and clear on each dock
  - pulling bay2's power (offline within 60 s, back online after)
  - turning off the Wi-Fi hotspot (both docks offline, both recover by themselves)
  - stopping the server mid-return (the dock gives up after 10 s)
- **Bugs found during integration, and fixed:**
  1. After bay1 was reflashed, its command numbers restarted at 0 and bay2 dropped the next LOCK as a "duplicate". A repeated number now only counts as a duplicate if it arrives within 10 s, and retries wait a random extra 0–199 ms so the two radios can't keep colliding.
  2. bay2's new status, sent a few milliseconds after its ACK, was always lost: right after receiving a packet, the gateway's radio isn't listening yet. The dashboard only caught up at the next heartbeat (~30 s). bay2 now leaves 200 ms between its own packets, and the gateway waits 500 ms after an ACK before its next command.
  3. A Clear alarm request whose reply was lost left the button stuck on "Clearing…" forever. It now times out after 8 s, and the server logs every refused request.

---

## Known limitations

- **bay1 stalls while reconnecting.** It tries to reconnect to Wi-Fi/MQTT every 5 s, and each attempt can freeze its loop for up to ~5 s. A bay2 event sent during that window can be lost after its retries.
- **Messages are dropped while offline** (no queue on the dock). Heartbeats replace a lost status, TAMPER repeats every 5 s, and a RETURN with no answer times out after 10 s so the rider presses again.
- **The server keeps everything in memory:** a restart forgets ownership and trips in progress.
- **Brownout detection is off,** because the servo's current spikes kept resetting the board. A weak power supply can make a dock freeze instead of rebooting.
- **The servo and IR sensor need USB 5 V,** so the docks don't run on their battery alone. A real dock would add a 5 V boost converter.
- **The demo accounts are in the page.** Real authentication is out of scope. Riders' codes are only ever sent to the server, never published.
- **No MQTT Last Will.** A dock is only marked offline after 60 s of silence.

---

## Security notes

- **The broker only accepts TLS.** The docks verify the broker's certificate against the DigiCert Global Root G2 pinned in `link.cpp`, and the server uses `server/emqxsl-ca.crt`. Nothing connects unencrypted.
- **Each client has its own broker account** (`bay1`, `server`, `dashboard`), so a leaked password exposes one client and can be revoked alone.
- **No password is in this repository or its history.** `secrets.h` and `.env` are git-ignored, and only the `.example` templates are committed. The dashboard's access key is typed in at sign-in and never stored.
- **Claim codes are random and kept on the server only.** They're shown only on the dock's own screen, which proves the rider is physically at the dock, and a claim locks after 5 wrong guesses.
