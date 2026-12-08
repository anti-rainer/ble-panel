/*
 * session.c — auth state machine.
 */
#include "session.h"
#include "constants.h"

#include <string.h>

static gint64 now_us(void)
{
    return g_get_real_time();
}

void session_init(Session *s)
{
    g_mutex_init(&s->lock);
    s->authenticated = false;
    s->auth_expires_us = 0;
    memset(s->fail_times_us, 0, sizeof(s->fail_times_us));
    s->fail_count = 0;
    s->locked_until_us = 0;
}

void session_reset(Session *s)
{
    g_mutex_lock(&s->lock);
    s->authenticated = false;
    s->auth_expires_us = 0;
    s->fail_count = 0;
    s->locked_until_us = 0;
    g_mutex_unlock(&s->lock);
}

bool session_is_locked(Session *s)
{
    bool locked = false;
    g_mutex_lock(&s->lock);
    if (s->locked_until_us) {
        if (now_us() < s->locked_until_us)
            locked = true;
        else
            s->locked_until_us = 0; /* lockout expired */
    }
    g_mutex_unlock(&s->lock);
    return locked;
}

bool session_authenticate(Session *s, const gchar *passphrase)
{
    const gchar *expected = bt_prov_get_passphrase();
    gint64 t = now_us();

    g_mutex_lock(&s->lock);

    /* honor an active lockout */
    if (s->locked_until_us && t < s->locked_until_us) {
        g_mutex_unlock(&s->lock);
        return false;
    } else if (s->locked_until_us) {
        s->locked_until_us = 0;
    }

    bool ok = (expected != NULL && passphrase != NULL &&
               g_strcmp0(expected, passphrase) == 0);

    if (ok) {
        s->authenticated = true;
        s->auth_expires_us = t + (gint64)AUTH_IDLE_EXPIRY * G_USEC_PER_SEC;
        s->fail_count = 0;
    } else {
        /* drop failures older than the window */
        gint64 cutoff = t - (gint64)AUTH_FAIL_WINDOW * G_USEC_PER_SEC;
        size_t keep = 0;
        for (size_t i = 0; i < s->fail_count; i++) {
            if (s->fail_times_us[i] > cutoff)
                s->fail_times_us[keep++] = s->fail_times_us[i];
        }
        s->fail_count = keep;
        if (s->fail_count < AUTH_FAIL_LIMIT) {
            s->fail_times_us[s->fail_count++] = t;
        } else {
            s->locked_until_us = t + (gint64)AUTH_LOCK_DURATION * G_USEC_PER_SEC;
            s->fail_count = 0;
        }
    }

    g_mutex_unlock(&s->lock);
    return ok;
}

bool session_is_authenticated(Session *s)
{
    bool ok = false;
    g_mutex_lock(&s->lock);
    if (s->authenticated) {
        if (s->auth_expires_us && now_us() > s->auth_expires_us) {
            s->authenticated = false;
            s->auth_expires_us = 0;
        } else {
            s->auth_expires_us = now_us() +
                (gint64)AUTH_IDLE_EXPIRY * G_USEC_PER_SEC;
            ok = true;
        }
    }
    g_mutex_unlock(&s->lock);
    return ok;
}

void session_touch(Session *s)
{
    g_mutex_lock(&s->lock);
    if (s->authenticated)
        s->auth_expires_us = now_us() +
            (gint64)AUTH_IDLE_EXPIRY * G_USEC_PER_SEC;
    g_mutex_unlock(&s->lock);
}

void session_clear_auth(Session *s)
{
    g_mutex_lock(&s->lock);
    s->authenticated = false;
    s->auth_expires_us = 0;
    g_mutex_unlock(&s->lock);
}
