#!/usr/bin/env python3
"""Stand-in for `claude -p` in relay tests. Behaviour via FAKE_CLAUDE_MODE:
replay (default) | hang | crash | slow. Records argv/env to FAKE_CLAUDE_LOG."""
import json
import os
import sys
import time

log = os.environ.get("FAKE_CLAUDE_LOG")
if log:
    with open(log, "a") as f:
        f.write(json.dumps({"argv": sys.argv[1:], "pid": os.getpid(), "cwd": os.getcwd(),
                            "token": os.environ.get("CLAUDE_CODE_OAUTH_TOKEN"),
                            "agentdeck_disable": os.environ.get("AGENTDECK_DISABLE")}) + "\n")
mode = os.environ.get("FAKE_CLAUDE_MODE", "replay")
if mode == "hang":
    time.sleep(3600)
if mode == "crash":
    sys.stderr.write("Error: session not found\n")
    sys.exit(1)
here = os.path.dirname(os.path.abspath(__file__))
for line in open(os.path.join(here, "fixtures", "claude_stream.jsonl")):
    sys.stdout.write(line)
    sys.stdout.flush()
    if mode == "slow":
        time.sleep(0.05)
