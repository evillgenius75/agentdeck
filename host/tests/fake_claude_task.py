#!/usr/bin/env python3
"""Stand-in for `claude -p --output-format json` in task tests."""
import json, os, sys, time
log = os.environ.get("FAKE_TASK_LOG")
if log:
    with open(log, "a") as f:
        f.write(json.dumps({"argv": sys.argv[1:], "cwd": os.getcwd(),
                            "agentdeck_config": os.environ.get("AGENTDECK_CONFIG"),
                            "disable": os.environ.get("AGENTDECK_DISABLE"),
                            "project": os.environ.get("AGENTDECK_PROJECT"),
                            "host": os.environ.get("AGENTDECK_HOST")}) + "\n")
mode = os.environ.get("FAKE_TASK_MODE", "ok")
if mode == "sleep":
    time.sleep(60)
if mode == "fail":
    sys.stderr.write("something broke\n")
    print(json.dumps({"type": "result", "subtype": "error_during_execution", "is_error": True, "result": ""}))
    sys.exit(1)
print(json.dumps({"type": "result", "subtype": "success", "is_error": False,
                  "result": "Added a test for X.\nAll   tests pass."}))
