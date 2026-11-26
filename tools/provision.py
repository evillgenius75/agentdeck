#!/usr/bin/env python3
"""Add a Wi-Fi network to an AgentDeck over USB serial.

Prompts for the SSID and password (password input is hidden), sends them to
the device's serial console, and prints the device URL and API token.

Usage: python3 tools/provision.py [--port /dev/ttyACM0]
Requires pyserial (pip install pyserial).
"""
import argparse
import getpass
import json
import sys
import time

try:
    import serial  # type: ignore
except ImportError:
    sys.exit("pyserial is required: pip install pyserial")


def command(port, payload, timeout=5.0):
    port.reset_input_buffer()
    # Leading newline terminates any partial line already in the device's buffer.
    port.write(("\n" + json.dumps(payload) + "\n").encode())
    deadline = time.time() + timeout
    buf = b""
    while time.time() < deadline:
        buf += port.read(256)
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            text = line.decode(errors="replace").strip()
            if text.startswith("@@ "):
                return json.loads(text[3:])
    raise TimeoutError("no reply from device (is the firmware running?)")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", default="/dev/ttyACM0")
    args = ap.parse_args()

    # Leave DTR/RTS at their defaults (both asserted). Driving DTR low while
    # RTS is high is the ESP32-S3 USB reset sequence and reboots the board.
    port = serial.Serial(args.port, 115200, timeout=0.2)

    ssid = input("Wi-Fi network name (SSID): ").strip()
    if not ssid:
        sys.exit("SSID is required")
    psk = getpass.getpass("Wi-Fi password (blank for open network): ")

    r = command(port, {"cmd": "wifi_add", "ssid": ssid, "psk": psk})
    if not r.get("ok"):
        sys.exit(f"device refused: {r.get('error')}")
    print("Saved. Connecting...")

    for _ in range(30):
        time.sleep(1)
        info = command(port, {"cmd": "info"})
        if info.get("ip"):
            print(f"Connected: http://{info['hostname']}.local:{info['port']}  (ip {info['ip']})")
            print(f"API token: {info['token']}")
            return
    print("Not connected yet; check the device screen. The network is saved and it will keep retrying.")


if __name__ == "__main__":
    main()
