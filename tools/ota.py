#!/usr/bin/env python3
"""Update AgentDeck firmware over Wi-Fi (PRD FR-9.1).

Uploads a built firmware image, then waits while you confirm on the device
(Y, or hold Install for 1 s). The device restarts into the new version and
keeps it once it has run healthily for 30 s; if the new version fails to start,
the device goes back to the old one and this tool reports "rolled back".

  python3 tools/ota.py                     # build with `pio run` first
  python3 tools/ota.py --env tdeck-badimage   # rollback test image
  python3 tools/ota.py --bin path/to/firmware.bin --version 1.0.1

The device URL and token come from ~/.agentdeck/config.json (written by
host/install.py) or --url / AGENTDECK_TOKEN. The token is never printed.
"""
import argparse
import configparser
import hashlib
import http.client
import json
import os
import sys
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
FIRMWARE = os.path.join(HERE, "..", "firmware")


def load_target(url_arg):
    url, token = url_arg, os.environ.get("AGENTDECK_TOKEN", "")
    path = os.environ.get("AGENTDECK_CONFIG") or os.path.expanduser("~/.agentdeck/config.json")
    try:
        with open(path) as f:
            cfg = json.load(f)
        t = next((t for t in cfg.get("targets", []) if isinstance(t, dict) and t.get("url")
                  and t.get("kind", "agentdeck") == "agentdeck"), {})  # the device, not a hub
        url = url or t.get("url")
        token = token or t.get("token", "")
    except (OSError, ValueError):
        pass
    if not url or not token:
        sys.exit("Need the device URL and token: run host/install.py, or pass --url and set AGENTDECK_TOKEN.")
    return url.rstrip("/"), token


def firmware_version(env):
    ini = configparser.ConfigParser(interpolation=None)
    ini.read(os.path.join(FIRMWARE, "platformio.ini"))
    v = ini.get("agentdeck", "version")
    return v + "-bad" if env == "tdeck-badimage" else v


class Device:
    def __init__(self, url, token):
        u = urllib.parse.urlparse(url)
        self.host, self.port = u.hostname, u.port or 80
        self.token = token

    def request(self, method, path, body=None, headers=None, timeout=10):
        conn = http.client.HTTPConnection(self.host, self.port, timeout=timeout)
        h = {"Authorization": "Bearer " + self.token}
        h.update(headers or {})
        conn.request(method, path, body=body, headers=h)
        resp = conn.getresponse()
        data = resp.read()
        conn.close()
        try:
            obj = json.loads(data) if data else None
        except ValueError:
            obj = None
        return resp.status, obj

    def health(self):
        try:
            status, obj = self.request("GET", "/api/v1/health", timeout=3)
            return obj if status == 200 else None
        except OSError:
            return None


def main():
    ap = argparse.ArgumentParser(description="Update AgentDeck firmware over Wi-Fi.")
    ap.add_argument("--env", default="tdeck", help="PlatformIO env whose build to send (default tdeck)")
    ap.add_argument("--bin", help="firmware image (default firmware/.pio/build/<env>/firmware.bin)")
    ap.add_argument("--version", help="version label (default from platformio.ini)")
    ap.add_argument("--url", help="device URL (default from ~/.agentdeck/config.json)")
    args = ap.parse_args()

    url, token = load_target(args.url)
    dev = Device(url, token)
    path = args.bin or os.path.join(FIRMWARE, ".pio", "build", args.env, "firmware.bin")
    version = args.version or firmware_version(args.env)
    with open(path, "rb") as f:
        image = f.read()
    md5 = hashlib.md5(image).hexdigest()

    before = dev.health()
    if not before:
        sys.exit("The device at %s isn't answering." % url)
    old = before.get("version")
    print("Device %s is running %s. Sending %s (%.2f MB)..." % (url, old, version, len(image) / 1048576))

    t0 = time.time()
    try:
        status, obj = dev.request("POST", "/api/v1/ota", body=image, timeout=120, headers={
            "Content-Type": "application/octet-stream",
            "X-Firmware-Version": version, "X-Firmware-MD5": md5})
    except OSError as e:
        sys.exit("Upload failed: %s" % e)
    if status == 401:
        sys.exit("The device rejected the token (401).")
    if status != 202:
        sys.exit("Upload rejected (HTTP %d): %s" % (status, (obj or {}).get("reason") or (obj or {}).get("error")))
    print("Uploaded and verified in %.1f s." % (time.time() - t0))
    print(">>> Confirm on the device: press Y, or hold Install for 1 s (2 minutes).")

    while True:
        time.sleep(2)
        try:
            status, obj = dev.request("GET", "/api/v1/ota", timeout=3)
        except OSError:
            break  # restarting
        state = (obj or {}).get("state")
        if state in ("declined", "failed"):
            sys.exit("Not installed: %s%s." % (state, (" (%s)" % obj["reason"]) if obj.get("reason") else ""))
        if state == "installing":
            print("Confirmed. Installing and restarting...")
            break

    # Wait for it to go away and come back, then watch the healthy check.
    deadline = time.time() + 240
    seen_new = False
    while time.time() < deadline:
        time.sleep(2)
        h = dev.health()
        if not h:
            continue
        running = h.get("version")
        if running == version:
            if not seen_new:
                print("Running %s; waiting for it to prove healthy..." % running)
                seen_new = True
            if not h.get("ota_pending_verify"):
                print("Done: %s installed and kept." % running)
                return 0
        elif h.get("ota_rolled_back_from") == version:
            print("ROLLED BACK: %s failed to start; the device is back on %s." % (version, running))
            return 2
    sys.exit("Timed out waiting for the device; check it and /api/v1/health.")


if __name__ == "__main__":
    sys.exit(main())
