"""Tests for host/agentdeck_stt.py (speech-to-text service, M5d) with a stub model."""
import http.client
import json
import os
import struct
import sys
import threading

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import agentdeck_stt as stt  # noqa: E402

CT = "audio/L16;rate=16000"


class Seg:
    def __init__(self, text):
        self.text = text


class StubModel:
    """Stands in for faster_whisper.WhisperModel."""

    def __init__(self, texts=(" Hello there.", " What time is it?"), fail=False):
        self.texts = texts
        self.fail = fail
        self.calls = []

    def transcribe(self, audio, **kw):
        if self.fail:
            raise RuntimeError("boom")
        self.calls.append((list(audio[:4]), len(audio), kw))
        return iter(Seg(t) for t in self.texts), object()


def stub_loader(model_name, device):
    return StubModel(), "cuda"


@pytest.fixture
def server():
    model = StubModel()
    srv = stt.make_server(stt.Stt(model, "cuda"), port=0)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    s = type("S", (), {})()
    s.port = srv.server_address[1]
    s.model = model
    s.srv = srv
    yield s
    srv.shutdown()
    srv.server_close()


def request(s, method, path, body=None, headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", s.port, timeout=10)
    conn.request(method, path, body=body, headers=headers or {})
    resp = conn.getresponse()
    data = resp.read()
    conn.close()
    return resp.status, (json.loads(data) if data else None)


def pcm(samples):
    return struct.pack("<%dh" % len(samples), *samples)


def test_pcm_to_float_scales_and_drops_odd_byte():
    out = stt.pcm_to_float(pcm([0, 16384, -32768, 32767]) + b"\x01")
    assert len(out) == 4
    assert [round(float(x), 4) for x in out] == [0.0, 0.5, -1.0, round(32767 / 32768, 4)]


def test_content_type():
    assert stt.content_type_ok("audio/L16;rate=16000")
    assert stt.content_type_ok("audio/l16; rate=16000; channels=1")
    assert stt.content_type_ok("audio/L16")
    assert not stt.content_type_ok("audio/L16;rate=8000")
    assert not stt.content_type_ok("audio/L16;rate=16000;channels=2")
    assert not stt.content_type_ok("application/octet-stream")
    assert not stt.content_type_ok(None)


def test_transcribe_happy_path(server):
    status, body = request(server, "POST", "/transcribe", pcm([0, 16384] * 800), {"Content-Type": CT})
    assert status == 200 and body == {"text": "Hello there. What time is it?"}
    first, n, kw = server.model.calls[0]
    assert n == 1600 and [round(float(x), 2) for x in first] == [0.0, 0.5, 0.0, 0.5]
    assert kw["language"] == "en" and kw["vad_filter"] is True


def test_rejects_bad_requests(server):
    assert request(server, "POST", "/transcribe", b"", {"Content-Type": CT})[0] == 400
    assert request(server, "POST", "/transcribe", b"\0\0" * 10, {"Content-Type": "audio/wav"})[0] == 415
    big = b"\0" * (stt.MAX_AUDIO_BYTES + 2)
    try:
        status = request(server, "POST", "/transcribe", big, {"Content-Type": CT})[0]
    except (BrokenPipeError, ConnectionResetError):
        status = 413   # the server answered 413 and closed before the whole body was sent
    assert status == 413
    assert request(server, "POST", "/nope", b"\0\0", {"Content-Type": CT})[0] == 404
    assert server.model.calls == []


def test_max_length_accepted(server):
    status, _ = request(server, "POST", "/transcribe", b"\0" * stt.MAX_AUDIO_BYTES, {"Content-Type": CT})
    assert status == 200
    assert stt.MAX_AUDIO_BYTES == 16000 * 2 * 30


def test_model_error_is_500_without_details(server):
    server.model.fail = True
    status, body = request(server, "POST", "/transcribe", b"\0\0" * 100, {"Content-Type": CT})
    assert status == 500 and body == {"error": "transcription failed"}


def test_empty_transcript(server):
    server.model.texts = ("  ", "")
    status, body = request(server, "POST", "/transcribe", b"\0\0" * 100, {"Content-Type": CT})
    assert status == 200 and body == {"text": ""}


def test_health_reports_device(server):
    status, body = request(server, "GET", "/health")
    assert status == 200 and body == {"ok": True, "device": "cuda", "model": "small.en"}


def test_binds_loopback_only(server):
    assert server.srv.server_address[0] == "127.0.0.1"


def test_selftest_uses_injected_loader(tmp_path, capsys):
    f = tmp_path / "clip.pcm"
    f.write_bytes(pcm([0] * 1600))
    assert stt.main(["selftest", str(f)], loader=stub_loader) == 0
    out = capsys.readouterr().out
    assert "device=cuda" in out and "Hello there. What time is it?" in out


def test_no_audio_written_to_disk(server, tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    request(server, "POST", "/transcribe", b"\0\0" * 100, {"Content-Type": CT})
    assert list(tmp_path.iterdir()) == []
