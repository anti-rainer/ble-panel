/*
 * constants.h — UUIDs, status codes, flags, and runtime config for the
 * BLE WiFi provisioning GATT server.
 *
 * Passphrase is read from the BT_PROV_PASSPHRASE environment variable
 * (default is a dev-only placeholder that MUST be changed at deployment).
 */
#ifndef BT_PROV_CONSTANTS_H
#define BT_PROV_CONSTANTS_H

#include <glib.h>

/* ---- GATT service + characteristic UUIDs (128-bit, custom) ---------- */
#define BT_PROV_SERVICE_UUID   "c0de2000-0000-1000-8000-00805f9b34fb"
#define BT_PROV_AUTH_UUID      "c0de2001-0000-1000-8000-00805f9b34fb"
#define BT_PROV_WIFI_SSID_UUID "c0de2002-0000-1000-8000-00805f9b34fb"
#define BT_PROV_WIFI_PSK_UUID  "c0de2003-0000-1000-8000-00805f9b34fb"
#define BT_PROV_WIFI_SCAN_UUID "c0de2004-0000-1000-8000-00805f9b34fb"
#define BT_PROV_WIFI_SCAN_RESULTS_UUID "c0de2005-0000-1000-8000-00805f9b34fb"
#define BT_PROV_APPLY_UUID    "c0de2006-0000-1000-8000-00805f9b34fb"
#define BT_PROV_STATUS_UUID    "c0de2007-0000-1000-8000-00805f9b34fb"
#define BT_PROV_DEVICE_INFO_UUID "c0de2008-0000-1000-8000-00805f9b34fb"
#define BT_PROV_WIFI_STATUS_UUID "c0de2009-0000-1000-8000-00805f9b34fb"
#define BT_PROV_KNOWN_NETWORKS_UUID "c0de200a-0000-1000-8000-00805f9b34fb"
#define BT_PROV_WIFI_FORGET_UUID "c0de200b-0000-1000-8000-00805f9b34fb"
#define BT_PROV_TERM_STDIN_UUID  "c0de200c-0000-1000-8000-00805f9b34fb"
#define BT_PROV_TERM_STDOUT_UUID "c0de200d-0000-1000-8000-00805f9b34fb"
#define BT_PROV_TERM_CTRL_UUID   "c0de200e-0000-1000-8000-00805f9b34fb"

#define BT_PROV_HOTSPOT_SSID_UUID      "c0de200f-0000-1000-8000-00805f9b34fb"
#define BT_PROV_HOTSPOT_PSK_UUID       "c0de2010-0000-1000-8000-00805f9b34fb"
#define BT_PROV_HOTSPOT_ENABLE_UUID    "c0de2011-0000-1000-8000-00805f9b34fb"
#define BT_PROV_HOTSPOT_AUTOSTART_UUID "c0de2012-0000-1000-8000-00805f9b34fb"
#define BT_PROV_WIFI_DISCONNECT_UUID   "c0de2013-0000-1000-8000-00805f9b34fb"
#define BT_PROV_HOTSPOT_CONFIG_UUID    "c0de2014-0000-1000-8000-00805f9b34fb"

#define BT_PROV_ADVERTISED_LOCAL_NAME "4G-wifi"  /* fallback if hostname empty */
#define BT_PROV_NMCLI_CON_NAME "btprov"
#define BT_PROV_HOTSPOT_CON_NAME "bthot"

/* ---- Status byte values (exposed via the Status characteristic) ------ */
#define STATUS_IDLE            0
#define STATUS_AUTH_OK         1
#define STATUS_APPLYING        2
#define STATUS_WIFI_CONNECTED  3
#define STATUS_WIFI_FAILED     4
#define STATUS_AUTH_FAILED     6
#define STATUS_RATE_LIMITED    7
#define STATUS_FORGOTTEN       8
#define STATUS_HOTSPOT_ACTIVE  9
#define STATUS_WIFI_DISCONNECTED 10
#define STATUS_HOTSPOT_FAILED  11

/* The BLE advertised local name. Returns the device hostname (sanitized to a
 * valid Bluetooth local name — printable ASCII, spaces→'-', length-limited),
 * falling back to BT_PROV_ADVERTISED_LOCAL_NAME if the hostname is unset or
 * all-unsupported. Computed once at first call then cached. */
const gchar *bt_prov_get_local_name(void);

/* ---- Auth policy --------------------------------------------------- */

/* ---- Auth policy --------------------------------------------------- */
#define AUTH_FAIL_LIMIT    5   /* max failures within the window         */
#define AUTH_FAIL_WINDOW   60  /* sliding window length (seconds)        */
#define AUTH_LOCK_DURATION 60  /* lockout length after threshold hit (s)  */
#define AUTH_IDLE_EXPIRY   300 /* authenticated state clears after idle (s) */

#define DEFAULT_PASSPHRASE "config-1234"

/* Returns the active passphrase (from env, else the dev default). */
const gchar *bt_prov_get_passphrase(void);

#endif /* BT_PROV_CONSTANTS_H */
