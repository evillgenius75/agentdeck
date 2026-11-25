#!/usr/bin/env bash
# Smoke-test every AgentDeck API endpoint and check status codes.
# Usage: AGENTDECK_TOKEN=... tools/smoke.sh [base_url]
set -u
BASE="${1:-${AGENTDECK_URL:-http://agentdeck.local:8080}}"
TOKEN="${AGENTDECK_TOKEN:?set AGENTDECK_TOKEN}"
AUTH="Authorization: Bearer $TOKEN"
pass=0; fail=0

check() {  # name expected_code actual_code
  if [[ "$2" == "$3" ]]; then echo "PASS  $1 ($3)"; pass=$((pass+1));
  else echo "FAIL  $1 (expected $2, got $3)"; fail=$((fail+1)); fi
}
code() { curl -s -o /dev/null -w '%{http_code}' --max-time 5 "$@"; }

check "health"                 200 "$(code "$BASE/api/v1/health")"
check "events ok"              200 "$(code -X POST -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"session_id":"smoke-1","project":"smoke","event":"UserPromptSubmit","host":"smoke"}' "$BASE/api/v1/events")"
check "events bad token"       401 "$(code -X POST -H 'Authorization: Bearer wrong' -H 'Content-Type: application/json' \
  -d '{"session_id":"x","event":"Stop"}' "$BASE/api/v1/events")"
check "events no token"        401 "$(code -X POST -H 'Content-Type: application/json' \
  -d '{"session_id":"x","event":"Stop"}' "$BASE/api/v1/events")"
big=$(head -c 8300 /dev/zero | tr '\0' 'a')
check "events 8.1KB body"      413 "$(code -X POST -H "$AUTH" -H 'Content-Type: application/json' \
  -d "{\"session_id\":\"x\",\"event\":\"Stop\",\"message\":\"$big\"}" "$BASE/api/v1/events")"
check "events bad json"        400 "$(code -X POST -H "$AUTH" -H 'Content-Type: application/json' -d '{nope' "$BASE/api/v1/events")"
check "events unknown event"   400 "$(code -X POST -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"session_id":"x","event":"Bogus"}' "$BASE/api/v1/events")"
check "sessions list"          200 "$(code -H "$AUTH" "$BASE/api/v1/sessions")"
check "sessions no token"      401 "$(code "$BASE/api/v1/sessions")"
check "legacy POST /status"    200 "$(code -X POST -H 'Content-Type: application/json' \
  -d '{"state":"working","text":"smoke test","source":"smoke-legacy"}' "$BASE/status")"
check "legacy GET /status"     200 "$(code "$BASE/status")"
check "legacy bad state"       400 "$(code -X POST -H 'Content-Type: application/json' -d '{"state":"nope"}' "$BASE/status")"
check "delete session"         200 "$(code -X DELETE -H "$AUTH" "$BASE/api/v1/sessions/smoke-1")"
check "delete legacy session"  200 "$(code -X DELETE -H "$AUTH" "$BASE/api/v1/sessions/legacy:smoke-legacy")"
check "delete missing"         404 "$(code -X DELETE -H "$AUTH" "$BASE/api/v1/sessions/smoke-1")"
check "unknown path"           404 "$(code "$BASE/nope")"

echo "---- $pass passed, $fail failed"
[[ $fail -eq 0 ]]
