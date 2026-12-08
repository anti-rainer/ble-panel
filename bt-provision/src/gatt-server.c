/*
 * gatt-server.c — main entry point for the BLE WiFi provisioning GATT server.
 *
 * Connects to the system D-Bus, finds the BlueZ adapter exposing
 * GattManager1, registers our GATT service + advertisement, powers the
 * adapter and sets it discoverable, then runs the GMainLoop.
 */
#include "gatt-objects.h"
#include "agent.h"
#include "wifi.h"
#include "term.h"
#include "constants.h"

#include <gio/gio.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>

#define BLUEZ_NAME "org.bluez"

/* Periodic timer: poll wlan0 status and let the callback emit a notify if a
 * client is subscribed. Always reschedules. */
static gboolean status_poll_tick(gpointer user_data)
{
    ProvdApp *app = (ProvdApp *)user_data;
    wifi_status_poll_async(gatt_objects_emit_wifi_status_cb, app);
    return G_SOURCE_CONTINUE;
}

/* Periodic timer: ensure the LE advertisement is still registered; BlueZ
 * drops it on connect and on multi-connection conflicts, leaving the device
 * undiscoverable. Re-register if missing. */
static gboolean advert_watch_tick(gpointer user_data)
{
    gatt_objects_check_advert((ProvdApp *)user_data);
    return G_SOURCE_CONTINUE;
}

/* Periodic timer: probe the GATT application registration. bluetoothd drops
 * external GATT apps when it reloads its plugin/profile set (rollback e.g.
 * AVRCP/SAP probes), and the symptom on the central is that the device still
 * advertises but GATT service discovery returns no services. RegisterApplication
 * is idempotent (AlreadyExists tolerated), so we can probe safely every 15s. */
static gboolean gatt_health_tick(gpointer user_data)
{
    gatt_objects_check_gatt((ProvdApp *)user_data);
    return G_SOURCE_CONTINUE;
}

/* Locate the adapter object path that exposes GattManager1 by walking the
 * BlueZ ObjectManager at /. Returns a newly-allocated string or NULL. */
static gchar *find_adapter_path(GDBusConnection *conn, GError **error)
{
    GVariant *ret = g_dbus_connection_call_sync(conn, BLUEZ_NAME, "/",
        "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL,
        G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE,
        -1, NULL, error);
    if (!ret)
        return NULL;

    /* Reply is a tuple wrapping the objects dict; unwrap it. */
    GVariant *objects = g_variant_get_child_value(ret, 0);

    gchar *found = NULL;
    GVariantIter top_iter;
    g_variant_iter_init(&top_iter, objects);

    gchar *path = NULL;
    GVariant *ifaces = NULL;  /* a{sa{sv}} */
    while (!found &&
           g_variant_iter_next(&top_iter, "{o@a{sa{sv}}}", &path, &ifaces)) {
        /* Look up the GattManager1 interface dict in this object. */
        GVariant *mgr = g_variant_lookup_value(ifaces,
            "org.bluez.GattManager1", NULL);
        if (mgr) {
            found = g_strdup(path);
            g_variant_unref(mgr);
        }
        g_variant_unref(ifaces);
        g_free(path);
    }
    g_variant_unref(objects);
    g_variant_unref(ret);
    return found;
}

/* Power the adapter on and set Discoverable + Pairable. */
static gboolean configure_adapter(GDBusConnection *conn, const gchar *path)
{
    GVariant *r;
    GError *err = NULL;

    r = g_dbus_connection_call_sync(conn, BLUEZ_NAME, path,
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", "Powered",
                      g_variant_new_boolean(TRUE)),
        NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (!r) {
        g_warning("set Powered failed: %s", err->message);
        g_error_free(err);
        err = NULL;
    } else g_variant_unref(r);

    /* Disable the discoverable timeout (BlueZ defaults to 180s) so the device
     * stays discoverable for as long as the provisioning service runs. */
    r = g_dbus_connection_call_sync(conn, BLUEZ_NAME, path,
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", "DiscoverableTimeout",
                      g_variant_new_uint32(0)),
        NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (!r) { g_warning("set DiscoverableTimeout: %s", err->message); g_error_free(err); err = NULL; }
    else g_variant_unref(r);

    r = g_dbus_connection_call_sync(conn, BLUEZ_NAME, path,
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", "Discoverable",
                      g_variant_new_boolean(TRUE)),
        NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (!r) { g_warning("set Discoverable: %s", err->message); g_error_free(err); err = NULL; }
    else g_variant_unref(r);

    r = g_dbus_connection_call_sync(conn, BLUEZ_NAME, path,
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", "Pairable",
                      g_variant_new_boolean(TRUE)),
        NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (!r) { g_warning("set Pairable: %s", err->message); g_error_free(err); }
    else g_variant_unref(r);
    return TRUE;
}

int main(int argc, char **argv)
{
    g_set_application_name("bt-provision");
    GError *error = NULL;

    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (!conn) {
        g_printerr("Failed to connect to system bus: %s\n", error->message);
        g_error_free(error);
        return 1;
    }

    gchar *adapter_path = find_adapter_path(conn, &error);
    if (!adapter_path) {
        g_printerr("No BlueZ adapter with GattManager1 found: %s\n",
                   error ? error->message : "is bluetoothd running with --experimental?");
        g_clear_error(&error);
        return 1;
    }
    g_message("found adapter: %s", adapter_path);

    configure_adapter(conn, adapter_path);

    ProvdApp *app = gatt_objects_new();
    if (!gatt_objects_register(app, conn, adapter_path, &error)) {
        g_printerr("Failed to register GATT objects: %s\n",
                   error ? error->message : "(unknown)");
        g_clear_error(&error);
        return 1;
    }
    g_message("registered: service=%s", BT_PROV_SERVICE_UUID);

    /* Register a pairing agent that auto-accepts any pairing/authorization
     * request. Characteristics are open (no pairing required for normal
     * operation), but the agent handles any incidental OS-initiated pairing
     * so the flow never waits on the headless device. Failure is non-fatal. */
    GError *agent_err = NULL;
    if (!agent_register(conn, app, &agent_err)) {
        g_warning("Failed to register pairing agent: %s",
                  agent_err ? agent_err->message : "(unknown)");
        g_clear_error(&agent_err);
    }

    /* Poll wlan0 status every 10s; the callback only pushes a notify when a
     * client is subscribed (wifi_status_notifying). Cheap, idempotent. */
    g_timeout_add_seconds(10, status_poll_tick, app);

    /* Watch the LE advertisement every 5s; BlueZ drops it on connect and on
     * multi-connection conflicts, leaving the device undiscoverable. Re-register
     * when missing so the next client can find us. */
    g_timeout_add_seconds(5, advert_watch_tick, app);

    /* Probe the GATT application registration every 15s. bluetoothd reclaims
     * external GATT apps on its internal plugin reloads, which otherwise leaves
     * the device advertising but with no discoverable service. Idempotent. */
    g_timeout_add_seconds(15, gatt_health_tick, app);

    /* Wire the interactive terminal: PTY output is forwarded through this
     * callback into the term-stdout notify. The PTY itself is started lazily
     * on the first StartNotify of term-stdout (see gatt-objects.c). */
    term_set_output_cb(gatt_objects_emit_term_stdout, app);

    /* Boot autostart: if hotspot.env has autostart=1 + a stored SSID, open
     * that hotspot now (fire-and-forget; result shows via wifi-status poll).
     * Otherwise a no-op — NetworkManager's own autoconnect handles STA from
     * whichever WiFi profile was previously configured. */
    wifi_hotspot_autostart_on_boot();

    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);

    /* Not normally reached (systemd stops the process). */
    gatt_objects_free(app);
    g_free(adapter_path);
    g_object_unref(conn);
    g_main_loop_unref(loop);
    return 0;
}
