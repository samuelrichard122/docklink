# DockLink

Smart docking bays for shared e-scooters and bikes. SOEN422 (Embedded Systems) final project, Fall 2026, by Samuel Richard and Talar Mustafa.

The bays report what is happening (vehicle docked, removed, tamper) over MQTT, and a Python server makes every decision (who may unlock, when to lock, alarms). The web dashboard only sends requests to the server; it never commands a bay directly. Topics, JSON payloads, pins and the LoRa packet format are agreed in our Google Doc "DockLink: Milestones and Shared Interfaces". If code and doc disagree, fix one of them so they match.

## The devices

DockLink has two docking bays, a cloud MQTT broker, a server on a laptop, and a web dashboard on phones and laptops. Only bay1 needs Wi-Fi: bay2 talks to bay1 over LoRa radio, and bay1 relays its messages to the broker.

```
  Rider / operator phone or laptop            Laptop running server.py
  (dashboard, any network)                    (makes every decision)
            │ secure WebSockets :8084                │ MQTT over TLS :8883
            └──────────────►  EMQX cloud broker  ◄───┘
                                      ▲
                                      │ MQTT over TLS :8883, over Wi-Fi
                                      │
                          bay1: main dock + LoRa gateway
                                      ▲
                                      │ LoRa radio, 915 MHz (no Wi-Fi)
                                      │
                          bay2: satellite dock
```

| Device | What it is | What it does | Software |
|---|---|---|---|
| **bay1** (Samuel) | TTGO LoRa32 **V1.3** (ESP32 + SX1276 LoRa radio + OLED) on a breadboard | A docking bay **and** the gateway: connects to Wi-Fi and the broker, and relays bay2's LoRa packets to MQTT (and the server's commands back to bay2) | `firmware/DockLink_Bay` built with `BAY_NUMBER 1` (`link.cpp` + `lora_bridge.cpp`); needs `secrets.h` (Wi-Fi + broker password, never committed) |
| **bay2** (Talar) | TTGO LoRa32 **V1.0** (ESP32 + SX1276 + OLED) on a breadboard, on a USB power bank | A satellite docking bay with no Wi-Fi: everything goes over LoRa to bay1 | `firmware/DockLink_Bay` built with `BAY_NUMBER 2` (`link_lora.cpp`); no secrets needed |
| **Spare TTGO** (test board) | Any TTGO LoRa32 | Not part of the system. Used to test one side of the LoRa link at a time: pretends to be bay2 (`LoRa_TestSat`), pretends to be the gateway (`LoRa_TestGateway`), or runs the range test (`LoRa_PingPong`) | `firmware/tools/` |
| **EMQX broker** | EMQX Serverless (cloud, free tier) | Passes MQTT messages between the bays, the server and the dashboard. TLS only | Hosted, nothing to install |
| **Server laptop** | Any laptop with Python 3.9+ | Runs `server.py`: decides who may unlock, issues claim codes, tracks trips, raises alarms, marks bays offline or low on battery. **Only one copy may run at a time** | `server/server.py` (+ `fake_bay.py` for testing without hardware) |
| **Phones / laptops** | Any browser | The dashboard: riders claim and unlock their own bike, operators watch every dock. Hosted copy: https://docklink-two.vercel.app | `dashboard/index.html` (+ `docks.html` for the QR / NFC tags) |
| **Dock tags** (optional) | Printed QR card and/or an NFC sticker (NTAG213/215) on each bay | Scanning or tapping opens the dashboard already at that dock. Passive: no power, no firmware | Made with `dashboard/docks.html` |

### What is on each bay

Both bays run the same firmware and have the same parts; only the board version, a few pins and the power differ.

| Part | Job | bay1 pin | bay2 pin |
|---|---|---|---|
| OLED screen (SSD1306, on the board) | Shows FREE / OCCUPIED / UNLOCKED / ALARM, the claim code and server messages | SDA 21, SCL 22 | SDA 4, SCL 15, reset 16 |
| LoRa radio (SX1276, on the board) + **antenna** | bay2 ↔ bay1 link, 915 MHz, SF7. Screw the antenna on before powering | SCK 5, MISO 19, MOSI 27, CS 18, RST 14, DIO0 26 | same |
| Servo (latch) | Locks and unlocks the vehicle | 12 | 13 |
| Return button | The rider presses it after docking | 23 (internal pull-down) | 23 |
| IR proximity sensor | Detects a vehicle in the dock | 34 (analog) | 34 (analog) |
| LSM303 accelerometer | Tamper detection: shaking for 1 s raises the alarm | I²C SDA 4, SCL 15 (own bus) | shares the OLED bus, SDA 4, SCL 15 |
| Buzzer (active) | Alarm sound | 25 | 25 |
| Battery divider (10k/10k) | Battery voltage for the low-battery warning | 35 | 35 (reads "no battery" on the power bank) |

LoRa packets, ACK and retry rules: `LORA_PROTOCOL.md`. Building and uploading each bay: [Firmware](#firmware).

## What is where

| Folder | What it is | Runs on |
|---|---|---|
| `firmware/DockLink_Bay/` | Bay firmware for both bays: state machine, sensors, latch, OLED. On bay1, `link.cpp` (Wi-Fi + MQTT) and `lora_bridge.cpp` (LoRa gateway for bay2) | TTGO/LilyGO LoRa32 boards (Arduino IDE) |
| `firmware/tools/LoRa_TestSat/` | Test tool: a spare board pretending to be bay2 over LoRa, to test the gateway | Spare TTGO |
| `firmware/tools/LoRa_TestGateway/` | Test tool: a spare board pretending to be the bay1 gateway, to test bay2's `link_lora.cpp` without bay1 or the broker | Spare TTGO |
| `firmware/tools/LoRa_PingPong/` | T2 test: one board sends `bay2\|PING\|n\|`, the other answers `PONG` (switch at the top of the file); counters and RSSI on the screen | Two TTGOs |
| `LORA_PROTOCOL.md` | The bay2 ↔ gateway LoRa protocol: radio settings, pins, packets, ACK/retry rules, how to build bay2 | (spec) |
| `server/server.py` | The server: trip codes, claim codes (who owns which dock), trips, alarms, offline and low-battery rules | Any laptop with Python 3.9+ |
| `server/fake_bay.py` | A pretend bay for testing the server and dashboard without hardware | Same laptop |
| `dashboard/index.html` | Web app with rider and operator sign-in: riders claim and unlock their own bike, operators see every dock and can unlock, reassign or clear any of them | Any browser |

## Broker

EMQX Serverless (free tier): `s5d81001.ala.us-east-1.emqxsl.com`. TLS only.

- Bays and server: MQTT over TLS, port 8883.
- Dashboard (browser): secure WebSockets, `wss://s5d81001.ala.us-east-1.emqxsl.com:8084/mqtt`.
- Users: `bay1`, `server`, `dashboard`. Passwords are in the shared Google Doc, never in this repo.
- Root certificate: DigiCert Global Root G2 (`server/emqxsl-ca.crt`, also pasted in `link.cpp`). Browsers already trust it.

## Running the server

1. Install Python 3.9 or newer, then in the `server` folder: `pip install -r requirements.txt` (on a Mac: `pip3`).
2. Copy `.env.example` to `.env` in the same folder and put the `server` password in it. `.env` is ignored by git.
3. Run `python server.py` (or `python3`). It prints one line per thing it sees and does.

**Only one server at a time.** It always connects with the client ID `docklink-server`, and the broker allows one connection per ID. If you start it while someone else's copy is running, theirs prints "another server took over" and stops. Tell each other before testing.

Everything the server knows is in memory: restarting it forgets trips in progress, and bay info comes back with the next heartbeat (within 30 s).

### Rules it applies

- Rider trip codes (`TRIP_CODES` in `server.py`): 4821 Alex, 1234 Sam, 2580 rider D. Operator code (`OPERATOR_CODES`): 7777.
- **Who owns a dock (claim code).** RETURN makes the server send LOCK, then a random 4-digit claim code as `MSG "CODE 4827"`, which the bay shows big on its OLED for 2 minutes. The rider sends `{"action":"claim","code":"4827","rider":"4821"}`; if it matches, that rider owns the dock and their trip ends. This proves the rider is standing at that dock. Five wrong tries lock the claim; `{"action":"show_code"}` puts the code back on the screen. If nobody claims it in 2 minutes the oldest trip ends and only an operator can release that bike ("unclaimed: see staff" on the OLED).
- `dock/<id>/state` carries `owner` (the rider's name, never a code) and `claim_pending`. The claim code itself is never published on MQTT.
- Unlock `{"action":"unlock","code":"4821"}`: allowed only if the code is valid, the bay is online and LOCKED, and the code is the dock's owner's. The operator code 7777 unlocks any dock and starts no trip. Otherwise the reply on `dock/<id>/reply` gives the reason ("invalid code", "this vehicle belongs to another rider", "nobody has claimed this vehicle yet", "bay is offline", ...).
- `{"action":"assign","operator":"7777","rider":"1234"}` lets an operator set or clear (`"rider":""`) a dock's owner.
- REMOVED starts the trip (and clears the owner). RELOCK_TIMEOUT (rider never took it) cancels it.
- TAMPER: `alarm: true` in the bay's state and "ALARM: operator told" on the OLED. `{"action":"clear_alarm","code":"…"}` makes the server send ALARM_OFF, if the code is the owner's or an operator's.
- No message from a bay for 60 s: `online: false`.
- Battery below 3.4 V: `low_battery: true`. Below 1.5 V counts as no battery plugged in (on USB the pin reads about 0.7 V), which is not low.
- After every change the server publishes a retained `dock/<id>/state`, which is what the dashboard should display.

## Testing without hardware: fake_bay.py

With the server running, in a second terminal in the `server` folder:

```
python fake_bay.py          # pretends to be bay2
python fake_bay.py bay1     # any bay id (not bay1 while the real bay1 is plugged in)
```

Then type what the rider does, one per line: `return`, `take`, `shake`, `battery 3.2`, `status`, `offline`, `online`, `quit`. It follows the same state machine and timings as the real firmware, and uses the same `.env`. Don't run `fake_bay.py bay2` while a real bay2 and the bay1 gateway are on: two "bay2"s would talk at once.

A full rider cycle with the fake bay:

1. `return` in fake_bay: the server answers LOCK and `MSG CODE xxxx`; the bay is now LOCKED.
2. Sign in to the dashboard as Alex and enter that code under "Park your bike" (or send `{"action":"claim","code":"xxxx","rider":"4821"}` to `dock/bay2/request`).
3. "Unlock my bike" (or `{"action":"unlock","code":"4821"}`), then `take` in fake_bay: the trip starts.
4. `return` and claim again: the trip ends and the bay is locked under Alex's name.

## Dashboard

`dashboard/index.html` is a single page with no build step: double-click it, or serve the folder (`python3 -m http.server` in `dashboard/`) and open http://localhost:8000.

- Sign in with the `dashboard` password from the shared doc (the "Access key" field). It is typed in at sign-in and never stored in the file. The server address and account are under "Connection settings".
- It subscribes to `dock/+/state` (retained) and `dock/+/reply`, and only publishes requests on `dock/<id>/request` (`unlock`, `claim`, `show_code`, `clear_alarm`, `assign`). The server decides; the page never commands a bay.
- Demo accounts: Alex (`alex@docklink.demo`, trip code 4821), Sam (`sam@docklink.demo`, 1234) and the operator (`ops@docklink.demo`, 7777). The page sends the signed-in person's code for them. These are demo accounts held in the page, not real authentication.
- **Rider**: only sees their own dock, free docks and docks waiting for a claim (never which dock holds another rider's bike). "Park your bike" (dock it, press return, type the code on the dock's screen), then "Unlock my bike". A rider only sees their own bike as theirs and can clear an alarm on it; refusals from the server are shown as plain sentences.
- **Operator**: docks online, active alarms, low battery, a table of every dock (state, owner, connection, battery %, last check-in), Unlock for any dock, an owner selector, tamper alerts with Clear alarm, and an activity feed. "Technical log" at the bottom shows the raw MQTT messages.
- **Dock links, QR and NFC**: `index.html?dock=bay2` opens the rider view at Dock 2. `docks.html` shows a printable QR card per dock and writes the same link to an NFC sticker (Chrome on Android; on iPhone use the NFC Tools app).
- **Parking photo**: after claiming, a rider can add a photo of the parked bike from their phone (`{"action":"photo","code":"4821","image":"data:image/jpeg;base64,…"}`, about 60 KB). The server keeps it retained on `dock/<id>/photo` for the operator's Camera column and deletes it when the bike leaves. It stands in for a camera in the dock.
- Hosted copy for phones: https://docklink-two.vercel.app (any network; the access key is still typed at sign-in, never stored in the page).
- **Use simulated docks** on the sign-in screen runs two simulated docks with the same rules and no broker, with buttons to return a bike at a dock (the toast shows its screen code) and to simulate a tamper, low battery or a dock going offline.
- To test against the real broker without hardware: run `server.py`, then `fake_bay.py` (see above), and sign in.

## Firmware

- Arduino IDE board setting: "TTGO LoRa32-OLED", upload speed 115200. Libraries: PubSubClient, ArduinoJson, LoRa (by Sandeep Mistry), ESP32Servo, Adafruit SSD1306, Adafruit GFX, Adafruit LSM303 Accel (it asks for Adafruit Unified Sensor and BusIO).
- Copy `secrets.example.h` to `secrets.h` and fill in the Wi-Fi and `bay1` password. `secrets.h` is ignored by git.
- `config.h` holds the pins, `BAY_ID`, `IS_GATEWAY` and every tunable number. One line picks the board: `#define BAY_NUMBER 1` builds bay1 (gateway, unchanged), `2` builds bay2 (`BAY_ID "bay2"`, `IS_GATEWAY 0`, servo on 13, bay2's IR calibration). bay2 is an older TTGO LoRa32 V1.0 whose OLED is on SDA 4 / SCL 15 with its reset on 16, so on bay2 the LSM303 moves to SDA 21 / SCL 22. Check the text on the back of the board: the LoRa pins differ between versions (see `LORA_PROTOCOL.md`).
- bay2 has no Wi-Fi: `link_lora.cpp` implements `link.h` over LoRa (ST heartbeats, EV with ACK/retry/queue, CMD with ACK and duplicate filter), following `LORA_PROTOCOL.md`. On bay2 the Serial Monitor also accepts `EVENT <name>` to send a test event over LoRa. With `IS_GATEWAY 0`, the MQTT `link.cpp` and `lora_bridge.cpp` compile to nothing, so the same folder builds both bays. bay2 doesn't need `secrets.h`.
