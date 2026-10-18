#!/bin/sh
# Read-only verification matrix for the synthetic USERDATA probe.
#
# RUN ON THE SERVER ONLY AFTER the unit is started and the Caddy snippet applied
# (both are LATER, manual steps -- the preparation task applied nothing). Every
# call here is a plain request; nothing installs, reloads or rewrites config.
# The probe's own bounded JSONL line is the only side effect.
#
# Contract it verifies (matches src/userdata_probe.cpp):
#   GET /probe?run=<digits>&step=<0|1|2|3>
#     step 0 = R0 baseline        -> NO X-Moto-Probe header  (count 0)
#     step 1 = R1 apply A         -> X-Moto-Probe: A-<run>   (count 1)
#     step 2 = R2 overwrite B     -> A-<run> (+B-<run>)      (count 1..2)
#     step 3 = R3 after HTTPTERM  -> NO header               (count 0)
#
# Usage:  sh curl-matrix.sh [PROBE_PORT] [PUBLIC_BASE] [RUN_ID]
set -u

PORT="${1:-18099}"
PUBLIC="${2:-https://motosiklet-takip.duckdns.org}"
RUN="${3:-101}"
BASE="http://127.0.0.1:${PORT}"
LOG="${PROBE_LOG:-/var/lib/moto-probe/probe.jsonl}"
FAIL=0

say() { printf '%s\n' "$*"; }
check() { # check <label> <expected> <actual>
  if [ "$2" = "$3" ]; then say "  OK    $1 -> $3"; else say "  FAIL  $1 -> got '$3', expected '$2'"; FAIL=1; fi
}
code() { curl -sS -o /dev/null -w '%{http_code}' --max-time 10 "$@" 2>/dev/null; }
redir() { curl -sS -o /dev/null -w '%{redirect_url}' --max-time 10 "$@" 2>/dev/null; }
lines() { if [ -r "$LOG" ]; then wc -l < "$LOG" | tr -d ' '; else echo 0; fi; }

say "== 1) the firmware sequence maps to distinct observations =="
check "step 0 (R0, no header)"      200 "$(code "$BASE/probe?run=${RUN}&step=0")"
check "step 1 (R1, A-${RUN})"        200 "$(code -H "X-Moto-Probe: A-${RUN}" "$BASE/probe?run=${RUN}&step=1")"
check "step 2 (R2, A+B duplicate)"  200 "$(code -H "X-Moto-Probe: A-${RUN}" -H "X-Moto-Probe: B-${RUN}" "$BASE/probe?run=${RUN}&step=2")"
check "step 3 (R3, no header)"      200 "$(code "$BASE/probe?run=${RUN}&step=3")"

say "== 2) the query ban is NOT loosened: only run+step =="
check "no query"                    400 "$(code "$BASE/probe")"
check "run only"                    400 "$(code "$BASE/probe?run=${RUN}")"
check "step only"                   400 "$(code "$BASE/probe?step=1")"
check "run=0 (not an id)"           400 "$(code "$BASE/probe?run=0&step=1")"
check "step=9 (outside 0..3)"       400 "$(code "$BASE/probe?run=${RUN}&step=9")"
check "extra key"                   400 "$(code -H "X-Moto-Probe: A-${RUN}" "$BASE/probe?run=${RUN}&step=1&x=1")"
check "token in query"              400 "$(code "$BASE/probe?run=${RUN}&step=1&token=abc")"
check "subpath"                     404 "$(code -H "X-Moto-Probe: A-${RUN}" "$BASE/probe/${RUN}?run=${RUN}&step=1")"

say "== 3) malformed synthetic value is refused AND not recorded =="
BEFORE="$(lines)"
check "invalid value"               400 "$(code -H "X-Moto-Probe: not-a-probe" "$BASE/probe?run=${RUN}&step=1")"
check "record count unchanged"      "$BEFORE" "$(lines)"

say "== 4) verbs and body limits =="
check "PUT"                         405 "$(code -X PUT -H "X-Moto-Probe: A-${RUN}" "$BASE/probe?run=${RUN}&step=1")"
BODY="$(printf 'B%.0s' $(seq 1 2048))"
check "POST oversized body"         413 "$(code -X POST -H "X-Moto-Probe: A-${RUN}" --data "$BODY" "$BASE/probe?run=${RUN}&step=1")"
check "POST small body"             200 "$(code -X POST -H "X-Moto-Probe: A-${RUN}" --data 'x' "$BASE/probe?run=${RUN}&step=1")"

say "== 5) through Caddy: exact path, no redirect =="
check "public step 0 status"        200 "$(code "$PUBLIC/probe?run=${RUN}&step=0")"
check "public step 0 redirect_url"  ""  "$(redir "$PUBLIC/probe?run=${RUN}&step=0")"

say "== 6) the existing /ingest flow is untouched (Traccar) =="
check "public /ingest status"       200 "$(code "$PUBLIC/ingest")"

say "== 7) log holds ONLY the synthetic field set =="
if [ -r "$LOG" ]; then
  say "  file mode (must be 600): $(stat -c '%a' "$LOG" 2>/dev/null || echo unknown)"
  say "  keys seen (must be: body_bytes method path peer probe_count probe_present probe_values run step ts):"
  say "  $(sed -n 's/.*"\([a-z_]*\)":.*/\1/p' "$LOG" | sort -u | tr '\n' ' ')"
  say "  probe_count distribution (0 = headerless observation, 1 = single, 2 = duplicate):"
  say "  $(grep -o '"probe_count": [0-9]*' "$LOG" | sort | uniq -c | tr '\n' ' ')"
  say "  distinct probe values (must be A-<run>/B-<run> or none):"
  say "  $(grep -o '"probe_values": \[[^]]*\]' "$LOG" | sort -u | head -n 5 | tr '\n' ' ')"
  say "  coordinate-looking blob (must be empty):"
  say "  $(grep -nE '[0-9]{2}\.[0-9]{4,}|%[0-9A-F]{2}' "$LOG" | head -n 3)"
else
  say "  SKIP  $LOG not readable by this user"
fi

say "== 8) listener is loopback-only =="
ss -ltn 2>/dev/null | grep ":${PORT} " || say "  (no listener on ${PORT})"

say ""
if [ "$FAIL" -eq 0 ]; then say "MATRIX_RESULT=PASS"; else say "MATRIX_RESULT=FAIL"; fi
exit "$FAIL"
