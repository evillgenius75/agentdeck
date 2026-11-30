#!/usr/bin/env python3
"""Stand-in for `claude -p --output-format stream-json --verbose` in task tests."""
import json, os, shlex, sys, time
log = os.environ.get("FAKE_TASK_LOG")


def hook_flag(flag):
    """v1.5.0: the card's labels ride on the hook's command line (--project/--host)."""
    try:
        s = json.loads(sys.argv[sys.argv.index("--settings") + 1])
        cmd = shlex.split(s["hooks"]["PermissionRequest"][0]["hooks"][0]["command"])
        return cmd[cmd.index(flag) + 1]
    except (ValueError, KeyError, IndexError):
        return None


if log:
    with open(log, "a") as f:
        f.write(json.dumps({"argv": sys.argv[1:], "cwd": os.getcwd(),
                            "agentdeck_config": os.environ.get("AGENTDECK_CONFIG"),
                            "disable": os.environ.get("AGENTDECK_DISABLE"),
                            "project": hook_flag("--project"),
                            "host": hook_flag("--host"),
                            "env_project": os.environ.get("AGENTDECK_PROJECT")}) + "\n")
mode = os.environ.get("FAKE_TASK_MODE", "ok")
if mode == "sleep":
    time.sleep(60)
if mode == "fail":
    sys.stderr.write("something broke\n")
    print(json.dumps({"type": "result", "subtype": "error_during_execution", "is_error": True, "result": ""}))
    sys.exit(1)
print(json.dumps({"type": "system", "subtype": "init"}))
print(json.dumps({"type": "rate_limit_event", "rate_limit_info": {"unifiedWindows": {
    "five_hour": {"utilization": 0.25, "resetsAt": 1795984800},
    "seven_day": {"utilization": 0.42, "resetsAt": 1796101200}}}}))
reply = "Added a test for X.\nAll   tests pass."
if mode == "long":   # ~20 KB with multi-byte characters, so pages must not split them
    reply = "".join("Line %03d: caf\u00e9 \u2713 detail detail detail detail detail\n" % i for i in range(300))
print(json.dumps({"type": "result", "subtype": "success", "is_error": False, "result": reply}))
