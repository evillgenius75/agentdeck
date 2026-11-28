#!/usr/bin/env bash
# Deploy the AgentDeck chat relay to the home server and publish it with
# Tailscale Funnel (PRD FR-10), plus the speech-to-text service for voice
# questions (M5d). Run from the repo root on the laptop:
#   tools/deploy_relay.sh [ssh-host]        (default: ejv-p1g4)
# Safe to re-run: keeps the existing relay token and env file, and updates
# the STT venv in place.
set -euo pipefail
HOST="${1:-ejv-p1g4}"
PORT=8788
HERE="$(cd "$(dirname "$0")/.." && pwd)"

echo "==> copying relay to $HOST"
ssh -o BatchMode=yes "$HOST" 'mkdir -p ~/.local/share/agentdeck-relay ~/.config/systemd/user && mkdir -p -m 700 ~/.config/agentdeck-relay'
scp -q "$HERE/host/agentdeck_relay.py" "$HERE/host/agentdeck_hub.py" "$HERE/host/agentdeck_runners.py" "$HERE/host/agentdeck_runner.py" "$HERE/host/agentdeck_tasks.py" "$HERE/host/agentdeck_hook.py" "$HERE/host/agentdeck_statusline.py" "$HERE/host/agentdeck_stt.py" "$HOST:.local/share/agentdeck-relay/"

echo "==> speech-to-text service on $HOST"
ssh -o BatchMode=yes "$HOST" bash -s <<'REMOTE'
set -euo pipefail
base="$HOME/.local/share/agentdeck-relay"
venv="$base/stt-venv"
app="$base/agentdeck_stt.py"
# ctranslate2 4.9.1 dlopen()s libcublas.so.12 (CUDA 12); cuDNN 9 is the
# matching major. NVIDIA's pip wheels supply both, so no CUDA toolkit is
# needed, only the driver. agentdeck_stt.py preloads them from the venv.
PKGS="faster-whisper==1.2.1 ctranslate2==4.9.1 nvidia-cublas-cu12==12.9.1.4 nvidia-cudnn-cu12==9.10.2.21"

[ -x "$venv/bin/python" ] || python3 -m venv "$venv"
"$venv/bin/pip" install -q --disable-pip-version-check --upgrade pip
"$venv/bin/pip" install -q --disable-pip-version-check $PKGS
echo "    venv: $("$venv/bin/python" -c 'import faster_whisper, ctranslate2; print("faster-whisper", faster_whisper.__version__, "ctranslate2", ctranslate2.__version__)')"
"$venv/bin/python" "$app" download | sed 's/^/    /'

cat > "$HOME/.config/systemd/user/agentdeck-stt.service" <<UNIT
[Unit]
Description=AgentDeck speech-to-text (faster-whisper, 127.0.0.1:8789)
After=network-online.target

[Service]
ExecStart=$venv/bin/python $app serve
Restart=on-failure
RestartSec=5
# The model was fetched by the deploy script; never phone home at runtime.
Environment=HF_HUB_OFFLINE=1
NoNewPrivileges=yes

[Install]
WantedBy=default.target
UNIT
systemctl --user daemon-reload
systemctl --user enable agentdeck-stt.service >/dev/null
systemctl --user restart agentdeck-stt.service

health=""
for _ in $(seq 1 120); do
  health="$(curl -s --max-time 2 http://127.0.0.1:8789/health || true)"
  [ -n "$health" ] && break
  sleep 1
done
echo "    service: $(systemctl --user is-active agentdeck-stt.service)"
echo "    health: ${health:-no answer after 120 s}"

# One test transcription with a synthetic voice (ffmpeg's flite filter).
# Kept in RAM (/dev/shm) and deleted afterwards.
if [ -n "$health" ] && ffmpeg -hide_banner -filters 2>/dev/null | grep ' flite ' >/dev/null; then
  clip="$(mktemp -p /dev/shm agentdeck-stt-XXXXXX.pcm)"
  trap 'rm -f "$clip"' EXIT
  ffmpeg -hide_banner -loglevel error -y -f lavfi \
    -i "flite=text='What is the weather going to be like tomorrow?':voice=slt" \
    -ar 16000 -ac 1 -f s16le "$clip"
  out="$(curl -s -w '\n%{time_total} s, HTTP %{http_code}' \
    -H 'Content-Type: audio/L16;rate=16000' --data-binary "@$clip" \
    http://127.0.0.1:8789/transcribe)"
  echo "    test transcription: ${out##*$'\n'}"
  echo "    text: ${out%%$'\n'*}"
else
  echo "    (skipped test transcription: service not up or ffmpeg lacks flite)"
fi
REMOTE

echo "==> configuring service on $HOST"
ssh -o BatchMode=yes "$HOST" PORT="$PORT" bash -s <<'REMOTE'
set -euo pipefail
cfgdir="$HOME/.config/agentdeck-relay"
app="$HOME/.local/share/agentdeck-relay/agentdeck_relay.py"

# Claude token for the relay's claude processes: copy the export line from
# ~/.bashrc (non-interactive services don't read it). Never printed.
if [ ! -s "$cfgdir/env" ]; then
  line="$(grep -E '^[[:space:]]*(export[[:space:]]+)?CLAUDE_CODE_OAUTH_TOKEN=' "$HOME/.bashrc" | tail -n 1 || true)"
  if [ -n "$line" ]; then
    (umask 077; printf '%s\n' "$line" | sed -E 's/^[[:space:]]*export[[:space:]]+//' > "$cfgdir/env")
    echo "    env: CLAUDE_CODE_OAUTH_TOKEN copied from ~/.bashrc"
  else
    (umask 077; : > "$cfgdir/env")
    echo "    env: no CLAUDE_CODE_OAUTH_TOKEN in ~/.bashrc; claude will use its stored login"
  fi
fi
chmod 600 "$cfgdir/env"

python3 "$app" init

cat > "$HOME/.config/systemd/user/agentdeck-relay.service" <<UNIT
[Unit]
Description=AgentDeck chat relay (T-Deck -> claude -p)
After=network-online.target

[Service]
ExecStart=/usr/bin/env python3 $app serve
Restart=on-failure
RestartSec=3
# Read-only chats: no reason for the relay itself to gain privileges.
NoNewPrivileges=yes

[Install]
WantedBy=default.target
UNIT
systemctl --user daemon-reload
systemctl --user enable --now agentdeck-relay.service >/dev/null
systemctl --user restart agentdeck-relay.service
sleep 1
echo "    service: $(systemctl --user is-active agentdeck-relay.service)"

# The Funnel test server from setup, if it's still running.
pkill -f 'http.server 8787' 2>/dev/null && echo "    stopped the old test server on 8787" || true

tailscale funnel --bg "$PORT" >/dev/null
echo "    funnel:"
tailscale funnel status | sed 's/^/      /'
curl -s "http://127.0.0.1:$PORT/v1/health" | sed 's/^/    local health: /'
REMOTE
echo "==> done. Relay token: ssh $HOST python3 ~/.local/share/agentdeck-relay/agentdeck_relay.py token"
