"""Tests for host/agentdeck_relay.py (chat relay, PRD FR-10)."""
import array
import http.client
import json
import os
import socket
import sys
import threading
import time

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import agentdeck_relay as relay  # noqa: E402

FAKE = os.path.join(HERE, "fake_claude.py")


@pytest.fixture
def server(tmp_path, monkeypatch):
    monkeypatch.setenv("AGENTDECK_RELAY_DIR", str(tmp_path))
    monkeypatch.setenv("FAKE_CLAUDE_LOG", str(tmp_path / "calls.jsonl"))
    monkeypatch.delenv("FAKE_CLAUDE_MODE", raising=False)
    (tmp_path / "env").write_text('export CLAUDE_CODE_OAUTH_TOKEN="sk-test-123"\n# comment\n')
    cfg = relay.load_config(create=True)
    cfg.update({"port": 0, "claude": FAKE, "cwd": str(tmp_path)})
    r = relay.Relay(cfg)
    srv = relay.ThreadingHTTPServer(("127.0.0.1", 0), relay.make_handler(r))
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    s = type("S", (), {})()
    s.port = srv.server_address[1]
    s.token = cfg["token"]
    s.relay = r
    s.dir = tmp_path
    yield s
    srv.shutdown()
    srv.server_close()


def post(s, body, token=None, raw=None, headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", s.port, timeout=10)
    data = raw if raw is not None else json.dumps(body).encode()
    h = {"Authorization": "Bearer " + (s.token if token is None else token), "Content-Type": "application/json"}
    h.update(headers or {})
    conn.request("POST", "/v1/chat", body=data, headers=h)
    resp = conn.getresponse()
    text = resp.read().decode()
    conn.close()
    lines = [json.loads(l) for l in text.splitlines() if l.strip()] if resp.status == 200 else []
    return resp.status, lines, resp


def calls(s):
    p = s.dir / "calls.jsonl"
    return [json.loads(l) for l in p.read_text().splitlines()] if p.exists() else []


# ---- translation ----------------------------------------------------------

def test_translate_fixture():
    out = []
    for line in open(os.path.join(HERE, "fixtures", "claude_stream.jsonl")):
        out += relay.translate(json.loads(line))
    kinds = [o["type"] for o in out]
    assert kinds[0] == "tool" and out[0]["name"] == "Glob" and out[0]["detail"] == "*"
    text = "".join(o["text"] for o in out if o["type"] == "text")
    assert text == "Your home folder has notes.txt and a projects folder.\nHi there, friend!"
    assert "SUBAGENT" not in text   # subagent output is not shown
    assert kinds[-1] == "done"


def test_translate_error_result():
    assert relay.translate({"type": "result", "subtype": "error_max_turns", "is_error": True}) == [
        {"type": "error", "message": "error_max_turns"}]


def test_tool_detail_shortens_home():
    home = os.path.expanduser("~")
    assert relay.tool_detail("Read", {"file_path": home + "/notes.txt"}) == "~/notes.txt"
    assert relay.tool_detail("WebSearch", {"query": "weather"}) == "weather"


# ---- HTTP ---------------------------------------------------------------------

def test_stream_new_conversation(server):
    status, lines, resp = post(server, {"conversation": None, "message": "hi"})
    assert status == 200 and resp.getheader("Content-Type") == "application/x-ndjson"
    assert resp.getheader("Transfer-Encoding") is None  # HTTP/1.0 framing
    assert lines[0]["type"] == "start"
    conv = lines[0]["conversation"]
    assert relay.UUID_RE.match(conv)
    assert [l["type"] for l in lines[1:]][-1] == "done"
    assert any(l["type"] == "tool" for l in lines)
    call = calls(server)[0]
    argv = call["argv"]
    assert argv[argv.index("--session-id") + 1] == conv
    assert argv[argv.index("--tools") + 1] == "WebSearch"          # SEC-3: no file tools, no WebFetch
    assert argv[argv.index("--permission-mode") + 1] == "dontAsk"
    assert argv[argv.index("--allowedTools") + 1] == "WebSearch"
    assert argv[argv.index("--setting-sources") + 1] == ""
    assert "--strict-mcp-config" in argv
    assert argv[-2:] == ["--", "hi"]                   # message can't be read as an option
    assert call["token"] == "sk-test-123"            # env file loaded, quotes stripped
    assert call["agentdeck_disable"] == "1"             # device chats stay off the device
    assert call["cwd"] == str(server.dir / "chat")          # an empty folder, not ~
    assert os.listdir(server.dir / "chat") == []


def test_resume_known_conversation(server):
    _, lines, _ = post(server, {"conversation": None, "message": "hi"})
    conv = lines[0]["conversation"]
    status, lines2, _ = post(server, {"conversation": conv, "message": "and then?"})
    assert status == 200 and lines2[0]["conversation"] == conv
    argv = calls(server)[-1]["argv"]
    assert argv[argv.index("--resume") + 1] == conv and "--session-id" not in argv


def test_unknown_conversation_404(server):
    status, _, _ = post(server, {"conversation": "11111111-2222-3333-4444-555555555555", "message": "x"})
    assert status == 404
    status, _, _ = post(server, {"conversation": "../etc/passwd", "message": "x"})
    assert status == 404
    assert calls(server) == []


def test_auth_and_rate_limit(server):
    for _ in range(relay.FAIL_LIMIT):
        assert post(server, {"message": "x"}, token="wrong")[0] == 401
    assert post(server, {"message": "x"}, token="wrong")[0] == 429
    # SEC-5: the right token is never locked out (failures can't deny service).
    assert post(server, {"conversation": None, "message": "x"})[0] == 200
    # Another client (per X-Forwarded-For) is unaffected.
    assert post(server, {"message": "x"}, token="wrong", headers={"X-Forwarded-For": "9.9.9.9"})[0] == 401
    assert calls(server) and len(calls(server)) == 1


def test_forwarded_for_uses_the_proxy_entry(server):
    """SEC-5: a client can't dodge the limit with a forged left-most entry."""
    for i in range(relay.FAIL_LIMIT):
        assert post(server, {"message": "x"}, token="wrong",
                    headers={"X-Forwarded-For": "10.0.0.%d, 5.5.5.5" % i})[0] == 401
    assert post(server, {"message": "x"}, token="wrong", headers={"X-Forwarded-For": "1.2.3.4, 5.5.5.5"})[0] == 429


def test_tokens_reload_when_config_changes(server):
    """SEC-4: a revoked hook token stops working without a restart."""
    cfg = relay.load_config()
    cfg["hooks"] = {"temp": "T" * 32}
    relay.save_config(cfg)
    server.relay.cfg_checked = 0
    assert server.relay.identify("Bearer " + "T" * 32) == ("hook", "temp")
    cfg["hooks"] = {}
    relay.save_config(cfg)
    os.utime(os.path.join(relay.config_dir(), "config.json"), (time.time() + 5, time.time() + 5))
    server.relay.cfg_checked = 0
    assert server.relay.identify("Bearer " + "T" * 32) == (None, None)


def test_401_has_empty_body(server):
    conn = http.client.HTTPConnection("127.0.0.1", server.port, timeout=5)
    conn.request("POST", "/v1/chat", body=b"{}", headers={"Content-Type": "application/json"})
    resp = conn.getresponse()
    assert resp.status == 401 and resp.read() == b""


def test_size_limits_and_bad_input(server):
    assert post(server, {"conversation": None, "message": "x" * (relay.MAX_MESSAGE_CHARS + 1)})[0] == 413
    assert post(server, None, raw=b"x" * (relay.MAX_BODY_BYTES + 1))[0] == 413
    assert post(server, None, raw=b"{nope")[0] == 400
    assert post(server, {"conversation": None, "message": "   "})[0] == 400
    assert calls(server) == []


def test_busy_409(server, monkeypatch):
    monkeypatch.setenv("FAKE_CLAUDE_MODE", "hang")
    t = threading.Thread(target=lambda: post(server, {"conversation": None, "message": "slow"}), daemon=True)
    t.start()
    deadline = time.time() + 5
    while not calls(server) and time.time() < deadline:
        time.sleep(0.05)
    assert post(server, {"conversation": None, "message": "second"})[0] == 409


def _alive(pid):
    try:
        os.kill(pid, 0)
    except OSError:
        return False
    try:  # a zombie counts as gone
        with open("/proc/%d/stat" % pid) as f:
            return f.read().split()[2] != "Z"
    except OSError:
        return False


def test_disconnect_kills_claude(server, monkeypatch):
    monkeypatch.setenv("FAKE_CLAUDE_MODE", "hang")
    monkeypatch.setattr(relay, "PING_EVERY_S", 0.2)
    sock = socket.create_connection(("127.0.0.1", server.port))
    body = json.dumps({"conversation": None, "message": "x"}).encode()
    sock.sendall(b"POST /v1/chat HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " + server.token.encode() +
                 b"\r\nContent-Type: application/json\r\nContent-Length: " + str(len(body)).encode() + b"\r\n\r\n" + body)
    deadline = time.time() + 5
    while not calls(server) and time.time() < deadline:
        time.sleep(0.05)
    pid = calls(server)[0]["pid"]
    assert _alive(pid)
    sock.close()
    deadline = time.time() + 8
    while _alive(pid) and time.time() < deadline:
        time.sleep(0.1)
    assert not _alive(pid)
    # And the relay is free again.
    monkeypatch.setenv("FAKE_CLAUDE_MODE", "replay")
    deadline = time.time() + 5
    status = None
    while time.time() < deadline:
        status = post(server, {"conversation": None, "message": "again"})[0]
        if status != 409:
            break
        time.sleep(0.1)
    assert status == 200


def test_timeout_stops_reply(server, monkeypatch):
    monkeypatch.setenv("FAKE_CLAUDE_MODE", "hang")
    monkeypatch.setattr(relay, "REPLY_TIMEOUT_S", 1)
    status, lines, _ = post(server, {"conversation": None, "message": "x"})
    assert status == 200 and lines[-1]["type"] == "error" and "too long" in lines[-1]["message"]
    assert not _alive(calls(server)[0]["pid"])


def test_crash_reports_stderr(server, monkeypatch):
    monkeypatch.setenv("FAKE_CLAUDE_MODE", "crash")
    status, lines, _ = post(server, {"conversation": None, "message": "x"})
    assert status == 200 and lines[-1] == {"type": "error", "message": "Error: session not found"}


def test_health_needs_no_auth(server):
    conn = http.client.HTTPConnection("127.0.0.1", server.port, timeout=5)
    conn.request("GET", "/v1/health")
    resp = conn.getresponse()
    assert resp.status == 200 and json.loads(resp.read())["ok"] is True


def test_config_files_are_private(server):
    assert oct(os.stat(server.dir / "config.json").st_mode & 0o777) == "0o600"
    post(server, {"conversation": None, "message": "x"})
    assert oct(os.stat(server.dir / "state.json").st_mode & 0o777) == "0o600"


# ---- /v1/transcribe (M5d) -------------------------------------------------------

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer  # noqa: E402

AUDIO_CT = "audio/L16;rate=16000"


@pytest.fixture
def fake_stt():
    """A stand-in for agentdeck_stt.py: records requests, replies per `mode`."""
    st = type("F", (), {})()
    st.requests = []
    st.mode = "ok"
    st.release = threading.Event()

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_POST(self):
            body = self.rfile.read(int(self.headers["Content-Length"]))
            st.requests.append((self.path, self.headers.get("Content-Type"), body))
            if st.mode == "slow":
                st.release.wait(10)
            if st.mode == "reject":
                code, obj = 415, {"error": "expected audio/L16;rate=16000 mono"}
            elif st.mode == "crash":
                code, obj = 500, {"error": "transcription failed"}
            else:
                code, obj = 200, {"text": "what is the weather tomorrow"}
            data = json.dumps(obj).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    srv = ThreadingHTTPServer(("127.0.0.1", 0), H)
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    st.url = "http://127.0.0.1:%d/transcribe" % srv.server_address[1]
    yield st
    st.release.set()
    srv.shutdown()
    srv.server_close()


def transcribe(s, audio, token=None, ctype=AUDIO_CT, headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", s.port, timeout=10)
    h = {"Authorization": "Bearer " + (s.token if token is None else token), "Content-Type": ctype}
    h.update(headers or {})
    conn.request("POST", "/v1/transcribe", body=audio, headers=h)
    resp = conn.getresponse()
    data = resp.read()
    conn.close()
    return resp.status, (json.loads(data) if data else None)


def _free_port():
    sock = socket.socket()
    sock.bind(("127.0.0.1", 0))
    port = sock.getsockname()[1]
    sock.close()
    return port


def test_transcribe_happy_path(server, fake_stt):
    server.relay.cfg["stt_url"] = fake_stt.url
    audio = b"\x01\x02" * 16000
    status, body = transcribe(server, audio)
    assert status == 200 and body == {"text": "what is the weather tomorrow"}
    path, ctype, got = fake_stt.requests[0]
    assert path == "/transcribe" and ctype == AUDIO_CT and got == audio
    assert calls(server) == []          # no claude run for a transcription


def test_transcribe_auth_and_rate_limit(server, fake_stt):
    server.relay.cfg["stt_url"] = fake_stt.url
    assert transcribe(server, b"\0\0" * 10, token="wrong") == (401, None)
    for _ in range(relay.FAIL_LIMIT - 1):
        assert transcribe(server, b"\0\0", token="wrong")[0] == 401
    assert transcribe(server, b"\0\0", token="wrong")[0] == 429      # shares the limiter with /v1/chat
    assert post(server, {"message": "x"}, token="wrong")[0] == 429
    assert fake_stt.requests == []


def test_transcribe_413_over_30s(server, fake_stt):
    server.relay.cfg["stt_url"] = fake_stt.url
    assert relay.MAX_AUDIO_BYTES == 16000 * 2 * 30
    assert transcribe(server, b"\0" * (relay.MAX_AUDIO_BYTES + 2))[0] == 413
    assert transcribe(server, b"\0" * relay.MAX_AUDIO_BYTES)[0] == 200
    assert len(fake_stt.requests) == 1


def test_transcribe_bad_input(server, fake_stt):
    server.relay.cfg["stt_url"] = fake_stt.url
    assert transcribe(server, b"")[0] == 400
    assert transcribe(server, b"\0\0" * 10, ctype="application/json")[0] == 415
    assert fake_stt.requests == []


def test_transcribe_stt_down_503(server):
    server.relay.cfg["stt_url"] = "http://127.0.0.1:%d/transcribe" % _free_port()
    assert transcribe(server, b"\0\0" * 100) == (503, {"error": "Speech service unavailable"})


def test_transcribe_stt_errors(server, fake_stt):
    server.relay.cfg["stt_url"] = fake_stt.url
    fake_stt.mode = "reject"
    assert transcribe(server, b"\0\0" * 10) == (415, {"error": "expected audio/L16;rate=16000 mono"})
    fake_stt.mode = "crash"
    assert transcribe(server, b"\0\0" * 10) == (502, {"error": "speech service error"})


def test_transcribe_timeout_504(server, fake_stt, monkeypatch):
    server.relay.cfg["stt_url"] = fake_stt.url
    fake_stt.mode = "slow"
    monkeypatch.setattr(relay, "STT_TIMEOUT_S", 0.5)
    assert transcribe(server, b"\0\0" * 10) == (504, {"error": "Speech service timed out"})


def test_transcribe_and_chat_share_busy_lock(server, fake_stt, monkeypatch):
    server.relay.cfg["stt_url"] = fake_stt.url
    # A chat in progress blocks transcription...
    monkeypatch.setenv("FAKE_CLAUDE_MODE", "hang")

    def slow_chat():
        try:
            post(server, {"conversation": None, "message": "slow"})
        except OSError:
            pass  # the hung reply times out after the test; that's expected

    threading.Thread(target=slow_chat, daemon=True).start()
    deadline = time.time() + 5
    while not calls(server) and time.time() < deadline:
        time.sleep(0.05)
    assert transcribe(server, b"\0\0" * 10)[0] == 409
    assert fake_stt.requests == []


def test_chat_blocked_during_transcription(server, fake_stt):
    server.relay.cfg["stt_url"] = fake_stt.url
    fake_stt.mode = "slow"
    result = {}
    t = threading.Thread(target=lambda: result.update(r=transcribe(server, b"\0\0" * 10)), daemon=True)
    t.start()
    deadline = time.time() + 5
    while not fake_stt.requests and time.time() < deadline:
        time.sleep(0.05)
    assert post(server, {"conversation": None, "message": "x"})[0] == 409
    assert transcribe(server, b"\0\0" * 10)[0] == 409
    fake_stt.release.set()
    t.join(5)
    assert result["r"][0] == 200


# ---- M5e: IMA ADPCM uploads ---------------------------------------------------

ADPCM_CT = "audio/x-ima-adpcm;rate=16000;block=256"


def adpcm_encode(samples):
    """Test-side IMA ADPCM encoder matching firmware/src/core/adpcm.cpp."""
    out = bytearray()
    idx = 0
    i = 0
    while i < len(samples):
        block = samples[i:i + relay.ADPCM_SAMPLES_PER_BLOCK]
        i += relay.ADPCM_SAMPLES_PER_BLOCK
        pred = block[0]
        hdr = bytearray(pred.to_bytes(2, "little", signed=True)) + bytes([idx, 0])
        codes = []
        for s in block[1:]:
            diff = s - pred
            nib = 0
            if diff < 0:
                nib, diff = 8, -diff
            step = relay._ADPCM_STEP[idx]
            delta = step >> 3
            if diff >= step:
                nib |= 4; diff -= step; delta += step
            step >>= 1
            if diff >= step:
                nib |= 2; diff -= step; delta += step
            step >>= 1
            if diff >= step:
                nib |= 1; delta += step
            pred = max(-32768, min(32767, pred - delta if nib & 8 else pred + delta))
            idx = max(0, min(88, idx + relay._ADPCM_INDEX[nib]))
            codes.append(nib)
        codes += [0] * (504 - len(codes))
        body = bytes(codes[k] | (codes[k + 1] << 4) for k in range(0, 504, 2))
        out += hdr + body
    return bytes(out)


def test_adpcm_decode_round_trip():
    import math
    pcm = [int(6000 * math.sin(2 * math.pi * 220 * n / 16000)) for n in range(16000)]
    data = adpcm_encode(pcm)
    assert len(data) == 32 * 256                       # 4:1
    dec = array.array("h", relay.ima_adpcm_decode(data))
    assert len(dec) == 32 * 505 and dec[0] == pcm[0]
    err = sum((a - b) ** 2 for a, b in zip(pcm, dec)) / len(pcm)
    sig = sum(a * a for a in pcm) / len(pcm)
    assert 10 * math.log10(sig / (err + 1)) > 20      # same quality bar as the firmware test


def test_adpcm_decode_rejects_bad_framing():
    with pytest.raises(ValueError):
        relay.ima_adpcm_decode(b"\0" * 300)            # not whole blocks
    with pytest.raises(ValueError):
        relay.ima_adpcm_decode(b"\0\0\x59\0" + b"\0" * 252)   # step index 89


def test_transcribe_adpcm_forwards_l16(server, fake_stt):
    server.relay.cfg["stt_url"] = fake_stt.url
    data = adpcm_encode([1000] * 1010)
    status, body = transcribe(server, data, ctype=ADPCM_CT)
    assert status == 200 and body["text"]
    path, ctype, got = fake_stt.requests[0]
    assert ctype == "audio/L16;rate=16000"
    assert got == relay.ima_adpcm_decode(data)          # decoded before forwarding
    assert transcribe(server, b"\0" * 300, ctype=ADPCM_CT)[0] == 400
    assert transcribe(server, b"\0" * (relay.MAX_ADPCM_BYTES + 256), ctype=ADPCM_CT)[0] == 413
    assert len(fake_stt.requests) == 1
