#!/usr/bin/env python3
"""AgentDeck status line for Claude Code (v1.4, PRD FR-15).

Claude Code runs this as its statusLine command with session JSON on stdin.
It prints a short line for the terminal ("Haiku 5.5 | 5h 42% | wk 18%") and,
when the JSON carries the plan's usage limits (rate_limits), sends them to
the AgentDeck hub so the device's usage ring stays current. Sending happens
at most once a minute, from a detached child, so the terminal never waits.
It never fails loudly: any error just prints the line without sending.

Installed by host/install.py (only when you have no statusLine of your own).
Standard library only.
"""
import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

SEND_EVERY_S = 60
LABELS = {"five_hour": "5h", "seven_day": "wk"}


def stamp_path():
    import agentdeck_hook as hook
    return os.path.join(os.path.dirname(hook.config_path()), "usage-sent")


def line_for(data):
    model = data.get("model") if isinstance(data.get("model"), dict) else {}
    parts = [str(model.get("display_name") or model.get("id") or "Claude")]
    limits = data.get("rate_limits") if isinstance(data.get("rate_limits"), dict) else {}
    for key in ("five_hour", "seven_day"):
        w = limits.get(key)
        if isinstance(w, dict) and isinstance(w.get("used_percentage"), (int, float)):
            parts.append("%s %d%%" % (LABELS[key], round(w["used_percentage"])))
    return " | ".join(parts)


def due(now=None):
    now = time.time() if now is None else now
    try:
        return now - os.path.getmtime(stamp_path()) >= SEND_EVERY_S
    except OSError:
        return True


def send(limits):
    import agentdeck_hook as hook
    cfg = hook.load_config()
    hubs = hook.hub_targets(cfg)
    if not hubs:
        return False
    try:
        with open(stamp_path(), "a"):
            os.utime(stamp_path(), None)
    except OSError:
        pass
    body = {"host": hook.host_name(), "rate_limits": limits}

    def post():
        for t in hubs:
            hook._quiet(hook.request, t, "POST", "/api/v1/usage", body,
                        connect_s=hook.HUB_CONNECT_S, total_s=hook.HUB_STATUS_TOTAL_S)

    if not hook.send_detached(post):
        post()
    return True


def main(stdin=None, stdout=None):
    stdin = stdin or sys.stdin
    stdout = stdout or sys.stdout
    try:
        data = json.loads(stdin.read() or "{}")
        if not isinstance(data, dict):
            data = {}
    except ValueError:
        data = {}
    stdout.write(line_for(data) + "\n")
    stdout.flush()
    limits = data.get("rate_limits")
    if isinstance(limits, dict) and limits and os.environ.get("AGENTDECK_DISABLE") != "1":
        try:
            if due():
                send(limits)
        except Exception:
            pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
