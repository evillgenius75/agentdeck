#!/usr/bin/env bash
# Smoke-test every AgentDeck API endpoint and check status codes.
# Usage: AGENTDECK_TOKEN=... tools/smoke.sh [base_url]
# v1.4.4: requests are HMAC-signed (host/agentdeck_hook.py sign_request); the
# token itself is never sent.
set -u
BASE="${1:-${AGENTDECK_URL:-http://agentdeck.local:8080}}"
: "${AGENTDECK_TOKEN:?set AGENTDECK_TOKEN}"
HOST_DIR="$(cd "$(dirname "$0")/../host" && pwd)"
pass=0; fail=0

check() {  # name expected_code actual_code
  if [[ "$2" == "$3" ]]; then echo "PASS  $1 ($3)"; pass=$((pass+1));
  else echo "FAIL  $1 (expected $2, got $3)"; fail=$((fail+1)); fi
}
code() { curl -s -o /dev/null -w '%{http_code}' --max-time 5 "$@"; }
# auth METHOD PATH [BODY] [TOKEN]: a signed Authorization header
auth() {
  python3 -I -c 'import os, sys; sys.path.insert(0, sys.argv[1])
from agentdeck_hook import sign_request
tok = sys.argv[5] if len(sys.argv) > 5 else os.environ["AGENTDECK_TOKEN"]
print("Authorization: " + sign_request(tok, sys.argv[2], sys.argv[3], sys.argv[4].encode())[0])' \
    "$HOST_DIR" "$1" "$2" "${3:-}" "${4:-}"
}
post() {  # name expected path body [token]
  check "$1" "$2" "$(code -X POST -H "$(auth POST "$3" "$4" "${5:-}")" -H 'Content-Type: application/json' \
    -d "$4" "$BASE$3")"
}

check "health"                 200 "$(code "$BASE/api/v1/health")"
post  "events ok"              200 /api/v1/events '{"session_id":"smoke-1","project":"smoke","event":"UserPromptSubmit","host":"smoke"}'
post  "events bad token"       401 /api/v1/events '{"session_id":"x","event":"Stop"}' wrong-token
check "events old bearer"      401 "$(code -X POST -H "Authorization: Bearer $AGENTDECK_TOKEN" -H 'Content-Type: application/json' \
  -d '{"session_id":"x","event":"Stop"}' "$BASE/api/v1/events")"
check "events no token"        401 "$(code -X POST -H 'Content-Type: application/json' \
  -d '{"session_id":"x","event":"Stop"}' "$BASE/api/v1/events")"
big=$(head -c 8300 /dev/zero | tr '\0' 'a')
post  "events 8.1KB body"      413 /api/v1/events "{\"session_id\":\"x\",\"event\":\"Stop\",\"message\":\"$big\"}"
post  "events bad json"        400 /api/v1/events '{nope'
post  "events unknown event"   400 /api/v1/events '{"session_id":"x","event":"Bogus"}'
check "sessions list"          200 "$(code -H "$(auth GET /api/v1/sessions)" "$BASE/api/v1/sessions")"
check "sessions no token"      401 "$(code "$BASE/api/v1/sessions")"
check "legacy POST /status"    200 "$(code -X POST -H 'Content-Type: application/json' \
  -d '{"state":"working","text":"smoke test","source":"smoke-legacy"}' "$BASE/status")"
check "legacy GET /status"     200 "$(code "$BASE/status")"
check "legacy bad state"       400 "$(code -X POST -H 'Content-Type: application/json' -d '{"state":"nope"}' "$BASE/status")"
check "delete session"         200 "$(code -X DELETE -H "$(auth DELETE /api/v1/sessions/smoke-1)" "$BASE/api/v1/sessions/smoke-1")"
check "delete legacy session"  200 "$(code -X DELETE -H "$(auth DELETE /api/v1/sessions/legacy:smoke-legacy)" "$BASE/api/v1/sessions/legacy:smoke-legacy")"
check "delete missing"         404 "$(code -X DELETE -H "$(auth DELETE /api/v1/sessions/smoke-1)" "$BASE/api/v1/sessions/smoke-1")"
check "unknown path"           404 "$(code "$BASE/nope")"

echo "---- $pass passed, $fail failed"
[[ $fail -eq 0 ]]
