# server.py - the docklink "brain" (m5). bays report, this decides.
# samuel richard / talar mustafa - soen422 f26
#
# what it does (rules from our shared doc "DockLink: Milestones and Shared Interfaces"):
#   - dashboard asks to unlock: {"action":"unlock","code":"4821"} on dock/<id>/request
#       -> check the code + the bay, then send {"cmd":"UNLOCK"} to the bay and answer on dock/<id>/reply
#   - bay says REMOVED  -> that rider's trip starts
#   - bay says RETURN   -> the bay gets {"cmd":"LOCK"} and a 4-digit claim code on its screen ({"cmd":"MSG","text":"CODE 4827"})
#   - dashboard claims: {"action":"claim","code":"<code on the screen>","rider":"<rider's trip code>"}
#       -> right code within CLAIM_WINDOW_S: that rider now owns the dock, and their trip in progress (if any) ends.
#          only the owner's trip code (or the operator code) can unlock that dock or clear its alarm.
#          nobody claims in time -> the oldest trip in progress ends, like before, and the dock has no owner
#   - dashboard asks {"action":"show_code"} -> the claim code goes back on the screen
#   - operator: {"action":"assign","operator":"7777","rider":"<trip code or empty>"} sets or clears a dock's owner
#   - bay says RELOCK_TIMEOUT -> the rider never took it, the trip is cancelled (code free again)
#   - bay says TAMPER   -> alarm flag on for the dashboard + a message on the bay's oled
#   - dashboard asks {"action":"clear_alarm","code":"<owner's or operator code>"} -> bay gets {"cmd":"ALARM_OFF"}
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
import secrets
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

# valid rider codes: code -> rider name. the name shows up in the logs and, as a dock's owner, in its state for
# the dashboard (the code itself is never published). the dashboard's demo accounts are Alex (4821) and Sam (1234)
TRIP_CODES = {
    "4821": "Alex",
    "1234": "Sam",
    "2580": "rider D",
}
# operator codes: may unlock any dock, clear any alarm and assign owners. never start a trip
OPERATOR_CODES = {
    "7777": "operator",
}

CLAIM_WINDOW_S = 120      # after a RETURN, the rider has this long to type the code from the dock's screen
CLAIM_MAX_TRIES = 5       # wrong codes allowed per claim before it's locked (10 000 codes, 5 guesses)
PHOTO_MAX_CHARS = 300_000 # a parking photo (base64 jpeg) above this is refused. the dashboard sends about 60 KB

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
        "owner": None,          # trip code of the rider who claimed the vehicle in this dock (None = nobody)
        "claim": None,          # waiting claim after a RETURN: {"code": "4827", "expires": time, "tries": 0}
        "photo": False,         # is there a retained photo on dock/<id>/photo? (taken by the owner's phone)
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
        "owner": TRIP_CODES.get(b["owner"]) if b["owner"] else None,   # the owner's NAME, never their code
        "claim_pending": b["claim"] is not None,
    }
    client.publish(f"dock/{bay_id}/state", json.dumps(state), qos=1, retain=True)


def clear_photo(bay_id):
    # the parking photo belongs to the vehicle in the dock: once it's gone (or has a new owner), delete it.
    # publishing an empty retained message is how MQTT deletes a retained one
    b = bays.get(bay_id)
    if b is not None and b["photo"]:
        client.publish(f"dock/{bay_id}/photo", b"", qos=1, retain=True)
        b["photo"] = False
        log(f"{bay_id} parking photo cleared")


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

    prev_state = b["state"]
    b["state"] = data.get("state", b["state"])   # .get(key, default) = the value, or the default if it's missing
    b["occupied"] = bool(data.get("occupied", b["occupied"]))
    b["battery_v"] = data.get("battery_v", b["battery_v"])

    # a dock that just became empty belongs to nobody: forget its owner and any claim still waiting.
    # only on the change: a heartbeat sent just before the bay applied the LOCK still says AVAILABLE,
    # and must not wipe the claim that RETURN just started
    if b["state"] == "AVAILABLE" and prev_state != "AVAILABLE" and (b["owner"] or b["claim"]):
        b["owner"] = None
        b["claim"] = None
        clear_photo(bay_id)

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
            log(f"{bay_id} says REMOVED but nobody unlocked it from the server (manual or operator unlock?)")
        b["owner"] = None   # the vehicle left the dock
        b["claim"] = None
        clear_photo(bay_id)
        publish_state(bay_id)

    elif event == "RETURN":
        # a vehicle came back and the rider pressed the button. the event doesn't say who it is, so the
        # dock shows a claim code and the rider proves they're standing there by typing it into the app
        # (see "claim" in on_request). lock it in no matter what, the vehicle is docked
        send_cmd(bay_id, {"cmd": "LOCK"})
        start_claim(bay_id)
        publish_state(bay_id)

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
        if code in OPERATOR_CODES:
            log(f"unlock {bay_id} by the operator (no trip)")   # a support release, not a ride
        else:
            trips[code] = {"bay": bay_id, "rider": TRIP_CODES[code], "status": "unlocking", "since": time.time()}
            log(f"unlock {bay_id} for {TRIP_CODES[code]} (code {code})")
        send_cmd(bay_id, {"cmd": "UNLOCK"})
        reply(bay_id, {"action": "unlock", "ok": True})

    elif action == "claim":
        screen = str(data.get("code", ""))     # the 4 digits shown on the dock's screen
        rider = str(data.get("rider", ""))     # the rider's own trip code
        reason = why_not_claim(bay_id, screen, rider)
        if reason:
            log(f"claim {bay_id} by {rider!r} refused: {reason}")
            reply(bay_id, {"action": "claim", "ok": False, "reason": reason})
            return
        b = bays[bay_id]
        b["owner"] = rider
        b["claim"] = None
        name = TRIP_CODES[rider]
        if rider in trips and trips[rider]["status"] == "riding":
            t = trips.pop(rider)   # their ride ends here: this is the fix for "RETURN ends the oldest trip"
            log(f"trip ended: {name} (code {rider}) returned at {bay_id} after {(time.time() - t['since']) / 60:.1f} min")
        log(f"{bay_id} claimed by {name}: only their code can unlock it now")
        send_cmd(bay_id, {"cmd": "MSG", "text": f"parked: {name}"[:21]})   # replaces the code on the screen
        reply(bay_id, {"action": "claim", "ok": True})
        publish_state(bay_id)

    elif action == "show_code":
        b = bays.get(bay_id)
        if b is None or b["claim"] is None:
            reply(bay_id, {"action": "show_code", "ok": False, "reason": "no claim waiting at this dock"})
            return
        send_cmd(bay_id, {"cmd": "MSG", "text": f"CODE {b['claim']['code']}"})
        reply(bay_id, {"action": "show_code", "ok": True})

    elif action == "assign":
        # operator override: set (or clear, with an empty rider) who owns the vehicle in this dock
        b = bays.get(bay_id)
        op = str(data.get("operator", ""))
        rider = str(data.get("rider", ""))
        if op not in OPERATOR_CODES:
            reason = "operator code required"
        elif b is None:
            reason = "unknown bay"
        elif rider and rider not in TRIP_CODES:
            reason = "unknown rider"
        elif rider and any(x["owner"] == rider for i, x in bays.items() if i != bay_id):
            reason = "this rider already has a vehicle in another dock"
        else:
            reason = None
        if reason:
            log(f"assign {bay_id} refused: {reason}")
            reply(bay_id, {"action": "assign", "ok": False, "reason": reason})
            return
        if b["owner"] != (rider or None):
            clear_photo(bay_id)   # a different vehicle owner: the old photo isn't theirs
        b["owner"] = rider or None
        b["claim"] = None
        log(f"operator set the owner of {bay_id} to {TRIP_CODES.get(rider, 'nobody')}")
        reply(bay_id, {"action": "assign", "ok": True})
        publish_state(bay_id)

    elif action == "clear_alarm":
        b = bays.get(bay_id)
        who = str(data.get("code", ""))
        if not (who in OPERATOR_CODES or (b is not None and b["owner"] and who == b["owner"])):
            log(f"clear alarm on {bay_id} refused: only the owner or an operator can clear it")
            reply(bay_id, {"action": "clear_alarm", "ok": False, "reason": "only the owner or an operator can clear this alarm"})
            return
        if b is None or not b["alarm"]:
            # log refusals too, so a "nothing happened" in the dashboard always shows up here (nov 24 lesson)
            log(f"clear alarm on {bay_id} refused: no alarm on this bay")
            reply(bay_id, {"action": "clear_alarm", "ok": False, "reason": "no alarm on this bay"})
            return
        if not b["online"]:
            log(f"clear alarm on {bay_id} refused: bay is offline")
            reply(bay_id, {"action": "clear_alarm", "ok": False, "reason": "bay is offline"})
            return
        log(f"{'operator' if who in OPERATOR_CODES else TRIP_CODES[who]} cleared the alarm on {bay_id}")
        send_cmd(bay_id, {"cmd": "ALARM_OFF"})
        # the alarm flag goes off when the bay's next status says it's LOCKED again (see on_status)
        reply(bay_id, {"action": "clear_alarm", "ok": True})

    elif action == "photo":
        # the owner's phone sends a photo of the parked vehicle (a small jpeg as a data: url). we keep it
        # RETAINED on dock/<id>/photo so the operator sees it even after a reload. stands in for a dock camera
        b = bays.get(bay_id)
        who = str(data.get("code", ""))
        image = data.get("image", "")
        if b is None or not b["owner"] or who != b["owner"]:
            reason = "only the rider who parked here can add a photo"
        elif not isinstance(image, str) or not image.startswith("data:image/jpeg;base64,"):
            reason = "not a jpeg photo"
        elif len(image) > PHOTO_MAX_CHARS:
            reason = "photo too big"
        else:
            reason = None
        if reason:
            log(f"photo on {bay_id} refused: {reason}")
            reply(bay_id, {"action": "photo", "ok": False, "reason": reason})
            return
        client.publish(f"dock/{bay_id}/photo", json.dumps({"by": TRIP_CODES[who], "at": now_iso(), "image": image}), qos=1, retain=True)
        b["photo"] = True
        log(f"{TRIP_CODES[who]} added a parking photo at {bay_id} ({len(image) // 1024} KB)")
        reply(bay_id, {"action": "photo", "ok": True})

    else:
        log(f"request on {bay_id} refused: unknown action {action!r}")
        reply(bay_id, {"action": action, "ok": False, "reason": "unknown action"})


def start_claim(bay_id):
    # new random code for this dock, on its screen until claimed or CLAIM_WINDOW_S runs out.
    # secrets (not random) because the code is what stops someone else claiming your vehicle
    code = f"{secrets.randbelow(10000):04d}"
    bays[bay_id]["claim"] = {"code": code, "expires": time.time() + CLAIM_WINDOW_S, "tries": 0}
    bays[bay_id]["owner"] = None
    log(f"{bay_id} waiting for a claim (code on its screen) for {CLAIM_WINDOW_S} s")
    send_cmd(bay_id, {"cmd": "MSG", "text": f"CODE {code}"})


def why_not_claim(bay_id, screen, rider):
    # every rule for claiming a returned vehicle. returns the reason for the dashboard, or None if it's allowed
    b = bays.get(bay_id)
    if rider not in TRIP_CODES:
        return "unknown rider"
    if b is None:
        return "unknown bay"
    c = b["claim"]
    if c is None:
        return "no vehicle waiting to be claimed at this dock"
    if time.time() > c["expires"]:
        return "the code expired, ask for it again"
    if c["tries"] >= CLAIM_MAX_TRIES:
        return "too many wrong codes, ask an operator"
    if any(x["owner"] == rider for i, x in bays.items() if i != bay_id):
        return "you already have a vehicle in another dock"
    if screen != c["code"]:
        c["tries"] += 1
        return "wrong code"
    return None


def why_not_unlock(bay_id, code):
    # every rule for unlocking, in order. returns the reason for the dashboard, or None if it's allowed
    b = bays.get(bay_id)
    operator = code in OPERATOR_CODES
    if code not in TRIP_CODES and not operator:
        return "invalid code"
    if not operator and code in trips:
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
    if not operator and b["owner"] != code:
        # only the rider who claimed this vehicle may take it (the operator may always release it)
        return "this vehicle belongs to another rider" if b["owner"] else "nobody has claimed this vehicle yet"
    return None


def check_claims():
    # called about once a second from the main loop. a claim nobody finished in time expires: the oldest
    # trip in progress ends (the old behaviour) and the dock stays without an owner until an operator assigns one
    now = time.time()
    for bay_id, b in bays.items():
        if b["claim"] is not None and now > b["claim"]["expires"]:
            b["claim"] = None
            riding = [(t["since"], c) for c, t in trips.items() if t["status"] == "riding"]
            if riding:
                _, code = min(riding)
                t = trips.pop(code)
                log(f"claim at {bay_id} expired: ended the oldest trip ({t['rider']}, code {code})")
            else:
                log(f"claim at {bay_id} expired, nobody claimed the vehicle")
            send_cmd(bay_id, {"cmd": "MSG", "text": "unclaimed: see staff"})   # 20 chars, replaces the code
            publish_state(bay_id)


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
        check_claims()


if __name__ == "__main__":   # only run main() when this file is started directly, not when imported
    try:
        main()
    except KeyboardInterrupt:   # ctrl+c
        log("bye")
        client.disconnect()
