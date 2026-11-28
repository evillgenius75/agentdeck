"""Tests for host/install.py and host/uninstall.py (settings.json merge)."""
import json
import os
import stat
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import install  # noqa: E402
import uninstall  # noqa: E402
from test_hook import TOKEN, FakeDeck  # noqa: E402

CMD = '"/usr/bin/python3" "/home/u/.agentdeck/agentdeck_hook.py"'

EXISTING = {
    "model": "opusplan",
    "permissions": {"allow": ["Bash(git status)"]},
    "hooks": {
        "PreToolUse": [{"matcher": "Bash", "hooks": [{"type": "command", "command": "~/bin/guard.sh"}]}],
        "Stop": [{"hooks": [{"type": "command", "command": "notify-send done"}]}],
    },
}


def test_merge_into_empty():
    new = install.merge_hooks({}, CMD, 60)
    assert set(new["hooks"]) == set(install.STATUS_EVENTS) | {"PermissionRequest"}
    assert new["hooks"]["PermissionRequest"] == [{"hooks": [{"type": "command", "command": CMD, "timeout": 90}]}]
    assert new["hooks"]["Stop"][0]["hooks"][0]["timeout"] == 5


def test_merge_keeps_existing_hooks_and_settings():
    new = install.merge_hooks(EXISTING, CMD, 60)
    assert new["model"] == "opusplan" and new["permissions"] == EXISTING["permissions"]
    pre = new["hooks"]["PreToolUse"]
    assert pre[0] == EXISTING["hooks"]["PreToolUse"][0]          # untouched, first
    assert pre[1]["hooks"][0]["command"] == CMD                   # ours appended
    assert new["hooks"]["Stop"][0] == EXISTING["hooks"]["Stop"][0]
    assert EXISTING["hooks"]["PreToolUse"][0]["hooks"][0]["command"] == "~/bin/guard.sh"  # input not mutated


def test_merge_is_idempotent_and_updates_in_place():
    once = install.merge_hooks(EXISTING, CMD, 60)
    twice = install.merge_hooks(once, CMD, 60)
    assert once == twice
    other = install.merge_hooks(once, '"/opt/py" "/x/agentdeck_hook.py"', 120)
    pr = other["hooks"]["PermissionRequest"]
    assert len(pr) == 1 and pr[0]["hooks"][0]["timeout"] == 150 and "/opt/py" in pr[0]["hooks"][0]["command"]


def test_remove_only_ours():
    merged = install.merge_hooks(EXISTING, CMD, 60)
    assert install.remove_hooks(merged) == EXISTING
    assert install.remove_hooks(install.merge_hooks({}, CMD, 60)) == {}


def test_remove_keeps_shared_group_members():
    s = {"hooks": {"Stop": [{"hooks": [{"type": "command", "command": "a"},
                                       {"type": "command", "command": CMD}]}]}}
    assert install.remove_hooks(s) == {"hooks": {"Stop": [{"hooks": [{"type": "command", "command": "a"}]}]}}


def test_merge_refuses_odd_shapes():
    with pytest.raises(ValueError):
        install.merge_hooks({"hooks": []}, CMD, 60)
    with pytest.raises(ValueError):
        install.merge_hooks({"hooks": {"Stop": {}}}, CMD, 60)


@pytest.fixture
def home(tmp_path, monkeypatch):
    monkeypatch.setenv("AGENTDECK_HOME", str(tmp_path))
    monkeypatch.delenv("AGENTDECK_URL", raising=False)
    monkeypatch.delenv("AGENTDECK_TOKEN", raising=False)
    return tmp_path


def settings_file(home):
    return home / ".claude" / "settings.json"


def test_install_on_clean_machine(home):
    deck = FakeDeck()
    try:
        assert install.main(["--url", deck.url, "--token", TOKEN, "--yes"]) == 0
    finally:
        deck.close()
    s = json.loads(settings_file(home).read_text())
    cmd = s["hooks"]["PermissionRequest"][0]["hooks"][0]["command"]
    assert str(home / ".agentdeck" / "agentdeck_hook.py") in cmd
    assert (home / ".agentdeck" / "agentdeck_hook.py").exists()
    cfg_path = home / ".agentdeck" / "config.json"
    cfg = json.loads(cfg_path.read_text())
    assert cfg["targets"][0] == {"url": deck.url, "token": TOKEN}
    assert stat.S_IMODE(os.stat(cfg_path).st_mode) == 0o600
    assert not list((home / ".claude").glob("*.agentdeck-backup-*"))  # nothing to back up


def test_install_keeps_existing_hooks_and_backs_up(home):
    settings_file(home).parent.mkdir(parents=True)
    settings_file(home).write_text(json.dumps(EXISTING, indent=2))
    assert install.main(["--url", "http://x:1", "--token", TOKEN, "--yes", "--skip-check"]) == 0
    s = json.loads(settings_file(home).read_text())
    assert s["hooks"]["PreToolUse"][0] == EXISTING["hooks"]["PreToolUse"][0]
    assert s["model"] == "opusplan"
    backups = list((home / ".claude").glob("settings.json.agentdeck-backup-*"))
    assert len(backups) == 1 and json.loads(backups[0].read_text()) == EXISTING
    # Re-running changes nothing and makes no new backup.
    assert install.main(["--url", "http://x:1", "--token", TOKEN, "--yes", "--skip-check"]) == 0
    assert len(list((home / ".claude").glob("settings.json.agentdeck-backup-*"))) == 1


def test_install_keeps_other_targets(home):
    (home / ".agentdeck").mkdir()
    (home / ".agentdeck" / "config.json").write_text(json.dumps(
        {"targets": [{"url": "http://old:8080", "token": "old"}, {"url": "http://pi:8080", "kind": "legacy"}],
         "approval_timeout_s": 45}))
    assert install.main(["--url", "http://new:8080", "--token", TOKEN, "--yes", "--skip-check"]) == 0
    cfg = json.loads((home / ".agentdeck" / "config.json").read_text())
    assert cfg["targets"] == [{"url": "http://new:8080", "token": TOKEN}, {"url": "http://pi:8080", "kind": "legacy"}]
    s = json.loads(settings_file(home).read_text())
    assert s["hooks"]["PermissionRequest"][0]["hooks"][0]["timeout"] == 75


def test_install_refuses_malformed_settings(home):
    settings_file(home).parent.mkdir(parents=True)
    settings_file(home).write_text('{"hooks": {,}')
    assert install.main(["--url", "http://x:1", "--token", TOKEN, "--yes", "--skip-check"]) == 1
    assert settings_file(home).read_text() == '{"hooks": {,}'


def test_dry_run_writes_nothing(home):
    assert install.main(["--url", "http://x:1", "--token", TOKEN, "--dry-run", "--skip-check"]) == 0
    assert not settings_file(home).exists()
    assert not (home / ".agentdeck").exists()


def test_bad_token_aborts_without_yes(home, monkeypatch):
    deck = FakeDeck()
    try:
        monkeypatch.setattr("builtins.input", lambda *_: "n")
        assert install.main(["--url", deck.url, "--token", "wrong"]) == 1
        assert not settings_file(home).exists()
    finally:
        deck.close()


def test_uninstall_round_trip(home):
    settings_file(home).parent.mkdir(parents=True)
    settings_file(home).write_text(json.dumps(EXISTING, indent=2))
    install.main(["--url", "http://x:1", "--token", TOKEN, "--yes", "--skip-check"])
    assert uninstall.main(["--yes"]) == 0
    assert json.loads(settings_file(home).read_text()) == EXISTING
    assert (home / ".agentdeck").exists()
    assert uninstall.main(["--yes", "--purge"]) == 0
    assert not (home / ".agentdeck").exists()


def test_install_hub_keeps_lan_target(home):
    (home / ".agentdeck").mkdir()
    (home / ".agentdeck" / "config.json").write_text(json.dumps(
        {"targets": [{"url": "http://agentdeck.local:8080", "token": "lan"}]}))
    assert install.main(["--hub", "--url", "https://srv.tail1234.ts.net", "--token", TOKEN,
                         "--yes", "--skip-check"]) == 0
    cfg = json.loads((home / ".agentdeck" / "config.json").read_text())
    assert cfg["targets"] == [{"url": "http://agentdeck.local:8080", "token": "lan"},
                              {"url": "https://srv.tail1234.ts.net", "token": TOKEN, "kind": "hub"}]
    assert install.main(["--remove-hub"]) == 0
    cfg = json.loads((home / ".agentdeck" / "config.json").read_text())
    assert cfg["targets"] == [{"url": "http://agentdeck.local:8080", "token": "lan"}]


def test_install_hub_requires_https(home):
    assert install.main(["--hub", "--url", "http://srv:8788", "--token", TOKEN, "--yes", "--skip-check"]) == 2
