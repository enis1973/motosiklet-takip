#!/bin/sh
# READ-ONLY diagnosis: service states, recent logs, OOM, memory, live endpoints.
# Used to decide whether a regression belongs to THIS change or is pre-existing.
set -u

echo "===NOW==="; date -u
echo "===IS_ACTIVE==="; systemctl is-active traccar.service; systemctl is-active caddy.service; systemctl is-active moto-probe.service
echo "===TRACCAR_STATUS==="
systemctl status traccar.service --no-pager -n 12 2>&1 | head -30
echo "===TRACCAR_JOURNAL==="
sudo -n journalctl -u traccar.service -n 25 --no-pager 2>&1 | tail -25
echo "===OOM_SCAN==="
sudo -n dmesg -T 2>/dev/null | grep -iE 'out of memory|oom-kill|killed process' | tail -5 || echo NO_OOM_LINES
echo "===MEM==="; free -m
echo "===DISK==="; df -h / | tail -2
echo "===ENDPOINTS_NOW==="
curl -sS -o /dev/null -w 'web=%{http_code}\n' --max-time 10 https://motosiklet-takip.duckdns.org/
curl -sS -o /dev/null -w 'ingest=%{http_code}\n' --max-time 10 https://motosiklet-takip.duckdns.org/ingest
curl -sS -o /dev/null -w 'probe=%{http_code}\n' --max-time 10 'https://motosiklet-takip.duckdns.org/probe?run=777&step=0'
echo "===PROBE_LISTEN==="; ss -ltn | grep -E ':(18099|5055|8082)\b' || echo NO_MATCH
echo "===TRACCAR_UNIT_AGE==="
# ALWAYS the explicit .service suffix: a bare name resolves ambiguously and
# silently reports dead/0 for an ACTIVE unit (observed on this host).
sudo -n systemctl show traccar.service -p Id -p ActiveState -p SubState -p MainPID -p NRestarts
echo "DIAGNOSE_DONE"
