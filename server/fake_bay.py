# fake_bay.py - pretends to be a docking bay, so the server and dashboard can be tested without hardware.
# it copies the real bay's state machine (firmware bay_fsm.cpp) and speaks the exact same mqtt topics/json:
#   publishes dock/<id>/status (every 30 s + on every change) and dock/<id>/event
#   obeys dock/<id>/cmd: LOCK, UNLOCK, ALARM_ON, ALARM_OFF, MSG
#
# run:   python fake_bay.py            (pretends to be bay2)
#        python fake_bay.py bay1       (any bay id. don't use bay1 while the real bay1 is plugged in!)
# then type what the "rider" does (enter after each):
#   return        a vehicle is parked + the return button is pressed (only does something when AVAILABLE)
#   take          the rider takes the vehicle out (only does something when UNLOCKED)
#   shake         someone shakes the locked bay -> ALARM + TAMPER
#   battery 3.2   change the battery voltage it reports (try 3.2 for low battery, 0.7 for "unplugged")
#   status        send a status right now
#   offline       stop talking (no more heartbeats) to test the server's 60 s offline rule
#   online        start talking again
#   quit          exit
#
# it uses the same .env as server.py (same broker + login). its client id is different, so it can run
# next to the server without kicking it off

import json
import os
import queue
import sys
import threading
import time

import paho.mqtt.client as mqtt

HERE = os.path.dirname(os.path.abspath(__file__))


def load_env(path):
    # same tiny .env reader as server.py
    if not os.path.exists(path):
        return
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            name, value = line.split("=", 1)
            os.environ.setdefault(name.strip(), value.strip().strip('"'))


load_env(os.path.join(HERE, ".env"))
MQTT_HOST = os.environ.get("MQTT_HOST", "s5d81001.ala.us-east-1.emqxsl.com")
MQTT_PORT = int(os.environ.get("MQTT_PORT", "8883"))
MQTT_USER = os.environ.get("MQTT_USER", "server")
MQTT_PASSWORD = os.environ.get("MQTT_PASSWORD", "")
CA_CERT = os.environ.get("CA_CERT", os.path.join(HERE, "emqxsl-ca.crt"))

BAY_ID = sys.argv[1] if len(sys.argv) > 1 else "bay2"

# same timings as the firmware's config.h
HEARTBEAT_S = 30
UNLOCK_WINDOW_S = 30      # rider has 30 s to take the vehicle, then the bay locks itself again
TAMPER_REPEAT_S = 5       # TAMPER is resent every 5 s until the alarm is cleared
RETURN_REPLY_S = 10       # give up waiting for the server's LOCK after 10 s

# the fake bay's "hardware"
state = "AVAILABLE"
occupied = False
battery_v = 3.90
silent = False            # "offline" command: pretend the bay died
state_since = time.time()
last_heartbeat = time.time()   # the first status goes out when we connect, not before
last_tamper = 0.0
return_pending_since = None   # time of the RETURN while we wait for the server's LOCK

commands = queue.Queue()  # mqtt commands arrive on paho's thread, the main loop handles them (one thread touches the state)


def log(text):
    print(time.strftime("%H:%M:%S"), f"[{BAY_ID}]", text, flush=True)


def publish(kind, payload):
    if silent:
        return   # a dead bay says nothing
    client.publish(f"dock/{BAY_ID}/{kind}", json.dumps(payload), qos=0)
    log(f"UP   {kind} {payload}")


def send_status():
    global last_heartbeat
    publish("status", {"state": state, "occupied": occupied, "battery_v": round(battery_v, 2)})
    last_heartbeat = time.time()


def enter(new_state):
    # same as enterState() in the firmware: switch state, then tell the server right away
    global state, state_since, return_pending_since
    log(f"{state} -> {new_state}")
    state = new_state
    state_since = time.time()
    return_pending_since = None
    send_status()


def handle_cmd(cmd, text):
    # same rules as fsmCommand() in the firmware: each command only works from certain states
    if cmd == "LOCK" and state in ("AVAILABLE", "UNLOCKED"):
        enter("LOCKED")
    elif cmd == "UNLOCK" and state == "LOCKED":
        enter("UNLOCKED")
    elif cmd == "ALARM_ON" and state == "LOCKED":
        enter("ALARM")
    elif cmd == "ALARM_OFF" and state == "ALARM":
        enter("LOCKED")
    elif cmd == "MSG":
        log(f"OLED shows: {text[:21]!r}")   # the real oled fits 21 characters
    else:
        log(f"{cmd} ignored in {state}")


def handle_rider(line):
    # what you typed in the terminal
    global occupied, battery_v, silent, return_pending_since, last_tamper
    words = line.split()
    if not words:
        return
    what = words[0].lower()
    if what == "return":
        if state == "AVAILABLE":
            occupied = True
            publish("event", {"event": "RETURN"})
            return_pending_since = time.time()
            log("vehicle parked, waiting for the server's LOCK...")
        else:
            log(f"can't return in {state}")
    elif what == "take":
        if state == "UNLOCKED":
            occupied = False
            publish("event", {"event": "REMOVED"})
            enter("AVAILABLE")
        else:
            log(f"nothing to take in {state}")
    elif what == "shake":
        if state == "LOCKED":
            enter("ALARM")
            publish("event", {"event": "TAMPER"})
            last_tamper = time.time()
        else:
            log(f"tamper detection is only armed when LOCKED (now {state})")
    elif what == "battery" and len(words) == 2:
        battery_v = float(words[1])
        send_status()
    elif what == "status":
        send_status()
    elif what == "offline":
        silent = True
        log("pretending to be dead (no messages). the server should mark me offline after ~60 s")
    elif what == "online":
        silent = False
        log("back alive")
        send_status()
    elif what == "quit":
        raise SystemExit
    else:
        log("commands: return, take, shake, battery <volts>, status, offline, online, quit")


def tick():
    # the time-based parts of the state machine (fsmTick() in the firmware)
    global last_tamper, return_pending_since
    now = time.time()
    if state == "UNLOCKED" and now - state_since >= UNLOCK_WINDOW_S:
        publish("event", {"event": "RELOCK_TIMEOUT"})
        enter("LOCKED")
    if state == "ALARM" and now - last_tamper >= TAMPER_REPEAT_S:
        publish("event", {"event": "TAMPER"})
        last_tamper = now
    if return_pending_since and now - return_pending_since >= RETURN_REPLY_S:
        log("no LOCK from the server within 10 s, giving up on that return")
        return_pending_since = None
    if now - last_heartbeat >= HEARTBEAT_S:
        send_status()


# ---------------- mqtt ----------------
def on_connect(client, userdata, flags, reason_code, properties):
    if reason_code.is_failure:
        log(f"broker said no: {reason_code}")
        return
    log(f"connected, listening on dock/{BAY_ID}/cmd")
    client.subscribe(f"dock/{BAY_ID}/cmd", qos=1)
    commands.put(("_connected", ""))   # main loop sends a fresh status, like the real bay does on reconnect


def on_message(client, userdata, msg):
    try:
        data = json.loads(msg.payload.decode())
        commands.put((str(data.get("cmd", "")).upper(), str(data.get("text", ""))))
        log(f"DOWN cmd {data}")
    except (ValueError, AttributeError):
        log(f"bad command json: {msg.payload!r}")


client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=f"docklink-fake-{BAY_ID}", protocol=mqtt.MQTTv5)
client.username_pw_set(MQTT_USER, MQTT_PASSWORD)
if CA_CERT.lower() != "none":
    client.tls_set(ca_certs=CA_CERT)
client.on_connect = on_connect
client.on_message = on_message


def read_keyboard(lines):
    # input() blocks until you press enter, so it gets its own thread and hands each line to the main loop
    while True:
        try:
            lines.put(input())
        except EOFError:   # input closed (e.g. piped from a file that ended)
            lines.put("quit")
            return


def main():
    if not MQTT_PASSWORD:
        log("no MQTT_PASSWORD: copy .env.example to .env and fill it in")
        sys.exit(1)
    # loop_start() runs paho's network loop in a background thread and reconnects by itself
    client.connect(MQTT_HOST, MQTT_PORT, keepalive=30)
    client.loop_start()
    lines = queue.Queue()
    threading.Thread(target=read_keyboard, args=(lines,), daemon=True).start()   # daemon = dies with the program
    log("type: return, take, shake, battery <volts>, status, offline, online, quit")

    try:
        while True:
            while not commands.empty():
                cmd, text = commands.get()
                if cmd == "_connected":
                    send_status()
                else:
                    handle_cmd(cmd, text)
            while not lines.empty():
                handle_rider(lines.get())
            tick()
            time.sleep(0.05)   # 50 ms, same tick as the firmware
    except (SystemExit, KeyboardInterrupt):
        log("bye")
    finally:
        client.loop_stop()
        client.disconnect()


if __name__ == "__main__":
    main()
