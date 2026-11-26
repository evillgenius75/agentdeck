#!/usr/bin/env python3
"""Interactive M3 check: plays each alert, quiet hours and screen power on an
AgentDeck over USB serial, and asks you to confirm what you saw and heard.

Usage: python3 tools/alert_test.py [--port /dev/ttyACM0]
Requires pyserial. Restores the device's settings when it finishes.
"""
import argparse
import json
import sys
import time

try:
    import serial  # type: ignore
except ImportError:
    sys.exit("pyserial is required: pip install pyserial")


class Dev:
    def __init__(self, port):
        # Default DTR/RTS: driving DTR low with RTS high resets the ESP32-S3.
        self.p = serial.Serial(port, 115200, timeout=0.2)
        time.sleep(0.3)

    def cmd(self, payload):
        self.p.reset_input_buffer()
        self.p.write(("\n" + json.dumps(payload) + "\n").encode())
        deadline, buf = time.time() + 4, b""
        while time.time() < deadline:
            buf += self.p.read(256)
            i = buf.find(b"@@ {")
            if i >= 0 and b"\n" in buf[i:]:
                return json.loads(buf[i + 3:].split(b"\n")[0])
        raise TimeoutError("no reply from device")


results = []


def ask(what):
    ans = input(f"  -> {what} [y/n] ").strip().lower()
    results.append((what, ans.startswith("y")))


def clock(m):
    return f"{(m // 60) % 24:02d}:{m % 60:02d}"


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", default="/dev/ttyACM0")
    args = ap.parse_args()
    d = Dev(args.port)
    info = d.cmd({"cmd": "info"})
    saved = {k: info[k] for k in ("volume", "quiet_start_min", "quiet_end_min", "brightness", "screen_timeout_s")}
    print(f"Device {info['version']}  volume={info['volume']}  muted={info['muted']}  quiet_now={info['quiet_now']}")
    if info["muted"]:
        print("Device is muted (M). Press M on the device to unmute, then rerun.")
        return
    d.cmd({"cmd": "set", "volume": "medium" if info["volume"] == "off" else info["volume"], "quiet_off": True})

    try:
        print("\n1. Alert tones and border flash. Watch and listen to the device.")
        for kind, expect in [
            ("waiting", "two short beeps AND an amber flashing border"),
            ("approval", "three rising beeps AND a red flashing border"),
            ("done", "one soft chime, no flashing border"),
            ("error", "one low tone, no flashing border"),
        ]:
            input(f"  Press Enter to play '{kind}'...")
            r = d.cmd({"cmd": "alert", "kind": kind})
            print(f"  ({r.get('source')} sound)")
            time.sleep(1.5)
            ask(f"{kind}: {expect}?")
            d.p.write(b"")  # keep the port open

        print("\n2. Quiet hours (FR-5.4).")
        m = info.get("minute_of_day")
        if m is None:
            print("  Device clock isn't synced; skipping quiet-hours check.")
        else:
            d.cmd({"cmd": "set", "quiet_start": clock(m - 1), "quiet_end": clock(m + 60)})
            print(f"  Quiet hours set to {clock(m - 1)}-{clock(m + 60)} (device local time). A grey mute icon should show.")
            input("  Press Enter to play 'waiting' during quiet hours...")
            d.cmd({"cmd": "alert", "kind": "waiting"})
            time.sleep(1.5)
            ask("silent, but the amber border still flashed?")
            d.cmd({"cmd": "set", "quiet_off": True})

        print("\n3. Screen power (NFR-10). Screen timeout temporarily set to 45 s.")
        d.cmd({"cmd": "set", "screen_timeout_s": 45})
        input("  Touch the trackball once, then don't touch the device. Press Enter here to start timing...")
        t0 = time.time()
        for target, label in [(30, "dims"), (45, "turns off")]:
            while time.time() - t0 < target + 2:
                print(f"\r  {int(time.time() - t0):2d}s ", end="", flush=True)
                time.sleep(0.5)
            print()
            ask(f"at ~{target}s the screen {label}?")
        input("  Screen is off. Press Enter to fire a 'done' alert...")
        d.cmd({"cmd": "alert", "kind": "done"})
        time.sleep(1)
        ask("the screen woke at full brightness (brighter than normal)?")
        print("  Wait for it to turn off again (~45 s), then roll the trackball once.")
        ask("the screen woke, and that first move did NOT move the selection or change screens?")
    finally:
        d.cmd({"cmd": "set", "volume": saved["volume"], "brightness": saved["brightness"],
               "screen_timeout_s": saved["screen_timeout_s"]})
        if saved["quiet_start_min"] >= 0 and saved["quiet_end_min"] >= 0:
            d.cmd({"cmd": "set", "quiet_start": clock(saved["quiet_start_min"]), "quiet_end": clock(saved["quiet_end_min"])})
        else:
            d.cmd({"cmd": "set", "quiet_off": True})
        print("\nSettings restored.")

    print("\nResults:")
    for what, ok in results:
        print(f"  [{'PASS' if ok else 'FAIL'}] {what}")
    sys.exit(0 if all(ok for _, ok in results) else 1)


if __name__ == "__main__":
    main()
