#!/bin/sh
# READ-ONLY pre-check + Caddyfile backup + HTTPS baseline.
# Run as ubuntu:  ssh ... 'bash -s' < server-precheck.sh
set -u

echo "===IDENTITY==="; id -un; hostname
echo "===SERVICES==="; systemctl is-active caddy; systemctl is-active traccar
echo "===PORTS==="; ss -ltn | awk '{print $4}' | grep -E ':(22|80|443|5055|8082|18098|18099)$' | sort -u
echo "===CADDY_SHA_BEFORE==="; sudo -n sha256sum /etc/caddy/Caddyfile
echo "===CADDY_ROUTES_BEFORE==="
grep -nE 'handle|reverse_proxy|respond|redir|key_type|duckdns' /etc/caddy/Caddyfile
echo "===PROBE_STATE==="
test -d /opt/moto-probe && echo OPT_EXISTS || echo OPT_ABSENT
id -u moto-probe >/dev/null 2>&1 && echo USER_moto-probe_EXISTS || echo USER_moto-probe_ABSENT
echo "===BACKUP==="
TS=$(date +%Y%m%d-%H%M%S)
sudo -n install -m 600 -o root -g root /etc/caddy/Caddyfile "/root/Caddyfile.bak-$TS"
sudo -n ls -l "/root/Caddyfile.bak-$TS"
sudo -n sha256sum "/root/Caddyfile.bak-$TS"
echo "BACKUP_PATH=/root/Caddyfile.bak-$TS"
echo "===BASELINE_HTTPS==="
curl -sS -o /dev/null -w 'web=%{http_code} redirect=[%{redirect_url}]\n' --max-time 10 https://motosiklet-takip.duckdns.org/
curl -sS -o /dev/null -w 'ingest=%{http_code} redirect=[%{redirect_url}]\n' --max-time 10 https://motosiklet-takip.duckdns.org/ingest
curl -sS -o /dev/null -w 'probe_before=%{http_code} redirect=[%{redirect_url}]\n' --max-time 10 'https://motosiklet-takip.duckdns.org/probe?run=1&step=0'
echo "===BASELINE_HTTP==="
curl -sS -o /dev/null -w 'http_root=%{http_code} loc=[%{redirect_url}]\n' --max-time 10 http://motosiklet-takip.duckdns.org/
echo "PRECHECK_DONE"
