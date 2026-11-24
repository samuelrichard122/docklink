# server.py - the docklink "brain" (m5). bays report, this decides.
# samuel richard / talar mustafa - soen422 f26
#
# what it does (rules from our shared doc "DockLink: Milestones and Shared Interfaces"):
#   - dashboard asks to unlock: {"action":"unlock","code":"4821"} on dock/<id>/request
#       -> check the code + the bay, then send {"cmd":"UNLOCK"} to the bay and answer on dock/<id>/reply
#   - bay says REMOVED  -> that rider's trip starts
#   - bay says RETURN   -> the oldest trip in progress ends, and the bay gets {"cmd":"LOCK"}
#   - bay says RELOCK_TIMEOUT -> the rider never took it, the trip is cancelled (code free again)
#   - bay says TAMPER   -> alarm flag on for the dashboard + a message on the bay's oled
#   - dashboard asks {"action":"clear_alarm"} -> bay gets {"cmd":"ALARM_OFF"}
#   - no message from a bay for 60 s -> offline
#   - battery under 3.4 V -> low battery (under 1.5 V means no battery plugged in, NOT low)
#   - after every change: a retained dock/<id>/state for the dashboard
#
# how to run it: see README.md (short version: pip install paho-mqtt, fill in .env, python server.py)
#
# only ONE copy of this server may run at a time (otherwise every request gets answered twice).
# the broker enforces that for us: we always connect with the same client id, and the broker only allows
# one connection per client id. when a second copy connects, the first one gets kicked and exits.

import json
import os
import sys
import time
from datetime import datetime, timezone

import paho.mqtt.client as mqtt   # pip install paho-mqtt (version 2.x)

# ---------------- settings ----------------
# the folder this file is in, so the .env and the certificate are found no matter where you run it from
HERE = os.path.dirname(os.path.abspath(__file__))


def load_env(path):
    # tiny .env reader: every "NAME=value" line becomes an environment variable.
    # (there's a library for this, python-dotenv, but 10 lines means one less thing for talar to install)
    if not os.path.exists(path):
        return
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue   # skip blank lines and comments
            name, value = line.split("=", 1)   # split only on the first "=", passwords can contain "="
            # setdefault = only set it if it isn't already set, so a real environment variable wins
            os.environ.setdefault(name.strip(), value.strip().strip('"'))


load_env(os.path.join(HERE, ".env"))

# broker connection. the real values live in .env (never shared, copy .env.example to make one)
MQTT_HOST = os.environ.get("MQTT_HOST", "s5d81001.ala.us-east-1.emqxsl.com")
MQTT_PORT = int(os.environ.get("MQTT_PORT", "8883"))
MQTT_USER = os.environ.get("MQTT_USER", "server")
MQTT_PASSWORD = os.environ.get("MQTT_PASSWORD", "")
# the broker's root certificate (digicert global root g2, same one the bay checks). "none" turns tls off,
# which is only for testing against a broker on your own computer
CA_CERT = os.environ.get("CA_CERT", os.path.join(HERE, "emqxsl-ca.crt"))

CLIENT_ID = "docklink-server"   # fixed on purpose, see "only ONE copy" at the top

# the bays we expect. a bay that never says anything still gets marked offline after OFFLINE_AFTER_S.
# a bay id that isn't in this list still works if it shows up, it just isn't watched before it talks
KNOWN_BAYS = ["bay1", "bay2"]

# valid rider codes: code -> rider name (the name only shows up in the logs)
TRIP_CODES = {
    "4821": "rider A",
    "1234": "rider B",
    "7777": "rider C",
    "2580": "rider D",
}

OFFLINE_AFTER_S = 60      # no message from a bay for this long -> offline (bays send a heartbeat every 30 s)
LOW_BATTERY_V = 3.4       # below this = low battery
NO_BATTERY_BELOW_V = 1.5  # below this = no battery plugged in (on usb power the pin floats around 0.7 V)
RECONNECT_EVERY_S = 5     # lost the broker -> try again this often


# ---------------- what the server remembers ----------------
# everything lives in memory: restarting the server forgets the trips in progress.
# bay info comes back by itself with the next heartbeat (within 30 s)

def new_bay():
    # one dict per bay. "heard_at" = time.time() of the last message (seconds), for the offline check
    return {
        "state": "UNKNOWN",     # AVAILABLE / LOCKED / UNLOCKED / ALARM, straight from the bay's status
        "occupied": False,
        "battery_v": None,
        "online": False,
        "alarm": False,
        "alarm_told": False,    # did we already alert the operator about the current alarm?
        "heard_at": None,       # None = never heard from it since the server started
        "last_seen": None,      # same moment as heard_at, but as text for the dashboard ("2026-11-22T16:34:40Z")
    }


bays = {bay_id: new_bay() for bay_id in KNOWN_BAYS}   # bay id -> its dict (a "dict comprehension")
started_at = time.time()   # bays we never heard from count as "last heard" at server start

# trips in progress: code -> {"bay": "bay1", "rider": "rider A", "status": "unlocking" or "riding", "since": time}
#   "unlocking" = we sent UNLOCK, waiting for the rider to take the vehicle (REMOVED)
#   "riding"    = vehicle taken, waiting for a RETURN at any bay
trips = {}

took_over = False   # set when another copy of the server kicked us off


# ---------------- small helpers ----------------
def log(text):
    # print with the time in front, so the terminal reads like a timeline
    print(time.strftime("%H:%M:%S"), text, flush=True)   # flush = show it right away, don't buffer


def now_iso():
    # current time in utc as text, like the doc's example "2026-11-12T12:30:00Z"
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def battery_flags(v):
    # returns (low_battery, battery_plugged_in) for a voltage. None = no reading yet
    if v is None or v < NO_BATTERY_BELOW_V:
        return False, False    # no battery = nothing to warn about (we're on usb)
    return v < LOW_BATTERY_V, True


def send_cmd(bay_id, payload):
    # command to a bay, e.g. send_cmd("bay1", {"cmd": "UNLOCK"}).
    # qos 1 = the broker keeps trying until the bay acknowledges it. never retained: a retained UNLOCK
    # would unlock the bay again every time it reconnects
    client.publish(f"dock/{bay_id}/cmd", json.dumps(payload), qos=1, retain=False)
    log(f"-> {bay_id} cmd {payload}")


def reply(bay_id, payload):
    # answer to the dashboard on dock/<id>/reply (not retained, it's a one-time answer to one request)
    client.publish(f"dock/{bay_id}/reply", json.dumps(payload), qos=1, retain=False)
    log(f"-> {bay_id} reply {payload}")


def publish_state(bay_id):
    # the dashboard's view of a bay. RETAINED: the broker keeps the latest one and hands it to anyone who
    # subscribes later, so the dashboard shows every bay right away when the page loads
    b = bays[bay_id]
    low, _ = battery_flags(b["battery_v"])   # _ = "i don't need this second value here"
    state = {
        "state": b["state"],
        "online": b["online"],
        "battery_v": b["battery_v"],
        "low_battery": low,
        "alarm": b["alarm"],
        "last_seen": b["last_seen"],
    }
    client.publish(f"dock/{bay_id}/state", json.dumps(state), qos=1, retain=True)


def mark_heard(bay_id):
    # any message from a bay proves it's alive. returns the bay's dict.
    # a bay id we didn't know about gets added on the spot
    if bay_id not in bays:
        bays[bay_id] = new_bay()
        log(f"new bay {bay_id} showed up")
    b = bays[bay_id]
    b["heard_at"] = time.time()
    b["last_seen"] = now_iso()
    if not b["online"]:
        b["online"] = True
        log(f"{bay_id} is online")
    return b


# ---------------- what to do with each kind of message ----------------
def on_status(bay_id, data):
    # heartbeat or state change from a bay: {"state":"LOCKED","occupied":true,"battery_v":3.92}
    b = mark_heard(bay_id)
    old_low, _ = battery_flags(b["battery_v"])

    b["state"] = data.get("state", b["state"])   # .get(key, default) = the value, or the default if it's missing
    b["occupied"] = bool(data.get("occupied", b["occupied"]))
    b["battery_v"] = data.get("battery_v", b["battery_v"])

    # the alarm flag follows the bay: ALARM state = alarm on, any other state = alarm over
    b["alarm"] = (b["state"] == "ALARM")
    if not b["alarm"]:
        b["alarm_told"] = False   # alarm over, so the next TAMPER is a new alarm worth reporting

    new_low, plugged = battery_flags(b["battery_v"])
    if new_low and not old_low:
        log(f"!! {bay_id} LOW BATTERY ({b['battery_v']} V)")
    elif old_low and not new_low:
        log(f"{bay_id} battery ok again ({b['battery_v']} V)" if plugged else f"{bay_id} battery unplugged")

    publish_state(bay_id)


def on_event(bay_id, data):
    # something happened at a bay: {"event":"RETURN"} (or REMOVED, TAMPER, RELOCK_TIMEOUT)
    b = mark_heard(bay_id)
    event = data.get("event", "")
    log(f"<- {bay_id} event {event}")

    if event == "REMOVED":
        # the vehicle left: the trip that was waiting at this bay starts.
        # next() with a default = "the first code that matches, or None if there isn't one"
        code = next((c for c, t in trips.items() if t["bay"] == bay_id and t["status"] == "unlocking"), None)
        if code:
            trips[code]["status"] = "riding"
            trips[code]["since"] = time.time()
            log(f"trip started: {trips[code]['rider']} (code {code}) took the vehicle from {bay_id}")
        else:
            log(f"{bay_id} says REMOVED but nobody unlocked it from the server (manual unlock?)")

    elif event == "RETURN":
        # a vehicle came back and the rider pressed the button. the event doesn't say who it is, so we
        # end the OLDEST trip in progress (decision (a) from our m5 plan: fine for a demo with 1-2 riders,
        # it's a known limitation for the slides). then lock it in no matter what, the vehicle is docked
        riding = [(t["since"], c) for c, t in trips.items() if t["status"] == "riding"]
        if riding:
            _, code = min(riding)   # min of (time, code) pairs = the oldest trip
            t = trips.pop(code)     # pop = remove it from the dict and give it back
            minutes = (time.time() - t["since"]) / 60
            log(f"trip ended: {t['rider']} (code {code}) returned at {bay_id} after {minutes:.1f} min")
        else:
            log(f"{bay_id} got a RETURN with no trip in progress, locking it anyway")
        send_cmd(bay_id, {"cmd": "LOCK"})
        send_cmd(bay_id, {"cmd": "MSG", "text": "trip ended, thanks!"})   # 19 chars, the oled fits 21

    elif event == "RELOCK_TIMEOUT":
        # unlocked but nobody took the vehicle within 30 s, the bay locked itself again.
        # cancel that trip so the rider's code works again
        code = next((c for c, t in trips.items() if t["bay"] == bay_id and t["status"] == "unlocking"), None)
        if code:
            log(f"trip cancelled: {trips[code]['rider']} (code {code}) never took the vehicle from {bay_id}")
            del trips[code]

    elif event == "TAMPER":
        # the bay already went into ALARM by itself (it doesn't wait for us). our job: tell the operator.
        # the bay repeats TAMPER every 5 s, so only react the first time. (alarm_told and not b["alarm"],
        # because the bay's ALARM status usually arrives just before the TAMPER and already turns "alarm" on)
        b["alarm"] = True
        if not b["alarm_told"]:
            b["alarm_told"] = True
            log(f"!! {bay_id} TAMPER: alarm on, waiting for an operator to clear it")
            send_cmd(bay_id, {"cmd": "MSG", "text": "ALARM: operator told"})   # 20 chars
        publish_state(bay_id)

    else:
        log(f"{bay_id} sent an unknown event {event!r}, ignored")   # !r = print it with quotes


def on_request(bay_id, data):
    # the dashboard asking for something. the dashboard never commands a bay directly: it asks, we decide
    action = data.get("action", "")

    if action == "unlock":
        code = str(data.get("code", ""))
        reason = why_not_unlock(bay_id, code)   # None = all good, otherwise the reason it's refused
        if reason:
            log(f"unlock {bay_id} with code {code!r} refused: {reason}")
            reply(bay_id, {"action": "unlock", "ok": False, "reason": reason})
            return
        trips[code] = {"bay": bay_id, "rider": TRIP_CODES[code], "status": "unlocking", "since": time.time()}
        log(f"unlock {bay_id} for {TRIP_CODES[code]} (code {code})")
        send_cmd(bay_id, {"cmd": "UNLOCK"})
        reply(bay_id, {"action": "unlock", "ok": True})

    elif action == "clear_alarm":
        b = bays.get(bay_id)
        if b is None or not b["alarm"]:
            # log refusals too, so a "nothing happened" in the dashboard always shows up here (nov 24 lesson)
            log(f"clear alarm on {bay_id} refused: no alarm on this bay")
            reply(bay_id, {"action": "clear_alarm", "ok": False, "reason": "no alarm on this bay"})
            return
        if not b["online"]:
            log(f"clear alarm on {bay_id} refused: bay is offline")
            reply(bay_id, {"action": "clear_alarm", "ok": False, "reason": "bay is offline"})
            return
        log(f"operator cleared the alarm on {bay_id}")
        send_cmd(bay_id, {"cmd": "ALARM_OFF"})
        # the alarm flag goes off when the bay's next status says it's LOCKED again (see on_status)
        reply(bay_id, {"action": "clear_alarm", "ok": True})

    else:
        log(f"request on {bay_id} refused: unknown action {action!r}")
        reply(bay_id, {"action": action, "ok": False, "reason": "unknown action"})


def why_not_unlock(bay_id, code):
    # every rule for unlocking, in order. returns the reason for the dashboard, or None if it's allowed
    b = bays.get(bay_id)
    if code not in TRIP_CODES:
        return "invalid code"
    if code in trips:
        return "this code already has a trip in progress"
    if b is None:
        return "unknown bay"
    if not b["online"]:
        return "bay is offline"
    if b["state"] == "ALARM" or b["alarm"]:
        return "bay is in alarm"
    if b["state"] == "AVAILABLE":
        return "bay is empty"
    if b["state"] == "UNLOCKED":
        return "bay is already unlocked"
    if b["state"] != "LOCKED":
        return "bay state unknown, wait for its next heartbeat"
    if any(t["bay"] == bay_id and t["status"] == "unlocking" for t in trips.values()):
        return "bay is already being unlocked"
    return None


def check_offline():
    # called about once a second from the main loop. a bay we never heard from counts from server start
    now = time.time()
    for bay_id, b in bays.items():
        last = b["heard_at"] if b["heard_at"] is not None else started_at
        silent_for = now - last
        if silent_for >= OFFLINE_AFTER_S and (b["online"] or not b.get("reported_offline")):
            b["online"] = False
            b["reported_offline"] = True   # so a never-heard bay is only announced once
            log(f"!! {bay_id} OFFLINE (nothing for {silent_for:.0f} s)")
            publish_state(bay_id)
        elif b["online"]:
            b["reported_offline"] = False


# ---------------- mqtt callbacks (paho calls these from client.loop()) ----------------
def on_connect(client, userdata, flags, reason_code, properties):
    if reason_code.is_failure:
        # e.g. "Bad user name or password" or "Not authorized"
        log(f"broker said no: {reason_code}")
        return
    log(f"connected to {MQTT_HOST}:{MQTT_PORT} as {MQTT_USER}")
    # + = "any one level", so dock/+/status matches dock/bay1/status, dock/bay2/status, ...
    # subscribing in on_connect means we subscribe again automatically after every reconnect
    client.subscribe([("dock/+/status", 1), ("dock/+/event", 1), ("dock/+/request", 1)])


def on_disconnect(client, userdata, flags, reason_code, properties):
    global took_over   # "global" = change the variable at the top of the file, not a new local one
    # 142 = mqtt 5 reason "session taken over": another client connected with our client id.
    # that's the "only one server" rule kicking in, so we stop instead of reconnecting
    if reason_code.value == 142:
        took_over = True
        return
    log(f"lost the broker ({reason_code}), retrying every {RECONNECT_EVERY_S} s")


def on_message(client, userdata, msg):
    # msg.topic = "dock/bay1/event", msg.payload = the raw bytes of the json
    parts = msg.topic.split("/")   # "dock/bay1/event" -> ["dock", "bay1", "event"]
    if len(parts) != 3 or parts[0] != "dock":
        return
    _, bay_id, kind = parts
    try:
        data = json.loads(msg.payload.decode())   # bytes -> text -> python dict
        if not isinstance(data, dict):
            raise ValueError("not a json object")
    except ValueError as e:   # bad json raises ValueError (json.JSONDecodeError is a kind of ValueError)
        log(f"ignored bad json on {msg.topic}: {e}")
        return

    # hand it to the right function. a bug in one of them gets logged instead of killing the server
    try:
        if kind == "status":
            on_status(bay_id, data)
        elif kind == "event":
            on_event(bay_id, data)
        elif kind == "request":
            on_request(bay_id, data)
    except Exception as e:
        log(f"error handling {msg.topic} {data}: {e!r}")


# ---------------- setup + main loop ----------------
# mqtt 5 (not 3.1.1) because it tells us WHY we got disconnected, which is how we notice a takeover
client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=CLIENT_ID, protocol=mqtt.MQTTv5)
client.username_pw_set(MQTT_USER, MQTT_PASSWORD)
if CA_CERT.lower() != "none":
    # tls + check the broker's certificate against the root ca file (same idea as the bay's setCACert)
    client.tls_set(ca_certs=CA_CERT)
client.on_connect = on_connect
client.on_disconnect = on_disconnect
client.on_message = on_message


def main():
    if not MQTT_PASSWORD:
        log("no MQTT_PASSWORD: copy .env.example to .env and fill it in")
        sys.exit(1)

    log(f"docklink server starting, watching {', '.join(KNOWN_BAYS)}")
    last_try = 0
    connected_once = False
    # same idea as the arduino loop(): one pass does a bit of everything and never waits long.
    # client.loop(1.0) handles the network for up to 1 s (sends, receives, calls our callbacks)
    while True:
        if not client.is_connected():
            if time.time() - last_try >= RECONNECT_EVERY_S:
                last_try = time.time()
                try:
                    # connect() the first time, reconnect() after that (it reuses the same settings)
                    client.reconnect() if connected_once else client.connect(MQTT_HOST, MQTT_PORT, keepalive=30)
                    connected_once = True
                except OSError as e:   # no internet, wrong host, tls/certificate problem...
                    log(f"can't reach the broker: {e}")
        rc = client.loop(timeout=1.0)
        if rc != mqtt.MQTT_ERR_SUCCESS:
            time.sleep(0.5)   # loop() returns instantly when there's no connection, so don't spin at 100% cpu

        if took_over:
            log("another copy of the server connected with the same client id. stopping this one.")
            log("(only one server at a time: close the other one first if you want this one to run)")
            sys.exit(0)

        check_offline()


if __name__ == "__main__":   # only run main() when this file is started directly, not when imported
    try:
        main()
    except KeyboardInterrupt:   # ctrl+c
        log("bye")
        client.disconnect()
