#!/usr/bin/env python3
"""AgentDeck speech-to-text service (M5d, PRD FR-10.6).

Runs next to the chat relay on the home server and keeps a faster-whisper
model loaded on the GPU. Only the relay talks to it: it binds 127.0.0.1.

  POST /transcribe   body: raw 16 kHz mono s16le PCM
                     Content-Type: audio/L16;rate=16000
      -> {"text": "..."}
  GET  /health -> {"ok": true, "device": "cuda"|"cpu", "model": "small.en"}

Audio stays in memory and is never written to disk or logged; neither is
the transcript.

Usage (inside the stt venv; see tools/deploy_relay.sh):
  agentdeck_stt.py serve [--port 8789] [--model small.en] [--device auto|cuda|cpu]
  agentdeck_stt.py download [--model small.en]     fetch the model into the cache
  agentdeck_stt.py selftest FILE.pcm [--model ...] load, transcribe once, print timing
"""
import argparse
import glob
import json
import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

VERSION = "0.1.0"
SAMPLE_RATE = 16000
MAX_SECONDS = 30
MAX_AUDIO_BYTES = SAMPLE_RATE * 2 * MAX_SECONDS   # 960,000 bytes: 30 s of s16le mono
DEFAULT_MODEL = "small.en"
DEFAULT_PORT = 8789


def log(msg):
    sys.stderr.write("agentdeck-stt: %s\n" % msg)
    sys.stderr.flush()


def _preload_nvidia_libs():
    """Load cuBLAS/cuDNN from NVIDIA's pip wheels so ctranslate2 finds them.

    The server has the driver (libcuda) but no CUDA toolkit; the wheels put
    the libraries under site-packages/nvidia/*/lib, which isn't on the
    loader path. Loading them RTLD_GLOBAL first lets ctranslate2's dlopen()
    by soname succeed.
    """
    import ctypes
    loaded = 0
    for base in sys.path:
        for sub in ("cublas", "cudnn"):
            for path in sorted(glob.glob(os.path.join(base, "nvidia", sub, "lib", "lib*.so.*"))):
                try:
                    ctypes.CDLL(path, mode=ctypes.RTLD_GLOBAL)
                    loaded += 1
                except OSError:
                    pass
    return loaded


def load_whisper(model_name=DEFAULT_MODEL, device="auto"):
    """Load faster-whisper: CUDA int8_float16, falling back to CPU int8.

    Returns (model, device_used). Logs which device it ended up on.
    """
    from faster_whisper import WhisperModel  # only in the stt venv
    if device in ("auto", "cuda"):
        try:
            _preload_nvidia_libs()
            model = WhisperModel(model_name, device="cuda", compute_type="int8_float16")
            # A tiny warm-up run proves the CUDA libraries actually work
            # (some only fail on first use) and makes the first request fast.
            _warm_up(model)
            log("loaded %s on cuda (int8_float16)" % model_name)
            return model, "cuda"
        except Exception as e:  # noqa: BLE001 - any CUDA failure means fall back
            if device == "cuda":
                raise
            log("CUDA unavailable (%s: %s); falling back to CPU" % (type(e).__name__, str(e)[:200]))
    model = WhisperModel(model_name, device="cpu", compute_type="int8")
    _warm_up(model)
    log("loaded %s on cpu (int8)" % model_name)
    return model, "cpu"


def _warm_up(model):
    segments, _ = model.transcribe(pcm_to_float(b"\0\0" * SAMPLE_RATE), language="en", beam_size=1)
    for _ in segments:
        pass


def pcm_to_float(pcm):
    """s16le bytes -> float32 samples in [-1, 1) (numpy array, or a list without numpy)."""
    if len(pcm) % 2:
        pcm = pcm[:-1]
    try:
        import numpy as np
    except ImportError:
        import array
        a = array.array("h")
        a.frombytes(pcm)
        if sys.byteorder != "little":
            a.byteswap()
        return [s / 32768.0 for s in a]
    return np.frombuffer(pcm, dtype="<i2").astype(np.float32) / 32768.0


class Stt:
    """The loaded model plus a lock: the GPU runs one transcription at a time."""

    def __init__(self, model, device, model_name=DEFAULT_MODEL):
        self.model = model
        self.device = device
        self.model_name = model_name
        self.lock = threading.Lock()

    def transcribe(self, pcm):
        audio = pcm_to_float(pcm)
        with self.lock:
            # vad_filter drops silence, which stops Whisper inventing text
            # ("Thank you.") for quiet recordings.
            segments, _info = self.model.transcribe(audio, language="en", beam_size=5,
                                                    vad_filter=True, condition_on_previous_text=False)
            text = " ".join(s.text.strip() for s in segments if s.text and s.text.strip())
        return text.strip()


def content_type_ok(value):
    """Accept audio/L16 at 16 kHz (rate may be omitted); mono only."""
    parts = [p.strip().lower() for p in (value or "").split(";")]
    if not parts or parts[0] != "audio/l16":
        return False
    for p in parts[1:]:
        key, _, val = p.partition("=")
        if key.strip() == "rate" and val.strip() != str(SAMPLE_RATE):
            return False
        if key.strip() == "channels" and val.strip() != "1":
            return False
    return True


def make_handler(stt):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.0"
        server_version = "agentdeck-stt/" + VERSION

        def log_message(self, fmt, *args):  # request lines only; never audio or text
            sys.stderr.write("%s\n" % (fmt % args))

        def send_json(self, code, obj):
            data = (json.dumps(obj) + "\n").encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            if self.path.split("?")[0] == "/health":
                return self.send_json(200, {"ok": True, "device": stt.device, "model": stt.model_name})
            self.send_json(404, {"error": "not found"})

        def do_POST(self):
            if self.path.split("?")[0] != "/transcribe":
                return self.send_json(404, {"error": "not found"})
            try:
                length = int(self.headers.get("Content-Length") or 0)
            except ValueError:
                length = -1
            if length > MAX_AUDIO_BYTES:
                return self.send_json(413, {"error": "audio longer than %d s" % MAX_SECONDS})
            if length < 2:
                return self.send_json(400, {"error": "empty audio"})
            if not content_type_ok(self.headers.get("Content-Type")):
                return self.send_json(415, {"error": "expected audio/L16;rate=16000 mono"})
            pcm = self.rfile.read(length)
            if len(pcm) != length:
                return self.send_json(400, {"error": "short body"})
            t0 = time.monotonic()
            try:
                text = stt.transcribe(pcm)
            except Exception as e:  # noqa: BLE001
                log("transcription failed: %s" % type(e).__name__)
                return self.send_json(500, {"error": "transcription failed"})
            log("transcribed %.1f s of audio in %.2f s" % (length / (2.0 * SAMPLE_RATE), time.monotonic() - t0))
            self.send_json(200, {"text": text})

    return Handler


def make_server(stt, port=DEFAULT_PORT):
    server = ThreadingHTTPServer(("127.0.0.1", port), make_handler(stt))
    server.daemon_threads = True
    return server


def main(argv=None, loader=load_whisper):
    p = argparse.ArgumentParser(description="AgentDeck speech-to-text service")
    p.add_argument("cmd", choices=["serve", "download", "selftest"])
    p.add_argument("file", nargs="?", help="selftest: raw 16 kHz mono s16le PCM file")
    p.add_argument("--port", type=int, default=DEFAULT_PORT)
    p.add_argument("--model", default=DEFAULT_MODEL)
    p.add_argument("--device", choices=["auto", "cuda", "cpu"], default="auto")
    a = p.parse_args(argv)

    if a.cmd == "download":
        from faster_whisper import download_model
        path = download_model(a.model)
        print("model %s ready at %s" % (a.model, path))
        return 0

    t0 = time.monotonic()
    model, device = loader(a.model, a.device)
    stt = Stt(model, device, a.model)
    load_s = time.monotonic() - t0

    if a.cmd == "selftest":
        if not a.file:
            p.error("selftest needs a PCM file")
        with open(a.file, "rb") as f:
            pcm = f.read(MAX_AUDIO_BYTES)
        t1 = time.monotonic()
        text = stt.transcribe(pcm)
        print("device=%s load=%.1fs transcribe=%.2fs text=%r" % (device, load_s, time.monotonic() - t1, text))
        return 0

    server = make_server(stt, a.port)
    log("%s listening on 127.0.0.1:%d (model %s on %s)" % (VERSION, server.server_address[1], a.model, device))
    server.serve_forever()
    return 0


if __name__ == "__main__":
    sys.exit(main())
