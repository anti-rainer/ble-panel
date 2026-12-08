/*
 * gatt-objects.h — BlueZ 5 GATT server + LE advertisement, C/GIO GDBus.
 *
 * Exposes a custom GATT service with characteristics:
 *   auth, wifi-ssid, wifi-password, apply, status, device-info
 * plus an LEAdvertisement, all under a single org.freedesktop.DBus.ObjectManager
 * root so that bluetoothd sees our hierarchy via GetManagedObjects.
 */
#ifndef BT_PROV_GATT_OBJECTS_H
#define BT_PROV_GATT_OBJECTS_H

#include <glib.h>
#include <gio/gio.h>
#include <stdbool.h>

/* D-Bus object path root for our hierarchy. */
#define BT_PROV_APP_PATH     "/org/btprov"
#define BT_PROV_SERVICE_PATH BT_PROV_APP_PATH "/service0"
#define BT_PROV_ADVERT_PATH  BT_PROV_APP_PATH "/adv0"

typedef struct ProvdApp ProvdApp;

/* Create + register everything (services, characteristics, advertisement,
 * ObjectManager) on the given system-bus connection, then invoke BlueZ's
 * GattManager1.RegisterApplication and LEAdvertisingManager1.RegisterAdvertisement
 * against the supplied adapter path. Returns true on success. */
bool gatt_objects_register(ProvdApp *app,
                           GDBusConnection *conn,
                           const gchar *adapter_path,
                           GError **error);

/* Allocate a fresh app context (no registration). */
ProvdApp *gatt_objects_new(void);

/* Tear down registration and free. */
void gatt_objects_free(ProvdApp *app);

/* Emit a PropertiesChanged on the status characteristic. Exposed so wifi.c /
 * session.c can drive status notifications from the main loop. */
void gatt_objects_emit_status(ProvdApp *app,
                              guint8 status, const gchar *message);

/* WifiResultCb-compatible bridge: (status, message, user_data=app). */
void gatt_objects_emit_status_cb(guint8 status, const gchar *message,
                                 gpointer user_data);

/* Push a single scan result to subscribers. flags bit0=end-of-list,
 * bit1=error. */
void gatt_objects_emit_scan_result(ProvdApp *app, guint8 flags, guint8 signal,
                                   guint8 secured, const gchar *ssid);

/* Per-SSID scan-result bridge for wifi.c's scan worker.
 * (ssid, signal, secured, user_data=app); sends one notify each, finally
 * an end marker is sent separately by gatt_objects_emit_scan_result. */
void gatt_objects_emit_scan_result_cb(const gchar *ssid, guint8 signal,
                                      guint8 secured, gpointer user_data);

/* Send the end-of-scan marker (or the error marker). Matches WifiScanEndCb:
 * (error, user_data=app). */
void gatt_objects_emit_scan_end(gboolean error, gpointer user_data);

/* wifi-status: push [connected][ssid][ip][mode] (mode: 1=AP, 0=STA). */
void gatt_objects_emit_wifi_status(ProvdApp *app, gboolean connected,
                                   const gchar *ssid, const gchar *ip,
                                   gboolean is_hotspot);
void gatt_objects_emit_wifi_status_cb(gboolean connected, const gchar *ssid,
                                      const gchar *ip, gboolean is_hotspot,
                                      gpointer user_data);

/* known-networks: stream a saved SSID, then an end marker. */
void gatt_objects_emit_known_network(const gchar *ssid, gpointer user_data);
void gatt_objects_emit_known_end(gpointer user_data);

/* terminal stdout: raw byte chunk from the PTY (TermOutputCb signature).
 * Called from term.c on the main loop; gated on term_stdout subscription. */
void gatt_objects_emit_term_stdout(const guint8 *data, gsize len,
                                   gpointer user_data);

/* Check if the LE advertisement is still registered; re-register if BlueZ
 * dropped it (happens on connect / multi-connection conflicts). Safe to
 * call periodically. */
void gatt_objects_check_advert(ProvdApp *app);

/* Probe the GATT application registration. RegisterApplication is idempotent
 * when already registered (AlreadyExists is tolerated by the callback). Brings
 * the service back when bluetoothd's plugin reloads drop it — the symptom
 * being a central that scans the advert but then fails GATT service discovery
 * with "No Services matching UUID found". Safe to call periodically. */
void gatt_objects_check_gatt(ProvdApp *app);

#endif /* BT_PROV_GATT_OBJECTS_H */
