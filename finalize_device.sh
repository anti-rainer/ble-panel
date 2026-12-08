#!/bin/bash
echo "=== stop tracing / clean temp ==="
pkill btmon 2>/dev/null && echo "btmon stopped" || echo "btmon not running"
rm -f /tmp/btmon.txt /tmp/btmon.log
echo
echo "=== services ==="
systemctl is-active btprovd bt-healthcheck bluetooth
systemctl is-enabled btprovd bt-provision
echo
echo "=== binary ==="
ls -l /opt/btprovd/btprovd
echo
echo "=== resources ==="
systemctl show btprovd -p MemoryCurrent -p CPUUsageNSec | sed 's/^/  /'
free -m | sed -n '1,2p'
echo
echo "=== advert ==="
busctl call org.bluez /org/bluez/hci0 org.freedesktop.DBus.Properties Get ss org.bluez.LEAdvertisingManager1 ActiveInstances
echo
echo "=== last log ==="
journalctl -u btprovd -n 6 --no-pager | grep -v 'systemd\[1\]'
