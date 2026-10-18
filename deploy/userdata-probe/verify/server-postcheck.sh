#!/bin/sh
# Post-install stability + tidy-up: sample the services, prove nothing else moved,
# install the verify scripts next to the service and remove the temp upload dir.
set -u

echo "===SERVICE_SAMPLES (5x, 1 s apart) ==="
i=1
while [ "$i" -le 5 ]; do
  printf 'sample %s: traccar=%s caddy=%s moto-probe=%s\n' \
    "$i" "$(systemctl is-active traccar.service)" "$(systemctl is-active caddy.service)" "$(systemctl is-active moto-probe.service)"
  i=$((i + 1))
  sleep 1
done
echo "===TRACCAR_SUBSTATE==="
# Explicit suffix: a bare unit name silently reports dead/0 for an ACTIVE unit here.
sudo -n systemctl show traccar.service -p Id -p ActiveState -p SubState -p MainPID -p NRestarts
echo "===TRACCAR_PID_UPTIME==="
sudo -n ps -o pid,etime,rss,cmd -p "$(systemctl show traccar.service -p MainPID --value)" 2>/dev/null || echo NO_PID
echo "===CADDY_SHA_NOW==="; sudo -n sha256sum /etc/caddy/Caddyfile
echo "===CADDY_ROUTES_FINAL==="
grep -nE 'handle|reverse_proxy|respond|redir|key_type|duckdns' /etc/caddy/Caddyfile
echo "===PROBE_UNIT==="
systemctl cat moto-probe | grep -E 'ExecStart|User|UMask|ProtectSystem|NoNewPrivileges'
echo "===PROBE_DATA==="
sudo -n ls -ld /var/lib/moto-probe
sudo -n ls -l /var/lib/moto-probe
echo "===PROBE_LOG_TAIL (3) ==="
sudo -n tail -n 3 /var/lib/moto-probe/probe.jsonl
echo "===INSTALL_VERIFY_SCRIPTS==="
sudo -n install -d -m 0755 /opt/moto-probe/verify
for f in /tmp/moto-probe-install/server-precheck.sh /tmp/moto-probe-install/server-install.sh \
         /tmp/moto-probe-install/server-caddy-apply.sh /tmp/moto-probe-install/server-verify.sh \
         /tmp/moto-probe-install/server-diagnose.sh /tmp/moto-probe-install/server-postcheck.sh; do
  [ -f "$f" ] && sudo -n install -m 0755 "$f" /opt/moto-probe/verify/
done
sudo -n ls -l /opt/moto-probe /opt/moto-probe/verify
echo "===CLEANUP_TMP==="
rm -rf /tmp/moto-probe-install /tmp/Caddyfile.new
ls -d /tmp/moto-probe-install 2>/dev/null && echo TMP_STILL_THERE || echo TMP_REMOVED
echo "POSTCHECK_DONE"
