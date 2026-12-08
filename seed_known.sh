#!/bin/bash
set -e
# Seed the known-network store from the NM profile the device is actually using,
# so the web UI's "saved networks" list has real content.
mkdir -p /etc/bt-provision && chmod 700 /etc/bt-provision
psk=$(nmcli -s -g 802-11-wireless-security.psk connection show JTJD 2>/dev/null || true)
ssid=$(nmcli -g 802-11-wireless.ssid connection show JTJD 2>/dev/null || true)
echo "ssid=$ssid psk_len=${#psk}"

: > /etc/bt-provision/known_networks
: > /etc/bt-provision/known_psks
chmod 600 /etc/bt-provision/known_networks /etc/bt-provision/known_psks

if [ -n "$ssid" ] && [ -n "$psk" ]; then
  printf '%s\n' "$ssid" >> /etc/bt-provision/known_networks
  printf '%s\t%s\n' "$ssid" "$psk" >> /etc/bt-provision/known_psks
fi
echo "--- known_networks ---"; cat /etc/bt-provision/known_networks
echo "--- known_psks (psk masked) ---"; sed 's/\t.*/\t****/' /etc/bt-provision/known_psks
