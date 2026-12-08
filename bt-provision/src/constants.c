/*
 * constants.c — passphrase resolution from environment.
 */
#include "constants.h"

#include <stdlib.h>
#include <unistd.h>
#include <ctype.h>

const gchar *bt_prov_get_passphrase(void)
{
    const gchar *p = g_getenv("BT_PROV_PASSPHRASE");
    return (p && *p) ? p : DEFAULT_PASSPHRASE;
}

/* BLE Local Name must be printable ASCII (EIR AD type 0x08/0x09); spaces and
 * control chars make some scanners/Chromium misbehave. We sanitize the host
 * hostname into a safe name and fall back to the default if nothing usable.
 *
 * NOT cached: the caller compares the current value against its last-seen
 * name to detect "the admin ran hostnamectl set-hostname" and re-registers
 * the BlueZ advertisement so the new name propagates to scanners. Caching
 * here would defeat that auto-sync. gethostname() is cheap (~syscall). */
const gchar *bt_prov_get_local_name(void)
{
    static gchar name[250] = {0};
    char host[256] = {0};
    if (gethostname(host, sizeof(host) - 1) != 0) {
        g_strlcpy(name, BT_PROV_ADVERTISED_LOCAL_NAME, sizeof(name));
        return name;
    }

    /* Sanitize: keep printable ASCII (0x20-0x7e), collapse runs of spaces and
     * control chars into a single '-', trim leading/trailing '-'. */
    gsize out = 0;
    gboolean last_was_dash = TRUE;   // suppress leading dashes
    for (gsize i = 0; host[i] && out < sizeof(name) - 1; i++) {
        unsigned char c = (unsigned char)host[i];
        if (c >= 0x20 && c != 0x7f && isprint(c) && c != ' ') {
            name[out++] = (gchar)c;
            last_was_dash = FALSE;
        } else if (!last_was_dash) {
            name[out++] = '-';
            last_was_dash = TRUE;
        }
    }
    /* trim trailing dash */
    while (out > 0 && name[out - 1] == '-')
        out--;
    name[out] = 0;

    if (out == 0)
        g_strlcpy(name, BT_PROV_ADVERTISED_LOCAL_NAME, sizeof(name));
    return name;
}
