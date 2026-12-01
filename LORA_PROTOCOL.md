# DockLink LoRa protocol (bay2 ↔ bay1 gateway)

Drafted by Samuel on Nov 22 so the gateway (M6) could be built. **Talar to confirm** before building bay2 on it; any change gets agreed and written here and in the shared Google Doc.

bay2 has no Wi-Fi. It talks only to bay1 over point-to-point LoRa (no LoRaWAN, no TTN). bay1 relays everything to MQTT, so the server and dashboard see `dock/bay2/...` exactly like `dock/bay1/...`. The gateway side is done: `firmware/DockLink_Bay/lora_bridge.cpp`.

## Radio settings (both boards, must match exactly)

| Setting | Value |
|---|---|
| Library | "LoRa" by Sandeep Mistry (Arduino Library Manager) |
| Frequency | 915 MHz (`915E6`) |
| Spreading factor | 7 |
| Bandwidth | 125 kHz (`125E3`) |
| Coding rate | 4/5 (`setCodingRate4(5)`) |
| Sync word | `0x12` (private; LoRaWAN uses 0x34) |
| CRC | on (`enableCrc()`) |
| TX power | 17 dBm |

## LoRa chip pins

| Board (text on the back) | SCK | MISO | MOSI | CS | RST | DIO0 |
|---|---|---|---|---|---|---|
| TTGO LoRa32 V1.3 ("LORA V1.3", bay1) | 5 | 19 | 27 | 18 | 14 | 26 |
| TTGO LoRa32 V1 (OLED on 4/15) | 5 | 19 | 27 | 18 | 14 | 26 |
| LilyGO T3 V1.6 / V1.6.1 | 5 | 19 | 27 | 18 | 23 | 26 |

Call `SPI.begin(SCK, MISO, MOSI, CS)` then `LoRa.setPins(CS, RST, DIO0)` before `LoRa.begin()`. On a V1.3, GPIO 33 is wired to the LoRa chip's DIO1, so bay2's servo should use 13 instead of 33. On a T3 V1.6, 23 is the LoRa reset, so the button must move off 23. `config.h` refuses to compile if the button and LoRa reset share a pin.

## Packet format

Plain text, fields separated by `|`:

```
bayId|type|seq|body
```

- **bayId**: always the satellite's id (`bay2`), in both directions, ACKs included.
- **type**: `ST`, `EV`, `CMD` or `ACK`.
- **seq**: 0 to 255, then wraps to 0. Each sender has its own counter: bay2 numbers its ST and EV packets, the gateway numbers its CMD packets.
- **body**: exactly the MQTT JSON, unchanged (empty for ACK). Split on the first three `|` only: the body may contain `|`.
- Keep packets under 255 bytes (in practice they are under 70).

| Type | Direction | Body | Acknowledged? | Example |
|---|---|---|---|---|
| ST | bay2 → gateway | same JSON as `dock/<id>/status` | no | `bay2\|ST\|4\|{"state":"LOCKED","occupied":true,"battery_v":3.92}` |
| EV | bay2 → gateway | same JSON as `dock/<id>/event` | yes | `bay2\|EV\|5\|{"event":"RETURN"}` |
| CMD | gateway → bay2 | same JSON as `dock/<id>/cmd` | yes | `bay2\|CMD\|12\|{"cmd":"UNLOCK"}` |
| ACK | either way | empty | no | `bay2\|ACK\|5\|` |

## Rules

1. **ACK right away.** The receiver of an EV or CMD answers with `bay2|ACK|<same seq>|` as soon as it reads the packet, before doing anything else.
2. **Retry.** The sender of an EV or CMD waits 1 s plus a random 0 to 199 ms for the ACK (a new random wait for each send, so the two boards can't get stuck resending on top of each other). With no ACK it resends the exact same packet (same seq), up to 3 times (4 sends at most), then gives up and logs it.
3. **Duplicates.** Each side remembers the last seq it handled from the other side (EV seq on the gateway, CMD seq on bay2) and when it handled it. A packet with that same seq **within 10 s** is a duplicate: ACK it again but don't act on it (the first ACK got lost). The same seq later than 10 s, or any different seq, is new. The time limit matters when one board reboots and its counter starts again at 0 while the other still remembers an old number (found Nov 24: after bay1 was reflashed, bay2 dropped its first LOCK as a "duplicate").
4. **One at a time.** Only one EV (bay2) or CMD (gateway) is waiting for its ACK at any moment. After bay2 ACKs a command, the gateway waits 500 ms before sending the next queued one, so bay2's new status (see rule 8) has the air to itself. The gateway queues up to 4 commands for bay2, because the server sends LOCK and then MSG back to back after a RETURN. bay2 should queue its events the same way (or at least never lose a RETURN or TAMPER because another EV was in flight).
5. **Heartbeat.** bay2 sends ST every 30 s and on every state change, like bay1's status. ST is never ACKed or retried; the next one replaces a lost one. With no messages from bay2 for 60 s, the server marks it offline.
6. **Always listening.** Poll `LoRa.parsePacket()` every pass of `loop()` and never block, except for the short `LoRa.endPacket()` while sending. After sending, the next `parsePacket()` puts the radio back to listening.
7. **Commands bay2 must handle** (same as bay1's `fsmCommand()`): `LOCK`, `UNLOCK`, `ALARM_ON`, `ALARM_OFF`, and `MSG` with a `text` field (show it on the OLED, 21 characters max). A `MSG` whose text starts with `CODE ` is a claim code: show the 4 digits big while LOCKED, for 2 minutes (`CLAIM_CODE_SHOW_MS`).
8. **Spacing.** bay2 never starts an ST or EV less than 200 ms after its previous packet (ACKs still go right away). After the gateway receives a packet, its radio isn't listening again until its `loop()` calls `parsePacket()`, and a packet that starts in that gap is lost completely. Found Nov 24: bay2's LOCKED status, sent a few ms after its ACK of the LOCK, never reached the gateway, so the dashboard only updated at the next heartbeat ~30 s later. A status that has to wait is replaced by any newer one.

## Building bay2 (Talar)

The shared bay code doesn't change. In `firmware/DockLink_Bay/config.h` set `BAY_ID "bay2"`, `IS_GATEWAY 0` and the servo pin, then add **`link_lora.cpp`**, wrapped in `#if !IS_GATEWAY ... #endif`, that implements `link.h` over LoRa:

- `linkBegin()`: start the radio with the settings above.
- `linkSendStatus(state, occupied, batteryV)`: build the same JSON as bay1 and send an ST packet.
- `linkSendEvent(event)`: send an EV packet, with ACK, retry and queueing.
- `linkPoll()`: read packets. For a CMD: ACK, drop duplicates, parse the JSON (ArduinoJson) and call `fsmCommand(cmd, text)`. For an ACK: clear the waiting EV. Also handle retry timeouts, and keep the Serial commands if you like.
- `linkPublish()` is gateway-only, so bay2 doesn't need it.

With `IS_GATEWAY 0`, `link.cpp` (MQTT) and `lora_bridge.cpp` compile to nothing, so one sketch folder builds both bays. bay2 doesn't need `secrets.h`.

## Testing

- **Gateway without a real bay2:** `firmware/tools/LoRa_TestSat` (Samuel's test tool for the spare TTGO). Type `st LOCKED`, `ev RETURN`, `dup`, `noack`, `quiet` in its Serial Monitor and watch bay1's Serial Monitor and MQTT. It is a test tool, not the bay2 firmware.
- **bay2 for real:** run bay1 (gateway) and the server. bay2's statuses should appear on `dock/bay2/status`, and an unlock request for bay2 from the dashboard (or the EMQX MQTT Client page) should open its latch.
- Don't run `fake_bay.py bay2` while a real bay2 and the gateway are on: two "bay2"s would talk at once.

## Known limitation

While bay1 reconnects to the broker after a Wi-Fi drop (up to about 5 s), it can't listen to LoRa. An EV that bay2 sends in that window can be lost after its retries (they cover about 3 s). Lost STs are replaced by the next heartbeat.
