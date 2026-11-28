#!/usr/bin/env python3
"""Remove the AgentDeck hook entries from ~/.claude/settings.json (PRD HI-4).

Only entries whose command runs agentdeck_hook.py are removed; every other
hook and setting is left as it was. Shows the diff, asks first and keeps a
backup. With --purge it also deletes ~/.agentdeck (hook, config, logs).

Usage: python3 host/uninstall.py [--yes] [--dry-run] [--purge]
"""
import argparse
import os
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import install  # noqa: E402


def main(argv=None):
    ap = argparse.ArgumentParser(description="Remove the AgentDeck hook from Claude Code.")
    ap.add_argument("--yes", action="store_true", help="don't ask before writing")
    ap.add_argument("--dry-run", action="store_true", help="show what would change; write nothing")
    ap.add_argument("--purge", action="store_true", help="also delete ~/.agentdeck")
    args = ap.parse_args(argv)

    path = install.claude_settings_path()
    try:
        old = install.load_settings(path)
    except (ValueError, OSError) as e:
        print("Can't read %s: %s. Nothing was changed." % (path, e))
        return 1
    new = install.remove_statusline(install.remove_hooks(old))
    print("Changes to %s:" % path)
    changed = install.show_diff(path, old, new) if os.path.exists(path) else False
    if args.dry_run:
        print("(dry run: nothing written)")
        return 0
    if changed:
        if not install.confirm("Write these changes?", args.yes):
            print("Nothing changed.")
            return 1
        backup = install.write_settings(path, True, new)
        print("Updated %s (backup: %s)" % (path, backup))
    if args.purge and os.path.isdir(install.agentdeck_dir()):
        if install.confirm("Delete %s?" % install.agentdeck_dir(), args.yes):
            shutil.rmtree(install.agentdeck_dir())
            print("Deleted %s" % install.agentdeck_dir())
    print("Done.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
