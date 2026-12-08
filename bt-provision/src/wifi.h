/*
 * wifi.h — apply WiFi configuration via NetworkManager (nmcli).
 */
#ifndef BT_PROV_WIFI_H
#define BT_PROV_WIFI_H

#include <glib.h>
#include <stdbool.h>

/* Callback delivered on the GMainLoop when an apply attempt settles.
 * status is a STATUS_* byte; message is a short human string. */
typedef void (*WifiResultCb)(guint8 status, const gchar *message, gpointer user_data);

/* Per-SSID result delivered on the GMainLoop during a scan.
 * ssid is UTF-8; signal 0-100; secured 0/1. */
typedef void (*WifiScanItemCb)(const gchar *ssid, guint8 signal,
                               guint8 secured, gpointer user_data);

/* Delivered once when the scan completes; error=TRUE if the scan failed. */
typedef void (*WifiScanEndCb)(gboolean error, gpointer user_data);

/* wifi-status poll result: connected, ssid (may be empty), ip (may be empty),
 * is_hotspot TRUE if wlan0 is currently in AP (hotspot) mode.
 * (mirrors the wifi-status payload: [connected][ssid_len][ssid][ip_len][ip][mode]) */
typedef void (*WifiStatusCb)(gboolean connected, const gchar *ssid,
                             const gchar *ip, gboolean is_hotspot,
                             gpointer user_data);

/* One saved SSID delivered to the caller; end_cb fires once at the end. */
typedef void (*KnownItemCb)(const gchar *ssid, gpointer user_data);
typedef void (*KnownEndCb)(gpointer user_data);

/* Buffers holding the most recently written SSID/PSK (UTF-8, NUL-terminated).
 * Written by the GATT characteristic handlers. */
void wifi_set_ssid(const gchar *ssid);
void wifi_set_psk(const gchar *psk);

/* Get a snapshot of the buffered SSID/PSK into caller-owned g_malloc buffers.
 * Returns true if both are non-empty. */
bool wifi_get_buffered(gchar **out_ssid, gchar **out_psk);

/* ---- Hotspot (AP mode) ---- *
 * Parallel to the STA apply path but drives `nmcli device wifi hotspot`.
 * ssid is required; psk may be NULL/empty for an open hotspot. On success the
 * SSID/PSK are written back to /etc/bt-provision/hotspot.env (0600 root-only)
 * so the web form prefills next time and the autostart-on-boot path can
 * re-create the same hotspot. */
void wifi_set_hotspot_ssid(const gchar *ssid);
void wifi_set_hotspot_psk(const gchar *psk);
/* Get buffered hotspot SSID/PSK. out_ssid/out_psk are caller-owned; out_psk
 * will be NULL if PSK was empty (open hotspot). Returns TRUE if SSID is set. */
bool wifi_get_hotspot_buffered(gchar **out_ssid, gchar **out_psk);
/* Kick off `nmcli device wifi hotspot` on a worker. Writes hotspot.env on success. */
void wifi_hotspot_apply_async(WifiResultCb on_result, gpointer user_data);

/* Disconnect wlan0 entirely (works whether STA or AP). */
void wifi_disconnect_async(WifiResultCb on_result, gpointer user_data);

/* Toggle hotspot.env's autostart flag (the boot-time "auto open hotspot" bit).
 * enable=TRUE sets it; FALSE clears. No nmcli call — only edits the file so
 * the next device boot reads the updated value. */
void wifi_hotspot_autostart_set(gboolean enable);

/* Load hotspot.env into caller-owned buffers. autostart_out receives the
 * autostart flag (0/1); ssid_out/psk_out may be NULL/empty if unset. Returns
 * TRUE if the file existed and had an SSID. */
gboolean wifi_hotspot_config_load(gboolean *autostart_out,
                                  gchar **ssid_out, gchar **psk_out);

/* Called from gatt-server.c at boot: if hotspot.env says autostart and an SSID
 * is stored, kick off wifi_hotspot_apply_async (fire-and-forget, result shows
 * up via the wifi-status poller). Otherwise a no-op (NetworkManager's own
 * autoconnect handles STA). */
void wifi_hotspot_autostart_on_boot(void);

/* Trigger nmcli apply on a worker thread. on_result is called from the
 * GMainLoop (via g_idle_add) when the attempt settles.
 * SSID/PSK are passed safely as argv (no shell). */
void wifi_apply_async(WifiResultCb on_result, gpointer user_data);

/* Trigger an nmcli wifi scan on a worker thread. Each found network is
 * reported via on_item (on the GMainLoop); on_end is called once when the
 * scan settles (or on error). */
void wifi_scan_async(WifiScanItemCb on_item, WifiScanEndCb on_end,
                     gpointer user_data);

/* Poll current wlan0 status (SSID + IP). Async; result on main loop. */
void wifi_status_poll_async(WifiStatusCb on_result, gpointer user_data);

/* Saved-network store: persist on successful apply, fetch PSK for reconnect,
 * stream the saved SSID list, and auto-fill PSK in the apply buffer when
 * only an SSID was written and it matches a saved network. */
void wifi_known_store(const gchar *ssid, const gchar *psk);
gchar *wifi_known_get_psk(const gchar *ssid);
void wifi_complete_psk_if_known(void);
void wifi_known_list_push(KnownItemCb item_cb, KnownEndCb end_cb,
                          gpointer user_data);
/* Forget a saved SSID: remove from both known-store files, and delete the
 * btprov NM profile if it currently points at this SSID. Returns TRUE if
 * the active profile was deleted (caller should refresh wifi-status). */
gboolean wifi_known_forget(const gchar *ssid);

#endif /* BT_PROV_WIFI_H */
