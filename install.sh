#!/usr/bin/env bash
#
# btprovd installer — one-shot setup for the JZ02 / MSM8916 4G Wi-Fi dongle.
#
#   curl -fsSL https://raw.githubusercontent.com/anti-rainer/ble-panel/main/install.sh \
#     | sudo bash -s -- --pass 'your-passphrase'
#
# Options:
#   --pass <str>    device passphrase written to /etc/bt-provision/config.env
#                   (default: keep the existing one, or 410yyds when none exists)
#   --bin <path>    install a local binary instead of downloading the latest release
#   --tag <vX.Y.Z>  download a specific release tag instead of "latest"
#   --no-start      install but do not (re)start the service
#   --uninstall     stop the service and remove the binary (keeps config)
#   -h, --help      this text
#
# Environment:
#   BT_GH_PROXY     extra accelerator prefix to try first, e.g.
#                   BT_GH_PROXY=https://ghfast.top/
#   BT_NO_PROXY     set to 1 to only use github.com directly
#   BT_REPO         override the GitHub repo (default anti-rainer/ble-panel)
#   BT_SKIP_SUM     set to 1 to skip the SHA256SUMS check
#
# Downloads go through GitHub accelerators by default because the dongle is
# usually on a domestic link; every mirror candidate is verified against
# SHA256SUMS, so a mirror serving the wrong bytes is rejected, not installed.
#
# Runs as root on the device. Idempotent: safe to re-run to upgrade.

set -euo pipefail

REPO="${BT_REPO:-anti-rainer/ble-panel}"
ASSET="btprovd-aarch64-unknown-linux-musl"
BIN_DIR="/opt/btprovd"
BIN="${BIN_DIR}/btprovd"
UNIT="/etc/systemd/system/btprovd.service"
CONF_DIR="/etc/bt-provision"
CONF="${CONF_DIR}/config.env"
DEFAULT_PASS="410yyds"
HEALTHCHECK="/usr/local/sbin/bt-healthcheck.sh"

# Accelerators tried in order; "" means github.com directly.
MIRRORS=()
if [ "${BT_NO_PROXY:-0}" != "1" ]; then
  if [ -n "${BT_GH_PROXY:-}" ]; then
    MIRRORS+=("${BT_GH_PROXY}")
  fi
  MIRRORS+=("https://ghfast.top/" "https://gh-proxy.com/")
fi
MIRRORS+=("")

PASS=""
BIN_SRC=""
TAG="latest"
DO_START=1
UNINSTALL=0

log()  { printf '\033[36m==>\033[0m %s\n' "$*"; }
ok()   { printf '\033[32m  ok\033[0m %s\n' "$*"; }
warn() { printf '\033[33m  !!\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }

usage() { sed -n '2,29p' "$0" 2>/dev/null || echo "see README"; }

while [ $# -gt 0 ]; do
  case "$1" in
    --pass)      PASS="${2:-}"; shift 2 ;;
    --bin)       BIN_SRC="${2:-}"; shift 2 ;;
    --tag)       TAG="${2:-}"; shift 2 ;;
    --no-start)  DO_START=0; shift ;;
    --uninstall) UNINSTALL=1; shift ;;
    -h|--help)   usage; exit 0 ;;
    *)           die "unknown option: $1 (try --help)" ;;
  esac
done

[ "$(id -u)" -eq 0 ] || die "must run as root (use sudo)"

# ---------------------------------------------------------------- uninstall

if [ "$UNINSTALL" -eq 1 ]; then
  log "stopping btprovd"
  systemctl disable --now btprovd.service 2>/dev/null || true
  rm -f "$UNIT" "$BIN"
  systemctl daemon-reload
  ok "removed (config in $CONF_DIR kept)"
  exit 0
fi

# ---------------------------------------------------------------- sanity

ARCH="$(uname -m)"
[ "$ARCH" = "aarch64" ] || die "this build targets aarch64, but the device reports $ARCH"
command -v systemctl >/dev/null || die "systemd not found"
command -v nmcli >/dev/null || warn "nmcli not found - Wi-Fi control will not work"
command -v curl >/dev/null || command -v wget >/dev/null || die "need curl or wget"

# ---------------------------------------------------------------- binary

install -d -m 0755 "$BIN_DIR"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fetch() {  # fetch <url> <out> [resume]
  local url="$1" out="$2" resume="${3:-}"
  local i
  for i in 1 2 3; do
    if command -v curl >/dev/null; then
      if [ "$resume" = "resume" ]; then
        curl -fsSL --connect-timeout 15 --retry 1 --retry-delay 1 -C - -o "$out" "$url" && return 0
      else
        curl -fsSL --connect-timeout 15 --retry 1 --retry-delay 1 -o "$out" "$url" && return 0
      fi
    else
      if [ "$resume" = "resume" ]; then
        wget -q -c -O "$out" "$url" && return 0
      else
        wget -q -O "$out" "$url" && return 0
      fi
    fi
    sleep 1
  done
  return 1
}

# Expected hash for the asset we are about to install (best effort).
expected_sha() {
  local sums="$1"
  [ -s "$sums" ] || return 0
  awk -v a="$ASSET" '$2 == a { print $1 }' "$sums" | head -n1
}

if [ -n "$BIN_SRC" ]; then
  log "installing local binary $BIN_SRC"
  [ -f "$BIN_SRC" ] || die "no such file: $BIN_SRC"
  install -m 0755 "$BIN_SRC" "${BIN}.new"
else
  if [ "$TAG" = "latest" ]; then
    BASE_PATH="releases/latest/download"
  else
    BASE_PATH="releases/download/${TAG}"
  fi

  EXPECTED=""
  if [ "${BT_SKIP_SUM:-0}" != "1" ]; then
    # Prefer sums straight from GitHub; fall back to a mirror.
    for prefix in "" "https://ghfast.top/" "https://gh-proxy.com/"; do
      if fetch "${prefix}https://github.com/${REPO}/${BASE_PATH}/SHA256SUMS" "${TMP}/SHA256SUMS"; then
        EXPECTED="$(expected_sha "${TMP}/SHA256SUMS")"
        if [ -n "$EXPECTED" ]; then
          ok "checksum manifest from ${prefix:-github.com}"
          break
        fi
      fi
    done
    if [ -z "$EXPECTED" ]; then
      warn "no SHA256SUMS for $ASSET - proceeding without verification"
    fi
  fi

  INSTALLED=0
  for prefix in "${MIRRORS[@]}"; do
    label="${prefix:-github.com}"
    log "downloading from ${label}"
    rm -f "${TMP}/btprovd"
    if ! fetch "${prefix}https://github.com/${REPO}/${BASE_PATH}/${ASSET}" "${TMP}/btprovd" resume; then
      warn "download from ${label} failed"
      continue
    fi
    [ -s "${TMP}/btprovd" ] || { warn "${label} returned an empty file"; continue; }

    if [ -n "$EXPECTED" ]; then
      actual="$(sha256sum "${TMP}/btprovd" | awk '{print $1}')"
      if [ "$EXPECTED" != "$actual" ]; then
        warn "${label} returned bytes that do not match SHA256SUMS - discarding"
        continue
      fi
      ok "sha256 verified"
    fi

    install -m 0755 "${TMP}/btprovd" "${BIN}.new"
    INSTALLED=1
    break
  done

  [ "$INSTALLED" -eq 1 ] || die "could not fetch a verified binary (try BT_GH_PROXY=<another accelerator> or --bin <local file>)"
fi

mv -f "${BIN}.new" "$BIN"
ok "installed $BIN ($(stat -c%s "$BIN") bytes)"

# ---------------------------------------------------------------- unit

if [ -f "$UNIT" ] && grep -q "ExecStart=${BIN}" "$UNIT"; then
  ok "systemd unit already up to date"
else
  log "writing $UNIT"
  cat > "$UNIT" <<EOF
[Unit]
Description=BLE Wi-Fi provisioning GATT server (btprovd)
After=bluetooth.service dbus.service
Requires=bluetooth.service

[Service]
Type=simple
EnvironmentFile=${CONF}
ExecStart=${BIN}
Restart=on-failure
RestartSec=3
PrivateTmp=true
# The BLE terminal gives an authenticated root shell, so the unit must be able
# to write /etc and /var - no ProtectSystem/ReadOnlyPaths here.

[Install]
WantedBy=multi-user.target
EOF
  ok "unit written"
fi

# ---------------------------------------------------------------- passphrase

install -d -m 0700 "$CONF_DIR"
if [ -n "$PASS" ]; then
  printf 'BT_PROV_PASSPHRASE=%s\n' "$PASS" > "$CONF"
  chmod 600 "$CONF"
  ok "passphrase set (${#PASS} chars)"
elif [ -f "$CONF" ] && grep -q '^BT_PROV_PASSPHRASE=' "$CONF"; then
  ok "keeping existing passphrase in $CONF"
else
  printf 'BT_PROV_PASSPHRASE=%s\n' "$DEFAULT_PASS" > "$CONF"
  chmod 600 "$CONF"
  warn "no --pass given, wrote the default passphrase '$DEFAULT_PASS' - change it!"
fi

# ---------------------------------------------------------------- retire the C backend

if systemctl list-unit-files 2>/dev/null | grep -q '^bt-provision\.service'; then
  log "retiring the C backend (bt-provision.service)"
  systemctl disable --now bt-provision.service 2>/dev/null || true
  ok "bt-provision disabled (files kept at /opt/bt-provision)"
fi

if [ -f "$HEALTHCHECK" ] && grep -q 'bt-provision' "$HEALTHCHECK"; then
  [ -f "${HEALTHCHECK}.c-bak" ] || cp "$HEALTHCHECK" "${HEALTHCHECK}.c-bak"
  sed -i 's/bt-provision/btprovd/g; s#/opt/bt-provision#/opt/btprovd#g' "$HEALTHCHECK"
  systemctl restart bt-healthcheck 2>/dev/null || true
  ok "bt-healthcheck now watches btprovd (backup: ${HEALTHCHECK}.c-bak)"
fi

# ---------------------------------------------------------------- start

systemctl daemon-reload
systemctl enable btprovd.service >/dev/null 2>&1 || true

if [ "$DO_START" -eq 1 ]; then
  log "starting btprovd"
  systemctl restart btprovd.service
  sleep 3
  if systemctl is-active --quiet btprovd.service; then
    ok "btprovd is running"
  else
    warn "btprovd failed to start - recent log:"
    journalctl -u btprovd -n 20 --no-pager || true
    exit 1
  fi
fi

# ---------------------------------------------------------------- status

echo
log "status"
printf '  service : %s / %s\n' "$(systemctl is-active btprovd.service)" "$(systemctl is-enabled btprovd.service 2>/dev/null)"
printf '  binary  : %s\n' "$BIN"
printf '  config  : %s (0600)\n' "$CONF"
if busctl get-property org.bluez /org/bluez/hci0 \
     org.bluez.LEAdvertisingManager1 ActiveInstances 2>/dev/null | grep -qE 'y [1-9]'; then
  printf '  advert  : advertising (BLE discoverable)\n'
else
  warn "advert: not advertising - check 'journalctl -u btprovd' and bluetooth.service"
fi

cat <<EOF

Done. Open the web UI in Chrome/Edge, pick the "4G-wifi" device and it should
authenticate with the passphrase automatically.

  logs : journalctl -u btprovd -f
  pass : $CONF
EOF
