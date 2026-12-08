#!/bin/bash
set -e

echo "=== 1. install binary ==="
install -d -m 0755 /opt/btprovd
install -m 0755 /tmp/btprovd /opt/btprovd/btprovd
ls -l /opt/btprovd/btprovd

echo "=== 2. stop the transient test unit ==="
systemctl stop btprovd-test 2>/dev/null || true
systemctl reset-failed btprovd-test 2>/dev/null || true

echo "=== 3. systemd unit ==="
cat > /etc/systemd/system/btprovd.service <<'EOF'
[Unit]
Description=BLE Wi-Fi provisioning GATT server (Rust)
After=bluetooth.service dbus.service
Requires=bluetooth.service

[Service]
Type=simple
EnvironmentFile=/etc/bt-provision/config.env
ExecStart=/opt/btprovd/btprovd
Restart=on-failure
RestartSec=3
PrivateTmp=true
# Root shell over the authenticated BLE channel needs /etc and /var writable,
# so no ProtectSystem/ReadOnlyPaths here (same rationale as the C backend).

[Install]
WantedBy=multi-user.target
EOF

systemctl daemon-reload
systemctl disable bt-provision 2>/dev/null || true
systemctl stop bt-provision 2>/dev/null || true
systemctl enable btprovd.service
systemctl restart btprovd.service
sleep 4
systemctl is-active btprovd.service
systemctl is-enabled btprovd.service

echo "=== 4. point the healthcheck at btprovd ==="
if [ -f /usr/local/sbin/bt-healthcheck.sh ]; then
  cp -n /usr/local/sbin/bt-healthcheck.sh /usr/local/sbin/bt-healthcheck.sh.c-bak 2>/dev/null || true
  sed -i 's/bt-provision/btprovd/g' /usr/local/sbin/bt-healthcheck.sh
  sed -i 's#/opt/bt-provision#/opt/btprovd#g' /usr/local/sbin/bt-healthcheck.sh
  grep -n 'btprovd' /usr/local/sbin/bt-healthcheck.sh | head -12
  systemctl restart bt-healthcheck 2>/dev/null || true
  systemctl is-active bt-healthcheck || true
fi

echo "=== 5. state ==="
journalctl -u btprovd -n 12 --no-pager | tail -8
busctl call org.bluez /org/bluez/hci0 org.freedesktop.DBus.Properties Get ss org.bluez.LEAdvertisingManager1 ActiveInstances
