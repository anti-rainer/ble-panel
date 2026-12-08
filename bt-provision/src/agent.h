/*
 * agent.h — BlueZ Agent1 (DisplayYesNo, auto-confirm) registration.
 *
 * Registers a pairing agent. bt-provision's GATT characteristics are open
 * (no encrypt-* flag) so pairing is not required for normal operation, but
 * the agent handles any OS-initiated pairing/service-authorization that
 * occurs incidentally (e.g. a central that insists on bonding) by
 * auto-accepting, so the flow never deadlocks waiting on a headless device.
 */
#ifndef BT_PROV_AGENT_H
#define BT_PROV_AGENT_H

#include <gio/gio.h>
#include <stdbool.h>
#include "gatt-objects.h"

/* Register a KeyboardDisplay agent at /org/btprov/agent and make it the default.
 * Must be called after gatt_objects_register, before g_main_loop_run. The app
 * pointer provides single-connection enforcement. Returns true on local
 * registration success (remote RegisterAgent is async, logged on finish). */
bool agent_register(GDBusConnection *conn, ProvdApp *app, GError **error);

#endif /* BT_PROV_AGENT_H */
