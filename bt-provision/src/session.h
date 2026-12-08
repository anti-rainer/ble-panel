/*
 * session.h — per-process auth state for the provisioning GATT server.
 *
 * Web Bluetooth gives the GATT server no clean per-connection identity at the
 * D-Bus level, so authentication is modeled as a module singleton gated by a
 * short idle expiry plus a sliding-window failure rate limit.
 */
#ifndef BT_PROV_SESSION_H
#define BT_PROV_SESSION_H

#include "constants.h"
#include <glib.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    GMutex lock;

    bool authenticated;
    gint64 auth_expires_us;   /* 0 when not authenticated */

    /* sliding-window failure accounting */
    gint64 fail_times_us[AUTH_FAIL_LIMIT];
    size_t fail_count;
    gint64 locked_until_us;   /* 0 when not rate-limited */
} Session;

void session_init(Session *s);
void session_reset(Session *s);

/* Returns true if the link is currently rate-limited. */
bool session_is_locked(Session *s);

/* Consume an auth attempt. Returns true on success (and marks authenticated).
 * On failure records the attempt and applies the sliding-window lock. */
bool session_authenticate(Session *s, const gchar *passphrase);

/* Returns true if calls are currently authenticated; refreshes the idle
 * expiry on each call. */
bool session_is_authenticated(Session *s);

/* Mark fresh activity (any write) to extend the idle expiry. */
void session_touch(Session *s);

/* Force-clear authentication (e.g. on disable). */
void session_clear_auth(Session *s);

#endif /* BT_PROV_SESSION_H */
