/*
 * gatt-objects.c — BlueZ 5 GATT server + LE advertisement, C/GIO GDBus.
 *
 * Registers a custom GATT service (auth / wifi-ssid / wifi-password / apply /
 * status / device-info) and an LEAdvertisement under a single ObjectManager
 * root, then calls GattManager1.RegisterApplication and
 * LEAdvertisingManager1.RegisterAdvertisement on bluetoothd.
 *
 * Pattern follows BlueZ tools/gatt-service.c (property tables) + the GIO
 * register_object + manual ObjectManager style.
 */
#include "gatt-objects.h"
#include "constants.h"
#include "session.h"
#include "wifi.h"
#include "term.h"

#include <string.h>
#include <stdlib.h>

/* ---- characteristic indices (used by the app struct + tables) --------- */
enum {
    IDX_AUTH = 0,
    IDX_SSID,
    IDX_PSK,
    IDX_APPLY,
    IDX_STATUS,
    IDX_INFO,
    IDX_SCAN,        /* write: trigger wifi scan */
    IDX_SCAN_RESULTS,/* read+notify: scan results stream */
    IDX_WIFI_STATUS, /* read+notify: current SSID + IP + connected + mode */
    IDX_KNOWN_NETS,  /* read+notify: known (saved) SSIDs */
    IDX_FORGET,      /* write: forget a saved network */
    IDX_TERM_STDIN,  /* write: terminal input → PTY master */
    IDX_TERM_STDOUT, /* read+notify: PTY output → web terminal */
    IDX_TERM_CTRL,   /* write: resize + keepalive ping */
    IDX_HOTSPOT_SSID, /* write: buffer hotspot SSID */
    IDX_HOTSPOT_PSK,  /* write: buffer hotspot PSK (empty = open hotspot) */
    IDX_HOTSPOT_ENABLE, /* write: [1] → nmcli device wifi hotspot */
    IDX_HOTSPOT_AUTOSTART, /* write: [1]/[0] toggle boot autostart flag */
    IDX_WIFI_DISCONNECT, /* write: [1] → nmcli device disconnect wlan0 */
    IDX_HOTSPOT_CONFIG  /* read: hotspot.env (autostart + ssid + psk) */
};
#define NUM_CHARS 20

/* The "app" holds everything the vtable callbacks need. */
struct ProvdApp {
    GDBusConnection *conn;
    gchar *adapter_path;

    /* registration IDs returned by g_dbus_connection_register_object */
    guint root_id;            /* ObjectManager at BT_PROV_APP_PATH     */
    guint service_id;
    guint char_ids[NUM_CHARS];
    guint advert_id;

    /* characteristic index → path mapping */
    const gchar *char_paths[NUM_CHARS];

    /* notify state for the status characteristic */
    gboolean status_notifying;
    guint8   last_status;
    gchar    last_message[256];

    /* notify state for the scan-results characteristic + ongoing scan lock */
    gboolean scan_results_notifying;
    gboolean scan_in_progress;

    /* notify state for wifi-status + known-networks characteristics */
    gboolean wifi_status_notifying;
    gboolean known_nets_notifying;
    gboolean last_wifi_connected;
    gboolean last_wifi_is_hotspot;
    gchar    last_wifi_ssid[33];
    gchar    last_wifi_ip[48];

    /* notify state for the terminal stdout characteristic */
    gboolean term_stdout_notifying;

    Session session;
    gboolean disabled;        /* set when in-band disable requested */
};

/* Global single-instance app — vtable callbacks reach it via g_app. */
static ProvdApp *g_app = NULL;

/* ---- introspection XML for each interface we implement -------------- */
static const gchar SERVICE_INTROSPECTION_XML[] =
    "<node>"
    "  <interface name='org.bluez.GattService1'>"
    "    <property name='UUID' type='s' access='read'/>"
    "    <property name='Primary' type='b' access='read'/>"
    "    <property name='Device' type='o' access='read'/>"
    "    <property name='Includes' type='as' access='read'/>"
    "  </interface>"
    "</node>";

static const gchar CHRC_INTROSPECTION_XML[] =
    "<node>"
    "  <interface name='org.bluez.GattCharacteristic1'>"
    "    <method name='ReadValue'>"
    "      <arg type='a{sv}' name='options' direction='in'/>"
    "      <arg type='ay' name='value' direction='out'/>"
    "    </method>"
    "    <method name='WriteValue'>"
    "      <arg type='ay' name='value' direction='in'/>"
    "      <arg type='a{sv}' name='options' direction='in'/>"
    "    </method>"
    "    <method name='StartNotify'/>"
    "    <method name='StopNotify'/>"
    "    <property name='Service' type='o' access='read'/>"
    "    <property name='UUID' type='s' access='read'/>"
    "    <property name='Flags' type='as' access='read'/>"
    "    <property name='Notifying' type='b' access='read'/>"
    "    <property name='Descriptors' type='ao' access='read'/>"
    "  </interface>"
    "</node>";

static const gchar ADVERT_INTROSPECTION_XML[] =
    "<node>"
    "  <interface name='org.bluez.LEAdvertisement1'>"
    "    <method name='Release'/>"
    "    <property name='Type' type='s' access='read'/>"
    "    <property name='ServiceUUIDs' type='as' access='read'/>"
    "    <property name='LocalName' type='s' access='read'/>"
    "    <property name='Discoverable' type='b' access='read'/>"
    "    <property name='Includes' type='as' access='read'/>"
    "  </interface>"
    "</node>";

static const gchar OM_INTROSPECTION_XML[] =
    "<node>"
    "  <interface name='org.freedesktop.DBus.ObjectManager'>"
    "    <method name='GetManagedObjects'>"
    "      <arg type='a{oa{sa{sv}}}' name='objects' direction='out'/>"
    "    </method>"
    "  </interface>"
    "</node>";

/* ---- characteristic table ------------------------------------------- */
static const struct {
    const gchar *uuid;
    const gchar *path_suffix;
    const gchar *flags[5];   /* sentinel-terminated; 4 max + trailing NULL */
} g_chars[NUM_CHARS] = {
    /* All characteristics are open (no encrypt-* flag). On Windows/Linux,
     * Chrome Web Bluetooth does not auto-bond when an encrypted char rejects
     * with Insufficient Authentication — it just fails the GATT op. To support
     * all three platforms uniformly without requiring OS-level pairing, the
     * BLE link stays unencrypted and the application-layer passphrase on the
     * auth characteristic is the real gate (rate-limited, constant-time). */
    [IDX_AUTH]   = { BT_PROV_AUTH_UUID,      "/char0",
                     { "write", NULL } },
    [IDX_SSID]   = { BT_PROV_WIFI_SSID_UUID, "/char1",
                     { "write", NULL } },
    [IDX_PSK]    = { BT_PROV_WIFI_PSK_UUID,  "/char2",
                     { "write", NULL } },
    [IDX_APPLY]  = { BT_PROV_APPLY_UUID,     "/char3",
                     { "write", NULL } },
    [IDX_STATUS] = { BT_PROV_STATUS_UUID,    "/char4",
                     { "read", "notify", NULL } },
    [IDX_INFO]   = { BT_PROV_DEVICE_INFO_UUID, "/char5",
                     { "read", NULL } },
    [IDX_SCAN]   = { BT_PROV_WIFI_SCAN_UUID, "/char6",
                     { "write", NULL } },
    [IDX_SCAN_RESULTS] = { BT_PROV_WIFI_SCAN_RESULTS_UUID, "/char7",
                     { "read", "notify", NULL } },
    [IDX_WIFI_STATUS] = { BT_PROV_WIFI_STATUS_UUID, "/char8",
                     { "read", "notify", NULL } },
    [IDX_KNOWN_NETS] = { BT_PROV_KNOWN_NETWORKS_UUID, "/char9",
                     { "read", "notify", NULL } },
    [IDX_FORGET] = { BT_PROV_WIFI_FORGET_UUID, "/char10",
                     { "write", NULL } },
    [IDX_TERM_STDIN]  = { BT_PROV_TERM_STDIN_UUID,  "/char11",
                     { "write", NULL } },
    [IDX_TERM_STDOUT] = { BT_PROV_TERM_STDOUT_UUID, "/char12",
                     { "read", "notify", NULL } },
    [IDX_TERM_CTRL]   = { BT_PROV_TERM_CTRL_UUID,   "/char13",
                     { "write", NULL } },
    [IDX_HOTSPOT_SSID] = { BT_PROV_HOTSPOT_SSID_UUID, "/char14",
                     { "write", NULL } },
    [IDX_HOTSPOT_PSK]  = { BT_PROV_HOTSPOT_PSK_UUID,  "/char15",
                     { "write", NULL } },
    [IDX_HOTSPOT_ENABLE] = { BT_PROV_HOTSPOT_ENABLE_UUID, "/char16",
                     { "write", NULL } },
    [IDX_HOTSPOT_AUTOSTART] = { BT_PROV_HOTSPOT_AUTOSTART_UUID, "/char17",
                     { "write", NULL } },
    [IDX_WIFI_DISCONNECT] = { BT_PROV_WIFI_DISCONNECT_UUID, "/char18",
                     { "write", NULL } },
    [IDX_HOTSPOT_CONFIG] = { BT_PROV_HOTSPOT_CONFIG_UUID, "/char19",
                     { "read", NULL } },
};

/* ---- helpers -------------------------------------------------------- */
/* Forward declarations (async registration callbacks, defined below). */
static void register_app_cb(GObject *source, GAsyncResult *res, gpointer user_data);
static void register_advert_cb(GObject *source, GAsyncResult *res, gpointer user_data);

static GVariant *ay_from_bytes(const guint8 *data, gsize len)
{
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("ay"));
    for (gsize i = 0; i < len; i++)
        g_variant_builder_add(&b, "y", data[i]);
    return g_variant_builder_end(&b);
}

static void bytes_from_ay(GVariant *variant, guint8 **out, gsize *out_len)
{
    gsize n = 0;
    const guint8 *data = g_variant_get_fixed_array(variant, &n, sizeof(guint8));
    guint8 *copy = g_malloc(n + 1);
    memcpy(copy, data, n);
    copy[n] = 0;
    *out = copy;
    *out_len = n;
}

static GVariant *strv_variant(const gchar *const *strs)
{
    return g_variant_new_strv(strs, -1);
}

/* ---- status notification ------------------------------------------- */
void gatt_objects_emit_status(ProvdApp *app, guint8 status, const gchar *message)
{
    app->last_status = status;
    g_strlcpy(app->last_message, message ? message : "", sizeof(app->last_message));

    if (!app->status_notifying)
        return;

    guint8 payload[1 + 1 + 255];
    gsize mlen = strlen(app->last_message);
    if (mlen > 253) mlen = 253;
    payload[0] = status;
    payload[1] = 0;
    memcpy(payload + 2, app->last_message, mlen);

    GVariant *value = ay_from_bytes(payload, 2 + mlen);

    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "Value", value);

    GVariant *body[] = {
        g_variant_new_string("org.bluez.GattCharacteristic1"),
        g_variant_builder_end(&b),
        g_variant_new_strv(NULL, 0)
    };

    GError *err = NULL;
    g_dbus_connection_emit_signal(app->conn, NULL,
        app->char_paths[IDX_STATUS],
        "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new_tuple(body, 3), &err);
    if (err) {
        g_warning("emit PropertiesChanged failed: %s", err->message);
        g_error_free(err);
    }
}

/* Emit a PropertiesChanged(Value) for an arbitrary characteristic. Used by
 * the scan-results stream. */
static void emit_chrc_value(ProvdApp *app, int idx,
                            const guint8 *data, gsize len)
{
    GVariant *value = ay_from_bytes(data, len);
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "Value", value);

    GVariant *body[] = {
        g_variant_new_string("org.bluez.GattCharacteristic1"),
        g_variant_builder_end(&b),
        g_variant_new_strv(NULL, 0)
    };

    GError *err = NULL;
    g_dbus_connection_emit_signal(app->conn, NULL,
        app->char_paths[idx],
        "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new_tuple(body, 3), &err);
    if (err) {
        g_warning("emit PropertiesChanged failed: %s", err->message);
        g_error_free(err);
    }
}

/* Push a single scan result (or the end marker) to connected subscribers. */
void gatt_objects_emit_scan_result(ProvdApp *app,
                                   guint8 flags, guint8 signal,
                                   guint8 secured,
                                   const gchar *ssid)
{
    /* payload: [flags][signal][secured][ssid_len][ssid...] */
    guint8 payload[4 + 32];
    gsize slen = ssid ? strlen(ssid) : 0;
    if (slen > 32) slen = 32;
    payload[0] = flags;
    payload[1] = signal;
    payload[2] = secured;
    payload[3] = (guint8)slen;
    if (slen) memcpy(payload + 4, ssid, slen);

    if (app->scan_results_notifying)
        emit_chrc_value(app, IDX_SCAN_RESULTS, payload, 4 + slen);
}

/* Per-SSID callback for the scan worker (flags=0 → mid-list item). */
void gatt_objects_emit_scan_result_cb(const gchar *ssid, guint8 signal,
                                      guint8 secured, gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    gatt_objects_emit_scan_result(app, 0, signal, secured, ssid ? ssid : "");
}

/* End-of-scan marker (flags bit0=1), or error marker (bit1=1).
 * Signature matches WifiScanEndCb: (error, user_data=app). */
void gatt_objects_emit_scan_end(gboolean error, gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    guint8 flags = 0x01;            /* end of list */
    if (error) flags |= 0x02;
    gatt_objects_emit_scan_result(app, flags, 0, 0, "");
    app->scan_in_progress = FALSE;
}

/* ---- wifi-status characteristic ---- *
 * payload: [connected][ssid_len][ssid...][ip_len][ip...]
 * Emits a notify (and caches for the initial ReadValue). connected is 0/1.
 */
void gatt_objects_emit_wifi_status(ProvdApp *app, gboolean connected,
                                   const gchar *ssid, const gchar *ip,
                                   gboolean is_hotspot)
{
    app->last_wifi_connected = connected;
    app->last_wifi_is_hotspot = is_hotspot;
    g_strlcpy(app->last_wifi_ssid, ssid ? ssid : "", sizeof(app->last_wifi_ssid));
    g_strlcpy(app->last_wifi_ip, ip ? ip : "", sizeof(app->last_wifi_ip));

    if (!app->wifi_status_notifying)
        return;

    guint8 payload[1 + 1 + 32 + 1 + 47 + 1];
    gssize slen = strlen(app->last_wifi_ssid);
    if (slen > 32) slen = 32;
    gssize ilen = strlen(app->last_wifi_ip);
    if (ilen > 47) ilen = 47;
    payload[0] = connected ? 1 : 0;
    payload[1] = (guint8)slen;
    memcpy(payload + 2, app->last_wifi_ssid, slen);
    payload[2 + slen] = (guint8)ilen;
    memcpy(payload + 2 + slen + 1, app->last_wifi_ip, ilen);
    /* trailing mode byte: 0=STA, 1=AP — web reads it only if present, so old
     * clients that don't expect it are unaffected. */
    payload[2 + slen + 1 + ilen] = is_hotspot ? 1 : 0;
    emit_chrc_value(app, IDX_WIFI_STATUS, payload, 2 + slen + 1 + ilen + 1);
}

/* ---- known-networks characteristic ---- *
 * One notify per saved SSID, then an end marker. Payload per item matches
 * scan-results: [flags=0][signal=0][secured=?][ssid_len][ssid]; end is
 * flags bit0=1. secured defaults to 1 (saved networks were secured; if an
 * open network was saved it still works, the call site passes it).
 */
/* KnownItemCb-compatible: (ssid, user_data=app). */
void gatt_objects_emit_known_network(const gchar *ssid, gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    if (!app->known_nets_notifying) return;
    gatt_objects_emit_scan_result(app, 0, 0, 0, ssid ? ssid : "");
}

/* KnownEndCb-compatible: (user_data=app). */
void gatt_objects_emit_known_end(gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    if (!app->known_nets_notifying) return;
    gatt_objects_emit_scan_result(app, 0x01, 0, 0, "");
}

/* WifiStatusCb-compatible: (connected, ssid, ip, is_hotspot, user_data=app). */
void gatt_objects_emit_wifi_status_cb(gboolean connected, const gchar *ssid,
                                      const gchar *ip, gboolean is_hotspot,
                                      gpointer user_data)
{
    gatt_objects_emit_wifi_status((ProvdApp *)user_data, connected, ssid, ip,
                                  is_hotspot);
}

/* ---- terminal stdout characteristic ---- *
 * Raw byte stream from the PTY. Called from term.c's IO watch on the main
 * loop (TermOutputCb signature). No chunking here — term.c already slices to
 * ≤180-byte pieces; this just forwards to the standard notify path, gated on
 * whether anyone is subscribed. */
void gatt_objects_emit_term_stdout(const guint8 *data, gsize len,
                                   gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    if (!app || !app->term_stdout_notifying || !data || !len)
        return;
    emit_chrc_value(app, IDX_TERM_STDOUT, data, len);
}

/* ---- characteristic method handler --------------------------------- */
static void handle_read_value(ProvdApp *app, int idx,
                              GDBusMethodInvocation *inv)
{
    guint8 *data = NULL;
    gsize len = 0;

    switch (idx) {
    case IDX_STATUS: {
        guint8 payload[1 + 1 + 255];
        gsize mlen = strlen(app->last_message);
        if (mlen > 253) mlen = 253;
        payload[0] = app->last_status;
        payload[1] = 0;
        memcpy(payload + 2, app->last_message, mlen);
        data = g_memdup2(payload, 2 + mlen);
        len = 2 + mlen;
        break;
    }
    case IDX_INFO: {
        const gchar *info = "410 provisioning";
        data = (guint8 *)g_strdup(info);
        len = strlen(info);
        break;
    }
    case IDX_SCAN_RESULTS: {
        /* Initial read returns an end-marker (no cached results). Real
         * results are delivered via notifications. */
        static const guint8 end_pkt[4] = { 0x01, 0, 0, 0 };
        data = g_memdup2(end_pkt, 4);
        len = 4;
        break;
    }
    case IDX_WIFI_STATUS: {
        guint8 payload[1 + 1 + 32 + 1 + 47 + 1];
        gssize slen = strlen(app->last_wifi_ssid);
        if (slen > 32) slen = 32;
        gssize ilen = strlen(app->last_wifi_ip);
        if (ilen > 47) ilen = 47;
        payload[0] = app->last_wifi_connected ? 1 : 0;
        payload[1] = (guint8)slen;
        memcpy(payload + 2, app->last_wifi_ssid, slen);
        payload[2 + slen] = (guint8)ilen;
        memcpy(payload + 2 + slen + 1, app->last_wifi_ip, ilen);
        payload[2 + slen + 1 + ilen] = app->last_wifi_is_hotspot ? 1 : 0;
        data = g_memdup2(payload, 2 + slen + 1 + ilen + 1);
        len = 2 + slen + 1 + ilen + 1;
        break;
    }
    case IDX_KNOWN_NETS: {
        /* End marker; real list comes via notify. */
        static const guint8 end_pkt[4] = { 0x01, 0, 0, 0 };
        data = g_memdup2(end_pkt, 4);
        len = 4;
        break;
    }
    case IDX_TERM_STDOUT: {
        /* Initial read returns nothing; live output arrives via notify. */
        static const guint8 empty[1] = { 0 };
        data = g_memdup2(empty, 1);
        len = 1;
        break;
    }
    case IDX_HOTSPOT_CONFIG: {
        /* [autostart:1][ssid_len:1][ssid..][psk_len:1][psk..] */
        gboolean autostart = FALSE;
        gchar *ssid = NULL, *psk = NULL;
        wifi_hotspot_config_load(&autostart, &ssid, &psk);
        gssize slen = ssid ? strlen(ssid) : 0;
        if (slen > 32) slen = 32;
        gssize plen = psk ? strlen(psk) : 0;
        if (plen > 63) plen = 63;
        guint8 *p = g_malloc(1 + 1 + slen + 1 + plen);
        p[0] = autostart ? 1 : 0;
        p[1] = (guint8)slen;
        if (slen) memcpy(p + 2, ssid, slen);
        p[2 + slen] = (guint8)plen;
        if (plen) memcpy(p + 2 + slen + 1, psk, plen);
        data = p;
        len = 1 + 1 + slen + 1 + plen;
        g_free(ssid); g_free(psk);
        break;
    }
    default:
        /* write-only characteristics */
        g_dbus_method_invocation_return_dbus_error(inv,
            "org.bluez.Error.NotPermitted", "write-only");
        return;
    }

    GVariant *value = ay_from_bytes(data, len);
    g_dbus_method_invocation_return_value(inv, g_variant_new_tuple(&value, 1));
    g_free(data);
}

static void handle_write_value(ProvdApp *app, int idx,
                               GVariant *value, GDBusMethodInvocation *inv)
{
    guint8 *buf = NULL;
    gsize len = 0;
    bytes_from_ay(value, &buf, &len);

    /* Enforce encryption on the link: BlueZ's encrypt-write flag already
     * guarantees the bearer is encrypted, but we also gate app logic on auth
     * for the config characteristics. */

    switch (idx) {
    case IDX_AUTH: {
        if (session_is_locked(&app->session)) {
            gatt_objects_emit_status(app, STATUS_RATE_LIMITED, "rate limited");
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "rate limited");
            g_free(buf);
            return;
        }
        gboolean ok = session_authenticate(&app->session, (const gchar *)buf);
        if (ok)
            gatt_objects_emit_status(app, STATUS_AUTH_OK, "auth ok");
        else
            gatt_objects_emit_status(app, STATUS_AUTH_FAILED, "auth failed");
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    }
    case IDX_SSID:
    case IDX_PSK:
        if (!session_is_authenticated(&app->session)) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "not authenticated");
            g_free(buf);
            return;
        }
        session_touch(&app->session);
        if (idx == IDX_SSID)
            wifi_set_ssid((const gchar *)buf);
        else
            wifi_set_psk((const gchar *)buf);
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    case IDX_APPLY:
        if (!session_is_authenticated(&app->session)) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "not authenticated");
            g_free(buf);
            return;
        }
        session_touch(&app->session);
        /* If the web page only wrote an SSID (reconnect to a known network),
         * auto-fill PSK from the saved store. */
        wifi_complete_psk_if_known();
        gatt_objects_emit_status(app, STATUS_APPLYING, "applying");
        wifi_apply_async(gatt_objects_emit_status_cb, app);
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    case IDX_SCAN:
        if (!session_is_authenticated(&app->session)) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "not authenticated");
            g_free(buf);
            return;
        }
        if (app->scan_in_progress) {
            /* a scan is already running; ignore the re-trigger */
            g_dbus_method_invocation_return_value(inv, NULL);
            break;
        }
        app->scan_in_progress = TRUE;
        session_touch(&app->session);
        wifi_scan_async(gatt_objects_emit_scan_result_cb,
                        gatt_objects_emit_scan_end, app);
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    case IDX_FORGET: {
        if (!session_is_authenticated(&app->session)) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "not authenticated");
            g_free(buf);
            return;
        }
        session_touch(&app->session);
        /* Forget the saved SSID from the store + NM profile if it is the
         * currently-active connection. buf is NUL-terminated SSID. */
        gboolean was_active = wifi_known_forget((const gchar *)buf);
        gatt_objects_emit_status(app, STATUS_FORGOTTEN,
                                 was_active ? "forgotten+disconnected" : "forgotten");
        /* Re-stream the known list (end marker first clears the client set,
         * then the fresh list is pushed). */
        if (app->known_nets_notifying) {
            gatt_objects_emit_known_end((gpointer)app);
            wifi_known_list_push(gatt_objects_emit_known_network,
                                 gatt_objects_emit_known_end, app);
        }
        /* If we deleted the active profile, the wifi-status cache is stale;
         * queue a fresh poll. */
        if (was_active)
            wifi_status_poll_async(gatt_objects_emit_wifi_status_cb, app);
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    }
    case IDX_TERM_STDIN:
        if (!session_is_authenticated(&app->session)) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "not authenticated");
            g_free(buf);
            return;
        }
        session_touch(&app->session);
        /* Start the PTY lazily if a write arrives before StartNotify did. */
        if (!term_is_running() && !term_start()) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.Failed", "terminal unavailable");
            g_free(buf);
            return;
        }
        term_write_stdin(buf, len);
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    case IDX_TERM_CTRL:
        if (!session_is_authenticated(&app->session)) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "not authenticated");
            g_free(buf);
            return;
        }
        session_touch(&app->session);
        /* For a keepalive ping that arrives when no terminal is open, spin
         * one up so the response has somewhere to come from. */
        if (!term_is_running() && !term_start()) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.Failed", "terminal unavailable");
            g_free(buf);
            return;
        }
        term_handle_ctrl(buf, len);
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    case IDX_HOTSPOT_SSID:
    case IDX_HOTSPOT_PSK:
        if (!session_is_authenticated(&app->session)) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "not authenticated");
            g_free(buf);
            return;
        }
        session_touch(&app->session);
        /* Validate length: SSID 1-32 (but allow empty to clear), PSK 0 or 8-63 */
        if (idx == IDX_HOTSPOT_SSID) {
            if (len > 32) {
                g_dbus_method_invocation_return_dbus_error(inv,
                    "org.bluez.Error.InvalidValue", "ssid too long");
                g_free(buf);
                return;
            }
            wifi_set_hotspot_ssid((const gchar *)buf);
        } else {
            if (len != 0 && (len < 8 || len > 63)) {
                g_dbus_method_invocation_return_dbus_error(inv,
                    "org.bluez.Error.InvalidValue", "psk must be 8-63 or empty");
                g_free(buf);
                return;
            }
            wifi_set_hotspot_psk((const gchar *)buf);
        }
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    case IDX_HOTSPOT_ENABLE:
        if (!session_is_authenticated(&app->session)) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "not authenticated");
            g_free(buf);
            return;
        }
        session_touch(&app->session);
        gatt_objects_emit_status(app, STATUS_APPLYING, "starting hotspot");
        wifi_hotspot_apply_async(gatt_objects_emit_status_cb, app);
        /* refresh wifi-status after a moment so the mode byte flips to AP */
        wifi_status_poll_async(gatt_objects_emit_wifi_status_cb, app);
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    case IDX_HOTSPOT_AUTOSTART:
        if (!session_is_authenticated(&app->session)) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "not authenticated");
            g_free(buf);
            return;
        }
        session_touch(&app->session);
        /* any non-zero byte = enable, zero = disable */
        wifi_hotspot_autostart_set(len > 0 && buf[0] != 0);
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    case IDX_WIFI_DISCONNECT:
        if (!session_is_authenticated(&app->session)) {
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.NotPermitted", "not authenticated");
            g_free(buf);
            return;
        }
        session_touch(&app->session);
        gatt_objects_emit_status(app, STATUS_APPLYING, "disconnecting");
        wifi_disconnect_async(gatt_objects_emit_status_cb, app);
        wifi_status_poll_async(gatt_objects_emit_wifi_status_cb, app);
        g_dbus_method_invocation_return_value(inv, NULL);
        break;
    default:
        g_dbus_method_invocation_return_dbus_error(inv,
            "org.bluez.Error.NotSupported", "read-only");
        break;
    }
    g_free(buf);
}

/* ---- characteristic vtable callbacks ------------------------------- */
static void chrc_method_call(GDBusConnection *conn, const gchar *sender,
    const gchar *object_path, const gchar *iface_name,
    const gchar *method_name, GVariant *parameters,
    GDBusMethodInvocation *inv, gpointer user_data)
{
    /* user_data carries the characteristic index as GINT_TO_POINTER */
    int idx = GPOINTER_TO_INT(user_data);
    ProvdApp *app = g_app;

    if (g_strcmp0(method_name, "ReadValue") == 0) {
        handle_read_value(app, idx, inv);
    } else if (g_strcmp0(method_name, "WriteValue") == 0) {
        GVariant *value = g_variant_get_child_value(parameters, 0);
        handle_write_value(app, idx, value, inv);
        g_variant_unref(value);
    } else if (g_strcmp0(method_name, "StartNotify") == 0) {
        if (idx == IDX_STATUS) {
            app->status_notifying = TRUE;
            gatt_objects_emit_status(app, app->last_status, app->last_message);
        } else if (idx == IDX_SCAN_RESULTS) {
            app->scan_results_notifying = TRUE;
        } else if (idx == IDX_WIFI_STATUS) {
            app->wifi_status_notifying = TRUE;
            /* push cached status immediately, then queue a fresh poll */
            gatt_objects_emit_wifi_status(app, app->last_wifi_connected,
                                          app->last_wifi_ssid, app->last_wifi_ip,
                                          app->last_wifi_is_hotspot);
            wifi_status_poll_async(gatt_objects_emit_wifi_status_cb, app);
        } else if (idx == IDX_KNOWN_NETS) {
            app->known_nets_notifying = TRUE;
            /* stream the saved list now */
            wifi_known_list_push(gatt_objects_emit_known_network,
                                 gatt_objects_emit_known_end, app);
        } else if (idx == IDX_TERM_STDOUT) {
            app->term_stdout_notifying = TRUE;
            /* Lazy-start the PTY on first subscribe, so we never carry a
             * bash process when nobody is using the terminal. */
            if (!term_is_running())
                term_start();
        }
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (g_strcmp0(method_name, "StopNotify") == 0) {
        if (idx == IDX_STATUS)
            app->status_notifying = FALSE;
        else if (idx == IDX_SCAN_RESULTS)
            app->scan_results_notifying = FALSE;
        else if (idx == IDX_WIFI_STATUS)
            app->wifi_status_notifying = FALSE;
        else if (idx == IDX_KNOWN_NETS)
            app->known_nets_notifying = FALSE;
        else if (idx == IDX_TERM_STDOUT)
            app->term_stdout_notifying = FALSE;
        g_dbus_method_invocation_return_value(inv, NULL);
    } else {
        g_dbus_method_invocation_return_dbus_error(inv,
            "org.freedesktop.DBus.Error.UnknownMethod", method_name);
    }
}

static GVariant *chrc_get_property(GDBusConnection *conn,
    const gchar *sender, const gchar *object_path, const gchar *iface_name,
    const gchar *property_name, GError **error, gpointer user_data)
{
    int idx = GPOINTER_TO_INT(user_data);
    ProvdApp *app = g_app;

    if (g_strcmp0(property_name, "UUID") == 0)
        return g_variant_new_string(g_chars[idx].uuid);
    if (g_strcmp0(property_name, "Service") == 0)
        return g_variant_new_object_path(BT_PROV_SERVICE_PATH);
    if (g_strcmp0(property_name, "Flags") == 0)
        return strv_variant(g_chars[idx].flags);
    if (g_strcmp0(property_name, "Notifying") == 0) {
        if (idx == IDX_STATUS)
            return g_variant_new_boolean(app->status_notifying);
        if (idx == IDX_SCAN_RESULTS)
            return g_variant_new_boolean(app->scan_results_notifying);
        if (idx == IDX_WIFI_STATUS)
            return g_variant_new_boolean(app->wifi_status_notifying);
        if (idx == IDX_KNOWN_NETS)
            return g_variant_new_boolean(app->known_nets_notifying);
        if (idx == IDX_TERM_STDOUT)
            return g_variant_new_boolean(app->term_stdout_notifying);
        return g_variant_new_boolean(FALSE);
    }
    if (g_strcmp0(property_name, "Descriptors") == 0)
        return g_variant_new_objv(NULL, 0);
    return NULL;
}

static const GDBusInterfaceVTable g_chrc_vtable = {
    .method_call = chrc_method_call,
    .get_property = chrc_get_property,
    .set_property = NULL
};

/* ---- service vtable ------------------------------------------------ */
static GVariant *service_get_property(GDBusConnection *conn,
    const gchar *sender, const gchar *object_path, const gchar *iface_name,
    const gchar *property_name, GError **error, gpointer user_data)
{
    if (g_strcmp0(property_name, "UUID") == 0)
        return g_variant_new_string(BT_PROV_SERVICE_UUID);
    if (g_strcmp0(property_name, "Primary") == 0)
        return g_variant_new_boolean(TRUE);
    if (g_strcmp0(property_name, "Device") == 0)
        return g_variant_new_object_path("/");
    if (g_strcmp0(property_name, "Includes") == 0)
        return g_variant_new_strv(NULL, 0);
    return NULL;
}

static const GDBusInterfaceVTable g_service_vtable = {
    .method_call = NULL,
    .get_property = service_get_property,
    .set_property = NULL
};

/* ---- advertisement vtable ------------------------------------------ */
static void advert_method_call(GDBusConnection *conn, const gchar *sender,
    const gchar *object_path, const gchar *iface_name,
    const gchar *method_name, GVariant *parameters,
    GDBusMethodInvocation *inv, gpointer user_data)
{
    if (g_strcmp0(method_name, "Release") == 0)
        g_dbus_method_invocation_return_value(inv, NULL);
    else
        g_dbus_method_invocation_return_dbus_error(inv,
            "org.freedesktop.DBus.Error.UnknownMethod", method_name);
}

static GVariant *advert_get_property(GDBusConnection *conn,
    const gchar *sender, const gchar *object_path, const gchar *iface_name,
    const gchar *property_name, GError **error, gpointer user_data)
{
    if (g_strcmp0(property_name, "Type") == 0)
        return g_variant_new_string("peripheral");
    if (g_strcmp0(property_name, "ServiceUUIDs") == 0) {
        const gchar *uuids[] = { BT_PROV_SERVICE_UUID, NULL };
        return g_variant_new_strv(uuids, -1);
    }
    if (g_strcmp0(property_name, "LocalName") == 0)
        return g_variant_new_string(bt_prov_get_local_name());
    if (g_strcmp0(property_name, "Discoverable") == 0)
        return g_variant_new_boolean(TRUE);
    if (g_strcmp0(property_name, "Includes") == 0) {
        const gchar *incl[] = { "tx-power", NULL };
        return g_variant_new_strv(incl, -1);
    }
    return NULL;
}

static const GDBusInterfaceVTable g_advert_vtable = {
    .method_call = advert_method_call,
    .get_property = advert_get_property,
    .set_property = NULL
};

/* ---- ObjectManager ------------------------------------------------- */
/* GetManagedObjects: a{oa{sa{sv}}} for our whole hierarchy. */
static void om_method_call(GDBusConnection *conn, const gchar *sender,
    const gchar *object_path, const gchar *iface_name,
    const gchar *method_name, GVariant *parameters,
    GDBusMethodInvocation *inv, gpointer user_data)
{
    ProvdApp *app = user_data;

    if (g_strcmp0(method_name, "GetManagedObjects") != 0) {
        g_dbus_method_invocation_return_dbus_error(inv,
            "org.freedesktop.DBus.Error.UnknownMethod", method_name);
        return;
    }

    GVariantBuilder top;
    g_variant_builder_init(&top, G_VARIANT_TYPE("a{oa{sa{sv}}}"));

    g_message("GetManagedObjects called");

    /* service0 — one object entry: o -> { "org.bluez.GattService1": { ... } } */
    {
        GVariantBuilder obj;   /* a{sa{sv}} */
        g_variant_builder_init(&obj, G_VARIANT_TYPE("a{sa{sv}}"));

        GVariantBuilder svc;   /* a{sv} */
        g_variant_builder_init(&svc, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&svc, "{sv}", "UUID",
            g_variant_new_string(BT_PROV_SERVICE_UUID));
        g_variant_builder_add(&svc, "{sv}", "Primary",
            g_variant_new_boolean(TRUE));

        GVariant *svc_variant = g_variant_builder_end(&svc);
        g_variant_builder_add(&obj, "{s@a{sv}}", "org.bluez.GattService1", svc_variant);

        GVariant *obj_variant = g_variant_builder_end(&obj);
        g_variant_builder_add(&top, "{o@a{sa{sv}}}", BT_PROV_SERVICE_PATH, obj_variant);
    }

    /* characteristics */
    for (int i = 0; i < NUM_CHARS; i++) {
        GVariantBuilder obj;
        g_variant_builder_init(&obj, G_VARIANT_TYPE("a{sa{sv}}"));

        GVariantBuilder chrc;
        g_variant_builder_init(&chrc, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&chrc, "{sv}", "UUID",
            g_variant_new_string(g_chars[i].uuid));
        g_variant_builder_add(&chrc, "{sv}", "Service",
            g_variant_new_object_path(BT_PROV_SERVICE_PATH));
        g_variant_builder_add(&chrc, "{sv}", "Flags",
            strv_variant(g_chars[i].flags));
        if (i == IDX_STATUS)
            g_variant_builder_add(&chrc, "{sv}", "Notifying",
                g_variant_new_boolean(app->status_notifying));
        if (i == IDX_SCAN_RESULTS)
            g_variant_builder_add(&chrc, "{sv}", "Notifying",
                g_variant_new_boolean(app->scan_results_notifying));
        if (i == IDX_WIFI_STATUS)
            g_variant_builder_add(&chrc, "{sv}", "Notifying",
                g_variant_new_boolean(app->wifi_status_notifying));
        if (i == IDX_KNOWN_NETS)
            g_variant_builder_add(&chrc, "{sv}", "Notifying",
                g_variant_new_boolean(app->known_nets_notifying));
        if (i == IDX_TERM_STDOUT)
            g_variant_builder_add(&chrc, "{sv}", "Notifying",
                g_variant_new_boolean(app->term_stdout_notifying));
        g_variant_builder_add(&chrc, "{sv}", "Descriptors",
            g_variant_new_objv(NULL, 0));

        GVariant *chrc_v = g_variant_builder_end(&chrc);
        g_variant_builder_add(&obj, "{s@a{sv}}", "org.bluez.GattCharacteristic1", chrc_v);

        GVariant *obj_v = g_variant_builder_end(&obj);
        g_variant_builder_add(&top, "{o@a{sa{sv}}}", app->char_paths[i], obj_v);
    }

    /* advertisement */
    {
        GVariantBuilder obj;
        g_variant_builder_init(&obj, G_VARIANT_TYPE("a{sa{sv}}"));

        GVariantBuilder ad;
        g_variant_builder_init(&ad, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&ad, "{sv}", "Type",
            g_variant_new_string("peripheral"));
        const gchar *uuids[] = { BT_PROV_SERVICE_UUID, NULL };
        g_variant_builder_add(&ad, "{sv}", "ServiceUUIDs",
            g_variant_new_strv(uuids, -1));
        g_variant_builder_add(&ad, "{sv}", "LocalName",
            g_variant_new_string(bt_prov_get_local_name()));
        g_variant_builder_add(&ad, "{sv}", "Discoverable",
            g_variant_new_boolean(TRUE));
        const gchar *incl[] = { "tx-power", NULL };
        g_variant_builder_add(&ad, "{sv}", "Includes",
            g_variant_new_strv(incl, -1));

        GVariant *ad_v = g_variant_builder_end(&ad);
        g_variant_builder_add(&obj, "{s@a{sv}}", "org.bluez.LEAdvertisement1", ad_v);

        GVariant *obj_v = g_variant_builder_end(&obj);
        g_variant_builder_add(&top, "{o@a{sa{sv}}}", BT_PROV_ADVERT_PATH, obj_v);
    }

    GVariant *ret = g_variant_builder_end(&top);   /* a{oa{sa{sv}}} */
    GVariant *wrapped = g_variant_new_tuple(&ret, 1);
    g_dbus_method_invocation_return_value(inv, wrapped);
    (void)app;
}

static const GDBusInterfaceVTable g_om_vtable = {
    .method_call = om_method_call,
    .get_property = NULL,
    .set_property = NULL
};

/* ---- introspection XML for each interface we implement --------------
 * (g_app referenced by vtables below is declared at top after the struct.) */

/* WifiResultCb entry that bridges wifi.c → status notify on main loop. */
void gatt_objects_emit_status_cb(guint8 status, const gchar *message, gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    gatt_objects_emit_status(app, status, message);
}

/* ---- registration --------------------------------------------------- */
bool gatt_objects_register(ProvdApp *app, GDBusConnection *conn,
    const gchar *adapter_path, GError **error)
{
    app->conn = conn;
    app->adapter_path = g_strdup(adapter_path);
    g_app = app;
    session_init(&app->session);
    app->last_status = STATUS_IDLE;

    GDBusNodeInfo *svc_info = g_dbus_node_info_new_for_xml(SERVICE_INTROSPECTION_XML, error);
    GDBusNodeInfo *chrc_info = g_dbus_node_info_new_for_xml(CHRC_INTROSPECTION_XML, error);
    GDBusNodeInfo *ad_info = g_dbus_node_info_new_for_xml(ADVERT_INTROSPECTION_XML, error);
    GDBusNodeInfo *om_info = g_dbus_node_info_new_for_xml(OM_INTROSPECTION_XML, error);
    if (!svc_info || !chrc_info || !ad_info || !om_info)
        return false;

    app->root_id = g_dbus_connection_register_object(conn, BT_PROV_APP_PATH,
        om_info->interfaces[0], &g_om_vtable, app, NULL, error);
    if (!app->root_id) return false;

    app->service_id = g_dbus_connection_register_object(conn, BT_PROV_SERVICE_PATH,
        svc_info->interfaces[0], &g_service_vtable, app, NULL, error);
    if (!app->service_id) return false;

    for (int i = 0; i < NUM_CHARS; i++) {
        gchar *path = g_strdup_printf("%s%s", BT_PROV_SERVICE_PATH, g_chars[i].path_suffix);
        app->char_paths[i] = path;
        app->char_ids[i] = g_dbus_connection_register_object(conn, path,
            chrc_info->interfaces[0], &g_chrc_vtable, GINT_TO_POINTER(i), NULL, error);
        if (!app->char_ids[i]) return false;
    }

    app->advert_id = g_dbus_connection_register_object(conn, BT_PROV_ADVERT_PATH,
        ad_info->interfaces[0], &g_advert_vtable, app, NULL, error);
    if (!app->advert_id) return false;

    g_dbus_node_info_unref(svc_info);
    g_dbus_node_info_unref(chrc_info);
    g_dbus_node_info_unref(ad_info);
    g_dbus_node_info_unref(om_info);

    /*
     * RegisterApplication and RegisterAdvertisement MUST be asynchronous.
     * BlueZ replies to RegisterApplication only AFTER it has queried our
     * ObjectManager.GetManagedObjects — and that query arrives as an
     * incoming D-Bus method call that the GDBus worker must dispatch while
     * we wait. A synchronous call_sync blocks the worker, deadlocking the
     * GetManagedObjects request → "No object received" + timeout.
     */
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    GVariant *reg_args = g_variant_new("(o@a{sv})", BT_PROV_APP_PATH,
        g_variant_builder_end(&opts));
    GError *reg_err = NULL;
    g_dbus_connection_call(conn, "org.bluez", adapter_path,
        "org.bluez.GattManager1", "RegisterApplication", reg_args, NULL,
        G_DBUS_CALL_FLAGS_NONE, -1, NULL,
        (GAsyncReadyCallback)register_app_cb, app);
    if (reg_err) { g_propagate_error(error, reg_err); return false; }

    return true;
}

/* Async callbacks — log outcome; registration is complete once both succeed. */
static void register_app_cb(GObject *source, GAsyncResult *res, gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish((GDBusConnection *)source, res, &err);
    if (!r) {
        g_warning("RegisterApplication failed: %s",
                  err ? err->message : "(unknown)");
        if (err) g_error_free(err);
        return;
    }
    g_variant_unref(r);
    g_message("RegisterApplication OK");

    /* Now register the advertisement. */
    GVariantBuilder adv_opts;
    g_variant_builder_init(&adv_opts, G_VARIANT_TYPE("a{sv}"));
    GVariant *adv_args = g_variant_new("(o@a{sv})", BT_PROV_ADVERT_PATH,
        g_variant_builder_end(&adv_opts));
    g_dbus_connection_call(app->conn, "org.bluez", app->adapter_path,
        "org.bluez.LEAdvertisingManager1", "RegisterAdvertisement", adv_args, NULL,
        G_DBUS_CALL_FLAGS_NONE, -1, NULL,
        (GAsyncReadyCallback)register_advert_cb, app);
}

static void register_advert_cb(GObject *source, GAsyncResult *res, gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish((GDBusConnection *)source, res, &err);
    if (!r) {
        g_warning("RegisterAdvertisement failed: %s",
                  err ? err->message : "(unknown)");
        if (err) g_error_free(err);
        return;
    }
    g_variant_unref(r);
    g_message("RegisterAdvertisement OK");
}

/* Callback for the periodic GATT re-registration probe. Unlike the initial
 * register_app_cb (which chains into the advertisement register on success),
 * this one is tolerant of the application still being registered: BlueZ returns
 * org.bluez.Error.AlreadyExists in that case, which is the happy path here — it
 * means nothing to recover. Anything else is logged.
 *
 * Why this exists: GattManager1 exposes no ActiveInstances-style property to
 * poll (unlike LEAdvertisingManager1 above), and BlueZ silently drops external
 * GATT application registrations when bluetoothd reloads its plugin/profile
 * set (observed: AVRCP/SAP probe storms coincide with the service disappearing
 * from the central's GATT discovery → "No Services matching UUID found").
 * A periodic re-register with AlreadyExists-tolerance is the only portable
 * way to bring the service back without restarting the daemon. */
static void reregister_app_cb(GObject *source, GAsyncResult *res, gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish((GDBusConnection *)source, res, &err);
    if (!r) {
        /* AlreadyExists = the application is still registered; expected.
         * BlueZ surfaces the D-Bus remote error name, which g_dbus surfaces
         * via g_dbus_error_get_remote_error() as "org.bluez.Error.AlreadyExists". */
        if (err) {
            gchar *remote = g_dbus_error_get_remote_error(err);
            if (remote && g_str_has_suffix(remote, "AlreadyExists")) {
                g_free(remote);
                g_error_free(err);
                return;
            }
            g_free(remote);
        }
        g_warning("GATT re-register probe failed: %s",
                  err ? err->message : "(unknown)");
        if (err) g_error_free(err);
        return;
    }
    g_variant_unref(r);
    g_message("GATT application re-registered after loss");
    /* Re-register the advertisement too — if the GATT app was dropped, the
     * advert recovery tick will catch it within 5s, but doing it here is a
     * no-op fast path. */
    GVariantBuilder adv_opts;
    g_variant_builder_init(&adv_opts, G_VARIANT_TYPE("a{sv}"));
    GVariant *adv_args = g_variant_new("(o@a{sv})", BT_PROV_ADVERT_PATH,
        g_variant_builder_end(&adv_opts));
    g_dbus_connection_call(app->conn, "org.bluez", app->adapter_path,
        "org.bluez.LEAdvertisingManager1", "RegisterAdvertisement", adv_args, NULL,
        G_DBUS_CALL_FLAGS_NONE, -1, NULL,
        (GAsyncReadyCallback)register_advert_cb, app);
}

/* Probe the GATT application registration. Calls RegisterApplication; the
 * callback tolerates AlreadyExists (still registered) and only acts on real
 * re-registration. Safe to call periodically. */
void gatt_objects_check_gatt(ProvdApp *app)
{
    if (!app || !app->conn || !app->adapter_path)
        return;
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    GVariant *reg_args = g_variant_new("(o@a{sv})", BT_PROV_APP_PATH,
        g_variant_builder_end(&opts));
    g_dbus_connection_call(app->conn, "org.bluez", app->adapter_path,
        "org.bluez.GattManager1", "RegisterApplication", reg_args, NULL,
        G_DBUS_CALL_FLAGS_NONE, -1, NULL,
        (GAsyncReadyCallback)reregister_app_cb, app);
}

/* Register the LE advertisement (idempotent — BlueZ returns AlreadyExists if
 * already registered, register_advert_cb tolerates it). Used at startup and
 * by the recovery tick + hostname-change re-registration. */
static void register_advert(ProvdApp *app)
{
    GVariantBuilder adv_opts;
    g_variant_builder_init(&adv_opts, G_VARIANT_TYPE("a{sv}"));
    GVariant *adv_args = g_variant_new("(o@a{sv})", BT_PROV_ADVERT_PATH,
        g_variant_builder_end(&adv_opts));
    g_dbus_connection_call(app->conn, "org.bluez", app->adapter_path,
        "org.bluez.LEAdvertisingManager1", "RegisterAdvertisement", adv_args, NULL,
        G_DBUS_CALL_FLAGS_NONE, -1, NULL,
        (GAsyncReadyCallback)register_advert_cb, app);
}

/* Auto-recovery: if the advertisement instance was lost (BlueZ unloads it on
 * connect / on multi-connection conflicts; the controller may also drop it),
 * re-register so the device stays discoverable. Also detects hostname changes
 * (e.g. `hostnamectl set-hostname newname`) and re-registers the advert so
 * the new name propagates to scanners — BlueZ caches the LocalName at
 * register time, so a runtime rename needs Unregister+Register to take
 * effect without a service restart. */
static gchar *g_last_advert_name = NULL;   /* the LocalName at last register */

static void unregister_advert_cb(GObject *source, GAsyncResult *res, gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish((GDBusConnection *)source, res, &err);
    if (r) g_variant_unref(r);
    if (err) { g_error_free(err); }
    /* Whether unregister succeeded or not, (re)register so the (possibly
     * new) LocalName from bt_prov_get_local_name() is in effect. BlueZ will
     * re-query our advertisement object's LocalName property. */
    register_advert(app);
}

static void on_active_instances(GObject *source, GAsyncResult *res, gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish((GDBusConnection *)source, res, &err);
    if (!r) {
        if (err) g_error_free(err);
        return;
    }
    /* Properties.Get returns (v); the variant holds a byte (y). */
    GVariant *v = g_variant_get_child_value(r, 0);
    guint8 instances = g_variant_get_byte(g_variant_get_variant(v));
    g_variant_unref(v);
    g_variant_unref(r);

    if (instances > 0) {
        /* Advertisement is up. Check if the hostname drifted since last
         * register — if so, Unregister then re-Register to refresh the
         * LocalName BlueZ advertises. Cheap: a strcmp + (only on change) a
         * pair of D-Bus calls. */
        const gchar *now_name = bt_prov_get_local_name();
        if (g_last_advert_name == NULL || g_strcmp0(now_name, g_last_advert_name) != 0) {
            g_message("hostname changed ('%s' → '%s'), re-registering advertisement",
                      g_last_advert_name ? g_last_advert_name : "(none)", now_name);
            g_free(g_last_advert_name);
            g_last_advert_name = g_strdup(now_name);
            /* UnregisterAdvertisement(o path) */
            g_dbus_connection_call(app->conn, "org.bluez", app->adapter_path,
                "org.bluez.LEAdvertisingManager1", "UnregisterAdvertisement",
                g_variant_new("(o)", BT_PROV_ADVERT_PATH), NULL,
                G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                (GAsyncReadyCallback)unregister_advert_cb, app);
        }
        return;   /* advertisement still registered, nothing else to do */
    }

    g_message("advertisement lost (ActiveInstances=0), re-registering");
    /* Refresh the cached name so the hostname-change detector above doesn't
     * false-trigger right after a recovery re-register. */
    const gchar *now_name = bt_prov_get_local_name();
    g_free(g_last_advert_name);
    g_last_advert_name = g_strdup(now_name);
    register_advert(app);
}

void gatt_objects_check_advert(ProvdApp *app)
{
    if (!app || !app->conn || !app->adapter_path)
        return;
    g_dbus_connection_call(app->conn, "org.bluez", app->adapter_path,
        "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.bluez.LEAdvertisingManager1", "ActiveInstances"),
        (const GVariantType *)"(v)", G_DBUS_CALL_FLAGS_NONE, -1, NULL,
        (GAsyncReadyCallback)on_active_instances, app);
}

ProvdApp *gatt_objects_new(void)
{
    ProvdApp *app = g_new0(ProvdApp, 1);
    return app;
}

void gatt_objects_free(ProvdApp *app)
{
    if (!app) return;
    if (app->conn) {
        if (app->root_id)   g_dbus_connection_unregister_object(app->conn, app->root_id);
        if (app->service_id)g_dbus_connection_unregister_object(app->conn, app->service_id);
        for (int i = 0; i < NUM_CHARS; i++) {
            if (app->char_ids[i])
                g_dbus_connection_unregister_object(app->conn, app->char_ids[i]);
            g_free((gpointer)app->char_paths[i]);
        }
        if (app->advert_id) g_dbus_connection_unregister_object(app->conn, app->advert_id);
    }
    g_free(app->adapter_path);
    if (g_app == app) g_app = NULL;
    g_free(app);
}
