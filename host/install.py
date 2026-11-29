#!/usr/bin/env python3
"""Install the AgentDeck hook for Claude Code (PRD HI-4).

  1. Copies agentdeck_hook.py to ~/.agentdeck/
  2. Asks for the device URL and pairing token (shown on the device: S, Pairing
     token) and checks that the device answers and accepts the token.
  3. Writes ~/.agentdeck/config.json (mode 600).
  4. Merges hook entries into ~/.claude/settings.json without touching other
     hooks: shows the diff, asks before writing, and keeps a backup.

Run it again to change the URL/token; it updates its own entries in place.
Undo with uninstall.py.

Hub (v1.1): `install.py --hub` instead points the hook at the relay on your
server (asks for its URL and a hook token from `agentdeck_relay.py add-hook
NAME`), so the device gets cards and approvals on any network. A LAN device
target is kept but unused while a hub is set; `--remove-hub` goes back to it.

Usage: python3 host/install.py [--hub | --remove-hub] [--url URL] [--token TOKEN] [--yes] [--dry-run]
Python 3.9+, standard library only.
"""
import argparse
import difflib
import getpass
import json
import os
import shutil
import stat
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
HOOK_NAME = "agentdeck_hook.py"
MARKER = HOOK_NAME  # our hook commands are recognised by this file name

STATUS_EVENTS = ["SessionStart", "UserPromptSubmit", "PreToolUse", "PostToolUse", "PostToolUseFailure",
                 "Notification", "Stop", "StopFailure", "SessionEnd"]
STATUS_TIMEOUT_S = 5
DEFAULT_URL = "http://agentdeck.local:8080"
DEFAULT_APPROVAL_TIMEOUT_S = 60


def home():
    return os.environ.get("AGENTDECK_HOME") or os.path.expanduser("~")


def agentdeck_dir():
    return os.path.join(home(), ".agentdeck")


def claude_settings_path():
    return os.path.join(home(), ".claude", "settings.json")


def hook_command(python, hook_path):
    return '"%s" "%s"' % (python, hook_path)


def is_ours(hook):
    return isinstance(hook, dict) and MARKER in str(hook.get("command", ""))


def desired_hooks(command, approval_timeout_s):
    """Event -> our hook entry."""
    out = {e: {"type": "command", "command": command, "timeout": STATUS_TIMEOUT_S} for e in STATUS_EVENTS}
    # Must outlast the device-side approval timeout plus the hook's grace.
    out["PermissionRequest"] = {"type": "command", "command": command, "timeout": approval_timeout_s + 30}
    return out


def merge_hooks(settings, command, approval_timeout_s):
    """Return a new settings dict with our hooks added or updated. Other hooks
    and settings are left exactly as they were."""
    new = json.loads(json.dumps(settings))  # deep copy
    hooks = new.get("hooks")
    if hooks is None:
        hooks = new["hooks"] = {}
    if not isinstance(hooks, dict):
        raise ValueError('"hooks" in settings.json is not an object; not touching it')
    for event, entry in desired_hooks(command, approval_timeout_s).items():
        groups = hooks.get(event)
        if groups is None:
            groups = hooks[event] = []
        if not isinstance(groups, list):
            raise ValueError('"hooks.%s" in settings.json is not a list; not touching it' % event)
        found = False
        for g in groups:
            if not isinstance(g, dict) or not isinstance(g.get("hooks"), list):
                continue
            for i, h in enumerate(g["hooks"]):
                if is_ours(h):
                    if not found:
                        g["hooks"][i] = dict(entry)
                        found = True
        if not found:
            groups.append({"hooks": [dict(entry)]})
    return new


def remove_hooks(settings):
    """Return a new settings dict with only our hook entries removed (empty
    groups/events left behind by that are dropped too)."""
    new = json.loads(json.dumps(settings))
    hooks = new.get("hooks")
    if not isinstance(hooks, dict):
        return new
    for event in list(hooks.keys()):
        groups = hooks[event]
        if not isinstance(groups, list):
            continue
        kept_groups = []
        for g in groups:
            if isinstance(g, dict) and isinstance(g.get("hooks"), list):
                had = len(g["hooks"])
                g["hooks"] = [h for h in g["hooks"] if not is_ours(h)]
                if had and not g["hooks"]:
                    continue  # the group only held our hook
            kept_groups.append(g)
        if kept_groups:
            hooks[event] = kept_groups
        else:
            del hooks[event]
    if not hooks:
        del new["hooks"]
    return new


def load_settings(path):
    if not os.path.exists(path):
        return {}
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    if not text.strip():
        return {}
    data = json.loads(text)  # raises on malformed JSON: we never overwrite it
    if not isinstance(data, dict):
        raise ValueError("%s is not a JSON object" % path)
    return data


def dumps(settings):
    return json.dumps(settings, indent=2, ensure_ascii=False) + "\n"


def show_diff(path, old, new):
    a = dumps(old).splitlines(keepends=True) if old else []
    b = dumps(new).splitlines(keepends=True)
    diff = "".join(difflib.unified_diff(a, b, path + " (current)", path + " (new)"))
    print(diff if diff else "(no changes)")
    return bool(diff)


def write_settings(path, old_exists, new):
    """Back up the current file, then write atomically. Returns the backup path."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    backup = None
    if old_exists:
        backup = "%s.agentdeck-backup-%s" % (path, time.strftime("%Y%m%d-%H%M%S"))
        shutil.copy2(path, backup)
    tmp = path + ".agentdeck-tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(dumps(new))
    if old_exists:
        try:
            shutil.copymode(path, tmp)
        except OSError:
            pass
    os.replace(tmp, path)
    return backup


def confirm(prompt, assume_yes):
    if assume_yes:
        return True
    return input(prompt + " [y/N] ").strip().lower() in ("y", "yes")


def check_device(url, token):
    """Returns (ok, message). Uses the hook's own HTTP client."""
    sys.path.insert(0, HERE)
    import agentdeck_hook as hook  # noqa: E402
    target = {"url": url, "token": token}
    try:
        st, health = hook.request(target, "GET", "/api/v1/health", connect_s=4.0, total_s=8.0)
    except Exception as e:
        return False, "device not reachable at %s (%s)" % (url, e)
    if st != 200:
        return False, "health check returned HTTP %s" % st
    try:
        st2, _ = hook.request(target, "GET", "/api/v1/sessions", connect_s=4.0, total_s=8.0)
    except Exception as e:
        return False, "token check failed (%s)" % e
    if st2 != 200:
        return False, "the device rejected the token (HTTP %s)" % st2
    version = health.get("version") if isinstance(health, dict) else "?"
    return True, "device %s answered (firmware %s), token accepted" % (url, version)


def read_existing_config():
    path = os.path.join(agentdeck_dir(), "config.json")
    try:
        with open(path, "r", encoding="utf-8") as f:
            cfg = json.load(f)
        return cfg if isinstance(cfg, dict) else {}
    except (OSError, ValueError):
        return {}


def save_config(cfg):
    os.makedirs(agentdeck_dir(), mode=0o700, exist_ok=True)   # SEC-9: private
    os.chmod(agentdeck_dir(), 0o700)
    path = os.path.join(agentdeck_dir(), "config.json")
    tmp = path + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        json.dump(cfg, f, indent=2)
        f.write("\n")
    os.chmod(tmp, 0o600)
    os.replace(tmp, path)
    return path


def write_config(url, token, existing, kind="agentdeck"):
    cfg = dict(existing)
    targets = [t for t in cfg.get("targets", []) if isinstance(t, dict)]
    # Replace the first target of this kind; keep any others (e.g. a Pi Zero).
    idx = next((i for i, t in enumerate(targets) if t.get("kind", "agentdeck") == kind), None)
    entry = {"url": url, "token": token}
    if kind != "agentdeck":
        entry["kind"] = kind
    if idx is None:
        # A LAN device goes first (tools/ota.py and soak.py use it); a hub goes last.
        if kind == "agentdeck":
            targets.insert(0, entry)
        else:
            targets.append(entry)
    else:
        targets[idx] = dict(targets[idx], **entry)
    cfg["targets"] = targets
    cfg.setdefault("approval_timeout_s", DEFAULT_APPROVAL_TIMEOUT_S)
    return save_config(cfg), cfg


STATUSLINE_NAME = "agentdeck_statusline.py"


def merge_statusline(settings, command):
    """v1.4: use the AgentDeck status line (it feeds the device's usage ring)
    unless you already have a status line of your own; ours is updated in place."""
    new = json.loads(json.dumps(settings))
    cur = new.get("statusLine")
    if cur is None or (isinstance(cur, dict) and STATUSLINE_NAME in str(cur.get("command", ""))):
        new["statusLine"] = {"type": "command", "command": command}
    return new


def remove_statusline(settings):
    new = json.loads(json.dumps(settings))
    cur = new.get("statusLine")
    if isinstance(cur, dict) and STATUSLINE_NAME in str(cur.get("command", "")):
        del new["statusLine"]
    return new


def install_hook_file():
    os.makedirs(agentdeck_dir(), mode=0o700, exist_ok=True)   # SEC-9: private
    os.chmod(agentdeck_dir(), 0o700)
    dst = os.path.join(agentdeck_dir(), HOOK_NAME)
    shutil.copy2(os.path.join(HERE, HOOK_NAME), dst)
    os.chmod(dst, os.stat(dst).st_mode | stat.S_IXUSR)
    sl = os.path.join(agentdeck_dir(), STATUSLINE_NAME)
    shutil.copy2(os.path.join(HERE, STATUSLINE_NAME), sl)
    os.chmod(sl, os.stat(sl).st_mode | stat.S_IXUSR)
    return dst


def main(argv=None):
    ap = argparse.ArgumentParser(description="Install the AgentDeck hook for Claude Code.")
    ap.add_argument("--url", help="device URL (default %s)" % DEFAULT_URL)
    ap.add_argument("--token", help="pairing token (shown on the device); '-' reads it from stdin. "
                                    "Without it you're asked, which keeps it out of ps and shell history")
    ap.add_argument("--yes", action="store_true", help="don't ask before writing settings.json")
    ap.add_argument("--dry-run", action="store_true", help="show what would change; write nothing")
    ap.add_argument("--skip-check", action="store_true", help="don't contact the device")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--hub", action="store_true", help="report through the relay hub on your server (v1.1)")
    mode.add_argument("--remove-hub", action="store_true", help="stop using the hub; back to the LAN device")
    args = ap.parse_args(argv)

    existing = read_existing_config()
    if args.remove_hub:
        targets = [t for t in existing.get("targets", []) if isinstance(t, dict)]
        kept = [t for t in targets if t.get("kind") != "hub"]
        if len(kept) == len(targets):
            print("No hub configured; nothing to do.")
            return 0
        if args.dry_run:
            print("(dry run) would remove the hub target")
            return 0
        print("Removed the hub. Wrote %s" % save_config(dict(existing, targets=kept)))
        return 0
    kind = "hub" if args.hub else "agentdeck"
    prev = next((t for t in existing.get("targets", []) if isinstance(t, dict)
                 and t.get("kind", "agentdeck") == kind), {})
    url = args.url
    if not url:
        default = prev.get("url") or ("" if args.hub else DEFAULT_URL)
        what = "Hub URL (your relay, e.g. https://server.tailnet.ts.net)" if args.hub else "Device URL"
        url = (input("%s [%s]: " % (what, default)).strip() if not args.yes else "") or default
    if not url:
        print("A hub URL is required.")
        return 2
    if args.hub and not url.startswith("https://"):
        print("The hub URL must start with https:// (the token crosses the internet).")
        return 2
    token = args.token
    if token == "-":
        token = sys.stdin.readline().strip()
    if not token:
        if prev.get("token") and args.yes:
            token = prev["token"]
        else:
            hint = " (Enter keeps the current one)" if prev.get("token") else ""
            what = ("Hook token (on the server: agentdeck_relay.py add-hook NAME)" if args.hub
                    else "Pairing token from the device")
            token = getpass.getpass("%s%s: " % (what, hint)).strip() or prev.get("token", "")
    if not token:
        print("A hook token is required (on the server: agentdeck_relay.py add-hook NAME)." if args.hub
              else "A pairing token is required (on the device: S, then Pairing token).")
        return 2

    if not args.skip_check:
        ok, msg = check_device(url, token)
        print(("OK: " if ok else "WARNING: ") + msg)
        if not ok and not confirm("Install anyway?", args.yes):
            return 1

    settings_path = claude_settings_path()
    try:
        old = load_settings(settings_path)
    except (ValueError, OSError) as e:
        print("Can't read %s: %s\nFix it (or move it aside) and run install.py again. Nothing was changed." % (settings_path, e))
        return 1

    hook_path = os.path.join(agentdeck_dir(), HOOK_NAME)
    approval_timeout = int(existing.get("approval_timeout_s", DEFAULT_APPROVAL_TIMEOUT_S))
    new = merge_hooks(old, hook_command(sys.executable, hook_path), approval_timeout)
    new = merge_statusline(new, hook_command(sys.executable, os.path.join(agentdeck_dir(), STATUSLINE_NAME)))
    if isinstance(old.get("statusLine"), dict) and STATUSLINE_NAME not in str(old["statusLine"].get("command", "")):
        print("Note: you have your own statusLine, so the device's usage ring won't update from this computer.")

    print("\nChanges to %s:" % settings_path)
    changed = show_diff(settings_path, old, new)
    if args.dry_run:
        print("\n(dry run: nothing written)")
        return 0

    dst = install_hook_file()
    cfg_path, _ = write_config(url, token, existing, kind)
    print("Installed %s\nWrote %s (mode 600)" % (dst, cfg_path))

    if changed:
        if not confirm("Write these changes to %s?" % settings_path, args.yes):
            print("settings.json not changed. The hook files are installed; run install.py again to add the hooks.")
            return 1
        backup = write_settings(settings_path, os.path.exists(settings_path), new)
        print("Updated %s%s" % (settings_path, " (backup: %s)" % backup if backup else ""))
    print("\nDone. New Claude Code sessions will report to AgentDeck. Undo with: python3 host/uninstall.py")
    return 0


if __name__ == "__main__":
    sys.exit(main())
