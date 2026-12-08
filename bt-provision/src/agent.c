/*
 * agent.c — BlueZ Agent1 (DisplayYesNo, auto-confirm).
 *
 * bt-provision's GATT characteristics are open (no encrypt-* flag) so no
 * pairing is required for normal configuration flow. This agent handles
 * any incidental OS-initiated pairing / service-authorization by
 * auto-accepting, so the flow never deadlocks waiting on the headless device.
 * The application-layer passphrase on the GATT auth characteristic is the
 * real gate; this agent only smooths OS-level pairing if a central insists.
 */
#include "agent.h"
#include "gatt-objects.h"

#include <glib.h>

#define AGENT_PATH "/org/btprov/agent"

static const gchar AGENT_INTROSPECTION_XML[] =
    "<node>"
    "  <interface name='org.bluez.Agent1'>"
    "    <method name='Release'/>"
    "    <method name='RequestPinCode'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='s' name='pincode' direction='out'/>"
    "    </method>"
    "    <method name='DisplayPinCode'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='s' name='pincode' direction='in'/>"
    "    </method>"
    "    <method name='RequestPasskey'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='u' name='passkey' direction='out'/>"
    "    </method>"
    "    <method name='DisplayPasskey'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='u' name='passkey' direction='in'/>"
    "      <arg type='q' name='entered' direction='in'/>"
    "    </method>"
    "    <method name='RequestConfirmation'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='u' name='passkey' direction='in'/>"
    "    </method>"
    "    <method name='RequestAuthorization'>"
    "      <arg type='o' name='device' direction='in'/>"
    "    </method>"
    "    <method name='AuthorizeService'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='s' name='uuid' direction='in'/>"
    "    </method>"
    "    <method name='Cancel'/>"
    "  </interface>"
    "</node>";

static void agent_method_call(GDBusConnection *conn, const gchar *sender,
    const gchar *object_path, const gchar *iface_name,
    const gchar *method_name, GVariant *parameters,
    GDBusMethodInvocation *inv, gpointer user_data)
{
    (void)conn; (void)sender; (void)object_path; (void)iface_name;
    ProvdApp *app = (ProvdApp *)user_data;

    if (g_strcmp0(method_name, "Release") == 0 ||
        g_strcmp0(method_name, "Cancel") == 0) {
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }

    if (g_strcmp0(method_name, "RequestAuthorization") == 0 ||
        g_strcmp0(method_name, "AuthorizeService") == 0 ||
        g_strcmp0(method_name, "RequestConfirmation") == 0) {
        /* Auto-accept: just-works authorization, inbound pairing, service
         * authorization, and the SC numeric-comparison confirmation. The
         * headless device cannot display/confirm a code, so always accept. */
        (void)app; (void)parameters;
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }

    /* RequestPinCode / RequestPasskey / Display* indicate a Passkey-Entry
     * pairing model, which a headless device cannot satisfy — reject so the
     * peer re-negotiates a model we can handle. */
    g_dbus_method_invocation_return_dbus_error(inv,
        "org.bluez.Error.Rejected", "no display/input for passkey entry");
}

static const GDBusInterfaceVTable g_agent_vtable = {
    .method_call = agent_method_call,
    .get_property = NULL,
    .set_property = NULL
};

/* ---- async registration chain (avoids call_sync blocking the worker) ---- */
static void request_default_cb(GObject *source, GAsyncResult *res, gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish((GDBusConnection *)source, res, &err);
    if (!r) {
        g_warning("RequestDefaultAgent failed: %s", err ? err->message : "(unknown)");
        if (err) g_error_free(err);
        return;
    }
    g_variant_unref(r);
    g_message("Agent registered as default (DisplayYesNo, auto-confirm)");
}

static void register_agent_cb(GObject *source, GAsyncResult *res, gpointer user_data)
{
    GDBusConnection *conn = (GDBusConnection *)source;
    (void)user_data;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish(conn, res, &err);
    if (!r) {
        g_warning("RegisterAgent failed: %s", err ? err->message : "(unknown)");
        if (err) g_error_free(err);
        return;
    }
    g_variant_unref(r);

    /* Now promote to default agent so it handles inbound pairing requests. */
    g_dbus_connection_call(conn, "org.bluez", "/org/bluez",
        "org.bluez.AgentManager1", "RequestDefaultAgent",
        g_variant_new("(o)", AGENT_PATH), NULL,
        G_DBUS_CALL_FLAGS_NONE, -1, NULL,
        (GAsyncReadyCallback)request_default_cb, NULL);
}

bool agent_register(GDBusConnection *conn, ProvdApp *app, GError **error)
{
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(AGENT_INTROSPECTION_XML, error);
    if (!info)
        return false;

    guint id = g_dbus_connection_register_object(conn, AGENT_PATH,
        info->interfaces[0], &g_agent_vtable, app, NULL, error);
    g_dbus_node_info_unref(info);
    if (!id)
        return false;

    /* Async: RegisterAgent(path, "DisplayYesNo") then RequestDefaultAgent.
     * DisplayYesNo lets BlueZ call our RequestConfirmation handler for SC
     * Numeric Comparison (which we auto-accept). NoInputNoOutput makes BlueZ
     * auto-reply Negative to User Confirmation → pairing fails. */
    g_dbus_connection_call(conn, "org.bluez", "/org/bluez",
        "org.bluez.AgentManager1", "RegisterAgent",
        g_variant_new("(os)", AGENT_PATH, "DisplayYesNo"), NULL,
        G_DBUS_CALL_FLAGS_NONE, -1, NULL,
        (GAsyncReadyCallback)register_agent_cb, NULL);

    return true;
}
