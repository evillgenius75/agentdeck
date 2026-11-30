#!/usr/bin/env bash
# Smoke-test every AgentDeck API endpoint and check status codes.
# Usage: AGENTDECK_TOKEN=... tools/smoke.sh [base_url]
# v1.4.4: requests are HMAC-signed (host/agentdeck_hook.py sign_request); the
# token itself is never sent. v1.5.0: the query is signed too.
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
tok = (sys.argv[5] if len(sys.argv) > 5 else "") or os.environ["AGENTDECK_TOKEN"]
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
# v1.5.0 (re-audit N-5): legacy /status is off by default.
check "legacy POST /status off" 404 "$(code -X POST -H 'Content-Type: application/json' \
  -d '{"state":"working","text":"smoke test","source":"smoke-legacy"}' "$BASE/status")"
check "legacy GET /status off"  404 "$(code "$BASE/status")"
check "delete session"         200 "$(code -X DELETE -H "$(auth DELETE /api/v1/sessions/smoke-1)" "$BASE/api/v1/sessions/smoke-1")"
# v1.5.0 (N-9/N-15): the query is signed, and the path is signed decoded.
check "signed query"           200 "$(code -H "$(auth GET '/api/v1/sessions?x=1')" "$BASE/api/v1/sessions?x=1")"
check "encoded path"           404 "$(code -X DELETE -H "$(auth DELETE /api/v1/sessions/legacy%3Anone)" "$BASE/api/v1/sessions/legacy%3Anone")"
check "delete missing"         404 "$(code -X DELETE -H "$(auth DELETE /api/v1/sessions/smoke-1)" "$BASE/api/v1/sessions/smoke-1")"
check "unknown path"           404 "$(code "$BASE/nope")"
# Failures last: the device locks a client out after 5 bad requests a minute.
check "unsigned query changed" 401 "$(code -H "$(auth GET '/api/v1/sessions?x=1')" "$BASE/api/v1/sessions?x=2")"
# A signed request can't be replayed.
h="$(auth GET /api/v1/sessions)"
check "first use"              200 "$(code -H "$h" "$BASE/api/v1/sessions")"
check "replay"                 401 "$(code -H "$h" "$BASE/api/v1/sessions")"

echo "---- $pass passed, $fail failed"
[[ $fail -eq 0 ]]
