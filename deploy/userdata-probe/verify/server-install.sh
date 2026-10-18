#!/bin/sh
# Install ONLY the probe package (no /health, no Traccar change, no upgrade).
# Expects the three files already uploaded to /tmp/moto-probe-install/.
set -eu

echo "===UPLOAD_DIR==="
test -f /tmp/moto-probe-install/probe_server.py || { echo MISSING_UPLOAD; exit 3; }
test -f /tmp/moto-probe-install/moto-probe.service || { echo MISSING_UNIT; exit 3; }

echo "===INSTALL_FILES==="
sudo -n install -d -m 0755 /opt/moto-probe
sudo -n install -m 0644 /tmp/moto-probe-install/probe_server.py /opt/moto-probe/probe_server.py
sudo -n install -m 0644 /tmp/moto-probe-install/README.md /opt/moto-probe/README.md
sudo -n sha256sum /opt/moto-probe/probe_server.py

echo "===USER_AND_DATA==="
if ! id -u moto-probe >/dev/null 2>&1; then
  sudo -n useradd --system --home /var/lib/moto-probe --shell /usr/sbin/nologin moto-probe
  echo USER_CREATED
else
  echo USER_ALREADY_PRESENT
fi
sudo -n install -d -m 0700 -o moto-probe -g moto-probe /var/lib/moto-probe

echo "===UNIT==="
sudo -n install -m 0644 /tmp/moto-probe-install/moto-probe.service /etc/systemd/system/moto-probe.service
sudo -n systemctl daemon-reload
sudo -n systemctl enable --now moto-probe
sleep 2
systemctl is-active moto-probe
systemctl is-enabled moto-probe

echo "===LISTEN==="
ss -ltn | grep 18099 || echo NO_LISTENER
echo "===PERMS==="
sudo -n ls -ld /var/lib/moto-probe
sudo -n ls -l /var/lib/moto-probe
echo "===JOURNAL==="
sudo -n journalctl -u moto-probe -n 10 --no-pager
echo "INSTALL_DONE"
