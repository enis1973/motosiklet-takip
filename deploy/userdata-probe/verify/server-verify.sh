#!/bin/sh
# Post-install verification: loopback + HTTPS matrix, RECORD-level assertions,
# negative paths, and regression comparison against the pre-change baseline.
# NOTE: this proves the SERVER path only. It is NOT USERDATA/modem evidence.
set -u

HOST=https://motosiklet-takip.duckdns.org
LOG=/var/lib/moto-probe/probe.jsonl
FAIL=0

chk() { if [ "$2" = "$3" ]; then echo "  OK   $1 -> $3"; else echo "  FAIL $1 -> got '$3' expected '$2'"; FAIL=1; fi; }
code() { curl -sS -o /dev/null -w '%{http_code}' --max-time 10 "$@" 2>/dev/null; }
redir() { curl -sS -o /dev/null -w '%{redirect_url}' --max-time 10 "$@" 2>/dev/null; }
rec() { sudo -n grep -F "\"run\": \"$1\"" "$LOG" 2>/dev/null | tail -n 1; }
has() { printf '%s' "$1" | grep -qF -- "$2" && echo yes || echo no; }

echo "===LOOPBACK_MATRIX==="
chk "lb no-header      (run=301 step=0)" 200 "$(code 'http://127.0.0.1:18099/probe?run=301&step=0')"
chk "lb single A       (run=302 step=1)" 200 "$(code -H 'X-Moto-Probe: A-302' 'http://127.0.0.1:18099/probe?run=302&step=1')"
chk "lb single B       (run=303 step=2)" 200 "$(code -H 'X-Moto-Probe: B-303' 'http://127.0.0.1:18099/probe?run=303&step=2')"
chk "lb double A+B     (run=304 step=2)" 200 "$(code -H 'X-Moto-Probe: A-304' -H 'X-Moto-Probe: B-304' 'http://127.0.0.1:18099/probe?run=304&step=2')"

echo "===HTTPS_MATRIX==="
chk "https no-header   (run=401 step=0)" 200 "$(code "$HOST/probe?run=401&step=0")"
chk "https single A    (run=402 step=1)" 200 "$(code -H 'X-Moto-Probe: A-402' "$HOST/probe?run=402&step=1")"
chk "https single B    (run=403 step=2)" 200 "$(code -H 'X-Moto-Probe: B-403' "$HOST/probe?run=403&step=2")"
chk "https double A+B  (run=404 step=2)" 200 "$(code -H 'X-Moto-Probe: A-404' -H 'X-Moto-Probe: B-404' "$HOST/probe?run=404&step=2")"
chk "https redirect_url (run=401)" "" "$(redir "$HOST/probe?run=401&step=0")"

echo "===RECORD_ASSERTIONS (run/step/count/order, not just 200) ==="
for spec in "301:0:0" "302:1:1" "303:2:1" "304:2:2" "401:0:0" "402:1:1" "403:2:1" "404:2:2"; do
  RUN=${spec%%:*}; REST=${spec#*:}; STEP=${REST%%:*}; CNT=${REST#*:}
  L="$(rec "$RUN")"
  chk "run=$RUN recorded" yes "$(has "$L" "\"run\": \"$RUN\"")"
  chk "run=$RUN step=$STEP" yes "$(has "$L" "\"step\": \"$STEP\"")"
  chk "run=$RUN probe_count=$CNT" yes "$(has "$L" "\"probe_count\": $CNT")"
done
chk "run=301 no header"            yes "$(has "$(rec 301)" '"probe_present": false')"
chk "run=302 values [A-302]"       yes "$(has "$(rec 302)" '"probe_values": ["A-302"]')"
chk "run=303 values [B-303]"       yes "$(has "$(rec 303)" '"probe_values": ["B-303"]')"
chk "run=304 ORDER [A-304, B-304]" yes "$(has "$(rec 304)" '"probe_values": ["A-304", "B-304"]')"
chk "run=401 no header"            yes "$(has "$(rec 401)" '"probe_present": false')"
chk "run=402 values [A-402]"       yes "$(has "$(rec 402)" '"probe_values": ["A-402"]')"
chk "run=404 ORDER [A-404, B-404]" yes "$(has "$(rec 404)" '"probe_values": ["A-404", "B-404"]')"

echo "===NEGATIVES (status comes from the TRACCAR catch-all, NOT from the probe) ==="
echo "  /probe2 -> $(code "$HOST/probe2?run=901&step=0")  (Traccar, informational)"
echo "  /probe/x -> $(code "$HOST/probe/x?run=902&step=0")  (Traccar, informational)"
chk "/probe2 did NOT reach the probe" no "$(has "$(rec 901)" "\"run\": \"901\"")"
chk "/probe/x did NOT reach the probe" no "$(has "$(rec 902)" "\"run\": \"902\"")"

echo "===REGRESSION_VS_BASELINE==="
# Baseline captured BEFORE the change: web=200, ingest(no coords)=400,
# http_root=308 -> https redirect. These must be unchanged.
chk "web root"      200 "$(code "$HOST/")"
chk "ingest (no coords)" 400 "$(code "$HOST/ingest")"
curl -sS -o /dev/null -w '  http_root=%{http_code} loc=[%{redirect_url}]\n' --max-time 10 http://motosiklet-takip.duckdns.org/

echo "===SERVICES_AND_SCOPE==="
# Explicit .service suffixes: a bare name can resolve ambiguously on this host.
echo -n "caddy: "; systemctl is-active caddy.service
echo -n "traccar: "; systemctl is-active traccar.service
echo -n "moto-probe: "; systemctl is-active moto-probe.service
ss -ltn | grep -E ':(18098|18099)\b' || echo "  (no 18098/18099 listener)"
echo "===PERMS==="
sudo -n ls -ld /var/lib/moto-probe
sudo -n ls -l /var/lib/moto-probe
echo "===PROBE_JOURNAL_WARNINGS==="
sudo -n journalctl -u moto-probe -p warning --no-pager | tail -n 10

echo ""
if [ "$FAIL" -eq 0 ]; then echo "VERIFY_RESULT=PASS"; else echo "VERIFY_RESULT=FAIL"; fi
exit "$FAIL"
