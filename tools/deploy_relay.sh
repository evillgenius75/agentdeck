#!/usr/bin/env bash
# Deploy the AgentDeck chat relay to the home server and publish it with
# Tailscale Funnel (PRD FR-10). Run from the repo root on the laptop:
#   tools/deploy_relay.sh [ssh-host]        (default: ejv-p1g4)
# Safe to re-run: keeps the existing relay token and env file.
set -euo pipefail
HOST="${1:-ejv-p1g4}"
PORT=8788
HERE="$(cd "$(dirname "$0")/.." && pwd)"

echo "==> copying relay to $HOST"
ssh -o BatchMode=yes "$HOST" 'mkdir -p ~/.local/share/agentdeck-relay ~/.config/systemd/user && mkdir -p -m 700 ~/.config/agentdeck-relay'
scp -q "$HERE/host/agentdeck_relay.py" "$HOST:.local/share/agentdeck-relay/agentdeck_relay.py"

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
