/*
 * wifi.c — apply WiFi configuration via nmcli on a worker thread.
 *
 * nmcli connection up can take 20-40s, so it MUST run off the GMainLoop. The
 * final status is delivered back via g_idle_add so the notify happens on the
 * main thread.
 */
#include "wifi.h"
#include "constants.h"

#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <fcntl.h>

#define KNOWN_FILE "/etc/bt-provision/known_networks"
#define KNOWN_PSK_FILE "/etc/bt-provision/known_psks"

/* ---- buffered config (protected by a mutex) ------------------------- */
static GMutex g_buf_lock;
static gchar  g_ssid[256] = {0};
static gchar  g_psk[256]  = {0};

void wifi_set_ssid(const gchar *ssid)
{
    g_mutex_lock(&g_buf_lock);
    g_strlcpy(g_ssid, ssid ? ssid : "", sizeof(g_ssid));
    g_mutex_unlock(&g_buf_lock);
}

void wifi_set_psk(const gchar *psk)
{
    g_mutex_lock(&g_buf_lock);
    g_strlcpy(g_psk, psk ? psk : "", sizeof(g_psk));
    g_mutex_unlock(&g_buf_lock);
}

bool wifi_get_buffered(gchar **out_ssid, gchar **out_psk)
{
    g_mutex_lock(&g_buf_lock);
    *out_ssid = g_strdup(g_ssid);
    *out_psk  = g_strdup(g_psk);
    g_mutex_unlock(&g_buf_lock);
    return (g_ssid[0] != '\0' && g_psk[0] != '\0');
}

/* ---- result carrier back to the main loop --------------------------- */
typedef struct {
    WifiResultCb cb;
    gpointer user_data;
    guint8 status;        /* STATUS_* byte */
    gchar message[256];
} WifiResult;

static gboolean deliver_result(gpointer data)
{
    WifiResult *r = (WifiResult *)data;
    if (r->cb)
        r->cb(r->status, r->message, r->user_data);
    g_free(r);
    return G_SOURCE_REMOVE;
}

/* ---- runner helper: run a child with argv, capture exit code ---------- */
static int run_argv(char **argv, gchar **err_text)
{
    gint exit_status = 0;
    GError *err = NULL;

    /* stdout/stderr discarded (STDERR_TO_DEV_NULL + NULL stdout); we only
     * need the exit code. Passing a non-NULL stderr_out together with
     * STDERR_TO_DEV_NULL fails g_spawn_sync's precondition. */
    if (!g_spawn_sync(NULL, argv, NULL,
                      G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL, &exit_status, &err)) {
        if (err_text)
            *err_text = g_strdup_printf("spawn failed: %s",
                                        err ? err->message : "(unknown)");
        if (err) g_error_free(err);
        return -1;
    }

    if (!g_spawn_check_wait_status(exit_status, &err)) {
        if (err_text)
            *err_text = g_strdup_printf("exit %d", exit_status);
        if (err) g_error_free(err);
        return exit_status;
    }
    return 0;
}

/* ---- worker thread -------------------------------------------------- */
typedef struct {
    WifiResultCb cb;
    gpointer user_data;
} WorkerCtx;

static gpointer wifi_worker(gpointer user_data)
{
    WorkerCtx *ctx = (WorkerCtx *)user_data;
    WifiResult *r = g_new0(WifiResult, 1);
    r->cb = ctx->cb;
    r->user_data = ctx->user_data;
    g_free(ctx);

    gchar *ssid = NULL, *psk = NULL;
    if (!wifi_get_buffered(&ssid, &psk)) {
        r->status = STATUS_WIFI_FAILED;
        g_strlcpy(r->message, "missing ssid/psk", sizeof(r->message));
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, deliver_result, r, NULL);
        return NULL;
    }

    /* 1. Check whether the profile already exists (idempotent add/modify). */
    const gchar *check_argv[] =
        { "nmcli", "connection", "show", BT_PROV_NMCLI_CON_NAME, NULL };
    gboolean exists = (run_argv((char **)check_argv, NULL) == 0);

    /* 2. Build argv as a list (no shell; SSID/PSK passed as argv elements). */
    int rc;
    if (exists) {
        char *argv[] = {
            "nmcli", "connection", "modify", (char *)BT_PROV_NMCLI_CON_NAME,
            "802-11-wireless.ssid", ssid,
            "802-11-wireless-security.key-mgmt", "wpa-psk",
            "802-11-wireless-security.psk", psk,
            "connection.autoconnect", "yes",
            NULL
        };
        rc = run_argv(argv, NULL);
    } else {
        char *argv[] = {
            "nmcli", "connection", "add", "type", "wifi",
            "ifname", "wlan0",
            "con-name", (char *)BT_PROV_NMCLI_CON_NAME,
            "ssid", ssid,
            "802-11-wireless-security.key-mgmt", "wpa-psk",
            "802-11-wireless-security.psk", psk,
            "ipv4.method", "auto",
            "connection.autoconnect", "yes",
            NULL
        };
        rc = run_argv(argv, NULL);
    }

    /* 3. Bring the connection up (synchronous; reports pass/fail). */
    gchar *err_text = NULL;
    if (rc == 0) {
        char *up_argv[] = { "nmcli", "connection", "up",
                            (char *)BT_PROV_NMCLI_CON_NAME, NULL };
        rc = run_argv(up_argv, &err_text);
    }

    if (rc != 0) {
        r->status = STATUS_WIFI_FAILED;
        g_strlcpy(r->message, err_text ? err_text : "connect failed", sizeof(r->message));
        g_free(err_text);
    } else {
        r->status = STATUS_WIFI_CONNECTED;
        g_strlcpy(r->message, "ok", sizeof(r->message));
        /* persist known network for one-tap reconnect next time */
        wifi_known_store(ssid, psk);
    }
    g_free(ssid);
    g_free(psk);

    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, deliver_result, r, NULL);
    return NULL;
}

void wifi_apply_async(WifiResultCb on_result, gpointer user_data)
{
    WorkerCtx *ctx = g_new(WorkerCtx, 1);
    ctx->cb = on_result;
    ctx->user_data = user_data;
    g_thread_try_new("wifi-apply", wifi_worker, ctx, NULL);
}

/* ---- wifi scan ----------------------------------------------------- */
/*
 * Runs `nmcli -t -f SSID,SIGNAL,SECURITY device wifi list --rescan yes`
 * (synchronous; takes ~8s), parses the colon-separated output, dedupes by
 * SSID keeping the strongest signal, and forwards each network to the main
 * loop via g_idle_add. A final end-marker callback fires when done.
 */

typedef struct {
    WifiScanItemCb item_cb;
    WifiScanEndCb  end_cb;
    gpointer user_data;
} ScanCtx;

/* Carrier for a single SSID, scheduled onto the main loop. */
typedef struct {
    WifiScanItemCb cb;
    gpointer user_data;
    gchar *ssid;
    guint8 signal;
    guint8 secured;
} ScanItem;

static gboolean deliver_scan_item(gpointer data)
{
    ScanItem *it = (ScanItem *)data;
    if (it->cb)
        it->cb(it->ssid, it->signal, it->secured, it->user_data);
    g_free(it->ssid);
    g_free(it);
    return G_SOURCE_REMOVE;
}

typedef struct {
    WifiScanEndCb cb;
    gpointer user_data;
    gboolean error;
} ScanEnd;

static gboolean deliver_scan_end(gpointer data)
{
    ScanEnd *e = (ScanEnd *)data;
    if (e->cb)
        e->cb(e->error, e->user_data);
    g_free(e);
    return G_SOURCE_REMOVE;
}

/* run argv capturing stdout into a newly-allocated string. Returns 0 on
 * success (and sets *out_stdout); non-zero on failure (and sets *err_text). */
static int run_argv_capture(char **argv, gchar **out_stdout, gchar **err_text)
{
    gint exit_status = 0;
    GError *err = NULL;
    gchar *stdout_buf = NULL;

    if (!g_spawn_sync(NULL, argv, NULL,
                      G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, &stdout_buf, NULL, &exit_status, &err)) {
        if (err_text)
            *err_text = g_strdup_printf("spawn failed: %s", err->message);
        g_error_free(err);
        return -1;
    }
    if (!g_spawn_check_wait_status(exit_status, &err)) {
        if (err_text)
            *err_text = g_strdup_printf("exit %d", exit_status);
        g_error_free(err);
        /* still hand back whatever stdout we got */
        if (out_stdout) *out_stdout = stdout_buf; else g_free(stdout_buf);
        return exit_status;
    }
    if (out_stdout) *out_stdout = stdout_buf; else g_free(stdout_buf);
    return 0;
}

/* Parse one "SSID:SIGNAL:SECURITY" line. Returns TRUE if it yielded a
 * usable (non-empty) SSID. */
static gboolean parse_scan_line(const gchar *line,
                                gchar **out_ssid, guint8 *out_signal,
                                guint8 *out_secured)
{
    /* nmcli -t joins fields with ':', but SSID itself may legally contain
     * ':' — so split from the RIGHT: the last field is SECURITY, the one
     * before it is SIGNAL (numeric), and everything before is the SSID. */
    const gchar *sec_colon = strrchr(line, ':');
    if (!sec_colon) return FALSE;
    const gchar *sig_start = NULL;
    const gchar *p = sec_colon - 1;
    /* find the second-to-last ':' */
    while (p > line && *p != ':') p--;
    if (*p != ':') return FALSE;
    sig_start = p + 1;
    gchar *endptr = NULL;
    long sig = strtol(sig_start, &endptr, 10);
    if (endptr != sec_colon || sig < 0 || sig > 100) return FALSE;

    gsize ssid_len = (gsize)(p - line);
    if (ssid_len == 0) return FALSE;       /* hidden / empty SSID */

    /* SECURITY is everything after sec_colon. nmcli uses "--" as the
     * placeholder for open (unencrypted) networks; treat "--" and "" as
     * open, anything else (WPA/WEP/SAE/...) as secured. */
    const gchar *sec = sec_colon + 1;
    guint8 secured = (g_strcmp0(sec, "") != 0 && g_strcmp0(sec, "--") != 0) ? 1 : 0;

    *out_ssid = g_strndup(line, ssid_len);
    *out_signal = (guint8)sig;
    *out_secured = secured;
    return TRUE;
}

static gpointer wifi_scan_worker(gpointer user_data)
{
    ScanCtx *ctx = (ScanCtx *)user_data;

    char *argv[] = {
        "nmcli", "-t",
        "-f", "SSID,SIGNAL,SECURITY",
        "device", "wifi", "list", "--rescan", "yes",
        NULL
    };
    gchar *stdout_buf = NULL;
    gchar *err_text = NULL;
    int rc = run_argv_capture(argv, &stdout_buf, &err_text);

    if (rc != 0 || !stdout_buf) {
        ScanEnd *e = g_new(ScanEnd, 1);
        e->cb = ctx->end_cb; e->user_data = ctx->user_data; e->error = TRUE;
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, deliver_scan_end, e, NULL);
        g_free(stdout_buf); g_free(err_text); g_free(ctx);
        return NULL;
    }

    /* Dedupe by SSID, keeping the strongest signal. Use a small dynamic
     * table of (ssid -> signal, secured). */
    GPtrArray *seen_ssids = g_ptr_array_new_with_free_func(g_free);
    GArray   *seen_sig    = g_array_new(FALSE, FALSE, sizeof(guint8));
    GArray   *seen_sec     = g_array_new(FALSE, FALSE, sizeof(guint8));

    gchar **lines = g_strsplit(stdout_buf, "\n", -1);
    for (gint i = 0; lines[i]; i++) {
        gchar *line = lines[i];
        if (!*line) continue;
        gchar *ssid = NULL; guint8 sig = 0, sec = 0;
        if (!parse_scan_line(line, &ssid, &sig, &sec)) continue;

        gboolean found = FALSE;
        for (guint j = 0; j < seen_ssids->len; j++) {
            if (g_strcmp0((const gchar *)g_ptr_array_index(seen_ssids, j), ssid) == 0) {
                if (sig > g_array_index(seen_sig, guint8, j)) {
                    g_array_index(seen_sig, guint8, j) = sig;
                    g_array_index(seen_sec,  guint8, j) = sec;
                }
                found = TRUE;
                break;
            }
        }
        if (!found) {
            g_ptr_array_add(seen_ssids, ssid);   /* takes ownership */
            g_array_append_val(seen_sig, sig);
            g_array_append_val(seen_sec, sec);
        } else {
            g_free(ssid);
        }
    }
    g_strfreev(lines);

    /* Stream each network to the main loop. */
    for (guint j = 0; j < seen_ssids->len; j++) {
        ScanItem *it = g_new(ScanItem, 1);
        it->cb = ctx->item_cb;
        it->user_data = ctx->user_data;
        it->ssid = g_strdup((const gchar *)g_ptr_array_index(seen_ssids, j));
        it->signal = g_array_index(seen_sig, guint8, j);
        it->secured = g_array_index(seen_sec, guint8, j);
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, deliver_scan_item, it, NULL);
    }

    g_ptr_array_free(seen_ssids, TRUE);
    g_array_free(seen_sig, TRUE);
    g_array_free(seen_sec, TRUE);
    g_free(stdout_buf);
    g_free(err_text);

    ScanEnd *e = g_new(ScanEnd, 1);
    e->cb = ctx->end_cb; e->user_data = ctx->user_data; e->error = FALSE;
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, deliver_scan_end, e, NULL);

    g_free(ctx);
    return NULL;
}

void wifi_scan_async(WifiScanItemCb on_item, WifiScanEndCb on_end,
                    gpointer user_data)
{
    ScanCtx *ctx = g_new(ScanCtx, 1);
    ctx->item_cb = on_item;
    ctx->end_cb = on_end;
    ctx->user_data = user_data;
    g_thread_try_new("wifi-scan", wifi_scan_worker, ctx, NULL);
}

/* ---- wifi status poll (async, worker thread) ----------------------- */
typedef struct {
    WifiStatusCb cb;
    gpointer user_data;
    gboolean connected;
    gchar ssid[33];
    gchar ip[48];
    gboolean is_hotspot;
} StatusResult;

/* Runs nmcli synchronously to query wlan0 state. Used to be a worker thread,
 * but glibc 2.41 doesn't return the 8MB malloc-arena mmap when a detached
 * thread exits — every 10s poll spawned a fresh thread → fresh arena →
 * VmSize grew ~8MB/10s (872 arenas = 7GB after hours). nmcli itself is
 * ~30ms, cheap enough to run inline on the GMainLoop tick (10s cadence).
 * The caller (status_poll_tick) already runs on the main loop, so we just
 * call this directly and dispatch the callback inline. */
static void wifi_status_query(StatusResult *r)
{
    char *argv[] = {
        "nmcli", "-t", "-f", "GENERAL.STATE,GENERAL.CONNECTION,IP4.ADDRESS",
        "device", "show", "wlan0", NULL
    };
    gchar *out = NULL;
    if (run_argv_capture(argv, &out, NULL) == 0 && out) {
        gchar *profile = NULL;   /* connection profile name, e.g. "btprov" */
        gchar **lines = g_strsplit(out, "\n", -1);
        for (gint i = 0; lines[i]; i++) {
            if (g_str_has_prefix(lines[i], "GENERAL.STATE:")) {
                /* nmcli states: "100 (connected)", "30 (disconnected)",
                 * "20 (unavailable)", "50 (unmanaged)", etc. The naive
                 * strstr(lines[i], "connected") wrongly matched "disconnected"
                 * (which CONTAINS "connected" as a substring), reporting
                 * connected=true even after a disconnect — which kept the web's
                 * status bar stuck on the last SSID and the disconnect button
                 * visible. Match the numeric prefix: NM_DEVICE_STATE_ACTIVATED
                 * is 100, the only state we treat as "connected". */
                const gchar *v = lines[i] + strlen("GENERAL.STATE:");
                r->connected = g_str_has_prefix(v, "100");
            } else if (g_str_has_prefix(lines[i], "GENERAL.CONNECTION:")) {
                const gchar *v = lines[i] + strlen("GENERAL.CONNECTION:");
                if (*v && g_strcmp0(v, "--") != 0)
                    profile = g_strdup(v);
            } else if (g_str_has_prefix(lines[i], "IP4.ADDRESS[1]:")) {
                const gchar *v = lines[i] + strlen("IP4.ADDRESS[1]:");
                /* nmcli reports "192.168.0.106/24"; strip the prefix. */
                gchar *slash = strchr(v, '/');
                if (slash) *slash = '\0';
                g_strlcpy(r->ip, *v ? v : "", sizeof(r->ip));
            }
        }
        g_strfreev(lines);

        /* GENERAL.CONNECTION returns the profile name (we hardcode
         * "btprov"), not the SSID. Resolve the real SSID from the profile. */
        if (profile) {
            gchar *ssid_argv[] = {
                "nmcli", "-t", "-f", "802-11-wireless.ssid",
                "connection", "show", profile, NULL
            };
            gchar *ssid_out = NULL;
            if (run_argv_capture(ssid_argv, &ssid_out, NULL) == 0 && ssid_out) {
                /* output: "802-11-wireless.ssid:TP-LINK_5C0B2A" or "--" */
                const gchar *prefix = "802-11-wireless.ssid:";
                if (g_str_has_prefix(ssid_out, prefix)) {
                    const gchar *v = ssid_out + strlen(prefix);
                    g_strstrip((gchar *)v);
                    if (*v && g_strcmp0(v, "--") != 0)
                        g_strlcpy(r->ssid, v, sizeof(r->ssid));
                }
            }
            g_free(ssid_out);

            /* Detect AP (hotspot) mode: query 802-11-wireless.mode → "ap".
             * Lets the web toggle its WiFi/Hotspot tab + disconnect button. */
            gchar *mode_argv[] = {
                "nmcli", "-t", "-f", "802-11-wireless.mode",
                "connection", "show", profile, NULL
            };
            gchar *mode_out = NULL;
            if (run_argv_capture(mode_argv, &mode_out, NULL) == 0 && mode_out) {
                const gchar *prefix = "802-11-wireless.mode:";
                if (g_str_has_prefix(mode_out, prefix)) {
                    const gchar *v = mode_out + strlen(prefix);
                    g_strstrip((gchar *)v);
                    r->is_hotspot = (g_strcmp0(v, "ap") == 0);
                }
            }
            g_free(mode_out);
            g_free(profile);
        }
    }
    g_free(out);
    /* Inline callback (we're already on the main loop). No g_idle_add —
     * that would just defer to the next loop iteration without benefit,
     * and the idle source's NULL destroy-notify was fine but pointless. */
    if (r->cb)
        r->cb(r->connected, r->ssid, r->ip, r->is_hotspot, r->user_data);
    g_free(r);
}

void wifi_status_poll_async(WifiStatusCb on_result, gpointer user_data)
{
    StatusResult *r = g_new0(StatusResult, 1);
    r->cb = on_result;
    r->user_data = user_data;
    wifi_status_query(r);
}

/* ---- known-networks store ----------------------------------------- *
 * known_networks: one SSID per line (0600, exposed to the web page via
 *   notify, contains NO secrets).
 * known_psks: SSID\tPSK per line (0600, stays on device, used to auto-fill
 *   PSK when the web page reconnects to a saved network via SSID only).
 */
static void ensure_known_files(void)
{
    g_mkdir_with_parents("/etc/bt-provision", 0700);
    /* create if missing with safe perms */
    int fd;
    if (!g_file_test(KNOWN_FILE, G_FILE_TEST_EXISTS)) {
        fd = open(KNOWN_FILE, O_WRONLY | O_CREAT, 0600);
        if (fd >= 0) close(fd);
    }
    if (!g_file_test(KNOWN_PSK_FILE, G_FILE_TEST_EXISTS)) {
        fd = open(KNOWN_PSK_FILE, O_WRONLY | O_CREAT, 0600);
        if (fd >= 0) close(fd);
    }
}

void wifi_known_store(const gchar *ssid, const gchar *psk)
{
    if (!ssid || !*ssid) return;
    ensure_known_files();

    /* Append SSID to known_networks if not present. */
    gchar *known = NULL;
    g_file_get_contents(KNOWN_FILE, &known, NULL, NULL);
    gchar *line = g_strdup_printf("%s\n", ssid);
    if (!known || !g_strrstr(known, line)) {
        gchar *new_known = g_strconcat(known ? known : "", line, NULL);
        g_file_set_contents(KNOWN_FILE, new_known, -1, NULL);
        g_free(new_known);
    }
    g_free(known);
    g_free(line);

    if (!psk || !*psk) return;
    /* Replace PSK line for this SSID in known_psks. */
    gchar *psks = NULL;
    g_file_get_contents(KNOWN_PSK_FILE, &psks, NULL, NULL);
    GString *out = g_string_new(NULL);
    gboolean found = FALSE;
    if (psks) {
        gchar **lines = g_strsplit(psks, "\n", -1);
        for (gint i = 0; lines[i]; i++) {
            if (!*lines[i]) continue;
            gchar **kv = g_strsplit(lines[i], "\t", 2);
            if (kv[0] && g_strcmp0(kv[0], ssid) == 0) {
                g_string_append_printf(out, "%s\t%s\n", ssid, psk);
                found = TRUE;
            } else {
                g_string_append_printf(out, "%s\n", lines[i]);
            }
            g_strfreev(kv);
        }
        g_strfreev(lines);
    }
    if (!found)
        g_string_append_printf(out, "%s\t%s\n", ssid, psk);
    g_file_set_contents(KNOWN_PSK_FILE, out->str, out->len, NULL);
    g_string_free(out, TRUE);
    g_free(psks);
}

gchar *wifi_known_get_psk(const gchar *ssid)
{
    if (!ssid || !*ssid) return NULL;
    gchar *psks = NULL;
    if (!g_file_get_contents(KNOWN_PSK_FILE, &psks, NULL, NULL))
        return NULL;
    gchar *result = NULL;
    gchar **lines = g_strsplit(psks, "\n", -1);
    for (gint i = 0; lines[i] && !result; i++) {
        if (!*lines[i]) continue;
        gchar **kv = g_strsplit(lines[i], "\t", 2);
        if (kv[0] && g_strcmp0(kv[0], ssid) == 0)
            result = g_strdup(kv[1] ? kv[1] : "");
        g_strfreev(kv);
    }
    g_strfreev(lines);
    g_free(psks);
    return result;
}

void wifi_complete_psk_if_known(void)
{
    g_mutex_lock(&g_buf_lock);
    gchar *ssid = g_strdup(g_ssid);
    gchar *psk = g_strdup(g_psk);
    g_mutex_unlock(&g_buf_lock);

    /* Only auto-fill when SSID set and PSK empty. */
    if (*ssid && !*psk) {
        gchar *saved_psk = wifi_known_get_psk(ssid);
        if (saved_psk && *saved_psk) {
            g_mutex_lock(&g_buf_lock);
            g_strlcpy(g_psk, saved_psk, sizeof(g_psk));
            g_mutex_unlock(&g_buf_lock);
        }
        g_free(saved_psk);
    }
    g_free(ssid);
    g_free(psk);
}

void wifi_known_list_push(KnownItemCb item_cb, KnownEndCb end_cb,
                          gpointer user_data)
{
    gchar *known = NULL;
    if (g_file_get_contents(KNOWN_FILE, &known, NULL, NULL) && known) {
        gchar **lines = g_strsplit(known, "\n", -1);
        for (gint i = 0; lines[i]; i++) {
            if (*lines[i] && item_cb)
                item_cb(lines[i], user_data);
        }
        g_strfreev(lines);
    }
    g_free(known);
    if (end_cb) end_cb(user_data);
}

/* Resolve the currently-active SSID via the btprov NM profile. Returns a
 * newly-allocated string (caller frees) or NULL if not connected via btprov. */
static gchar *wifi_active_ssid_via_btprov(void)
{
    char *conn_argv[] = {
        "nmcli", "-t", "-f", "GENERAL.CONNECTION",
        "device", "show", "wlan0", NULL
    };
    gchar *out = NULL;
    gchar *profile = NULL;
    if (run_argv_capture(conn_argv, &out, NULL) == 0 && out) {
        const gchar *prefix = "GENERAL.CONNECTION:";
        gchar **lines = g_strsplit(out, "\n", -1);
        for (gint i = 0; lines[i]; i++) {
            if (g_str_has_prefix(lines[i], prefix)) {
                const gchar *v = lines[i] + strlen(prefix);
                if (*v && g_strcmp0(v, "--") != 0)
                    profile = g_strdup(v);
                break;
            }
        }
        g_strfreev(lines);
    }
    g_free(out);
    if (!profile) return NULL;
    if (g_strcmp0(profile, BT_PROV_NMCLI_CON_NAME) != 0) {
        g_free(profile);
        return NULL;   /* active connection is not our profile */
    }

    gchar *ssid = NULL;
    char *ssid_argv[] = {
        "nmcli", "-t", "-f", "802-11-wireless.ssid",
        "connection", "show", profile, NULL
    };
    gchar *ssid_out = NULL;
    if (run_argv_capture(ssid_argv, &ssid_out, NULL) == 0 && ssid_out) {
        const gchar *prefix = "802-11-wireless.ssid:";
        if (g_str_has_prefix(ssid_out, prefix)) {
            gchar *v = ssid_out + strlen(prefix);
            g_strstrip(v);
            if (*v && g_strcmp0(v, "--") != 0)
                ssid = g_strdup(v);
        }
    }
    g_free(ssid_out);
    g_free(profile);
    return ssid;
}

gboolean wifi_known_forget(const gchar *ssid)
{
    if (!ssid || !*ssid) return FALSE;
    ensure_known_files();

    /* Remove the SSID line from known_networks (SSID list). */
    gchar *known = NULL;
    if (g_file_get_contents(KNOWN_FILE, &known, NULL, NULL)) {
        GString *out = g_string_new(NULL);
        gchar **lines = g_strsplit(known, "\n", -1);
        for (gint i = 0; lines[i]; i++) {
            if (!*lines[i]) continue;
            if (g_strcmp0(lines[i], ssid) != 0)
                g_string_append_printf(out, "%s\n", lines[i]);
        }
        g_strfreev(lines);
        g_file_set_contents(KNOWN_FILE, out->str, out->len, NULL);
        g_string_free(out, TRUE);
    }
    g_free(known);

    /* Remove the SSID's PSK line from known_psks. */
    gchar *psks = NULL;
    if (g_file_get_contents(KNOWN_PSK_FILE, &psks, NULL, NULL)) {
        GString *out = g_string_new(NULL);
        gchar **lines = g_strsplit(psks, "\n", -1);
        for (gint i = 0; lines[i]; i++) {
            if (!*lines[i]) continue;
            gchar **kv = g_strsplit(lines[i], "\t", 2);
            if (kv[0] && g_strcmp0(kv[0], ssid) != 0)
                g_string_append_printf(out, "%s\n", lines[i]);
            g_strfreev(kv);
        }
        g_strfreev(lines);
        g_file_set_contents(KNOWN_PSK_FILE, out->str, out->len, NULL);
        g_string_free(out, TRUE);
    }
    g_free(psks);

    /* If the btprov profile currently points at this SSID, delete it so NM
     * does not auto-reconnect; the device will fall back to whatever else NM
     * has. Returns TRUE only when the active profile was deleted. */
    gboolean deleted_profile = FALSE;
    gchar *active = wifi_active_ssid_via_btprov();
    if (active && g_strcmp0(active, ssid) == 0) {
        char *del_argv[] = { "nmcli", "connection", "delete",
                             (char *)BT_PROV_NMCLI_CON_NAME, NULL };
        if (run_argv(del_argv, NULL) == 0)
            deleted_profile = TRUE;
    }
    g_free(active);
    return deleted_profile;
}

/* ---- hotspot (AP mode) --------------------------------------------- *
 * Mirrors the STA apply path but drives `nmcli device wifi hotspot`. PSK
 * may be empty for an open hotspot. Persisted to hotspot.env (0600) so the
 * web form prefills + the autostart-on-boot path can re-create it.
 */
#define HOTSPOT_FILE "/etc/bt-provision/hotspot.env"

static GMutex g_hot_lock;
static gchar  g_hot_ssid[256] = {0};
static gchar  g_hot_psk[256]  = {0};

void wifi_set_hotspot_ssid(const gchar *ssid)
{
    g_mutex_lock(&g_hot_lock);
    g_strlcpy(g_hot_ssid, ssid ? ssid : "", sizeof(g_hot_ssid));
    g_mutex_unlock(&g_hot_lock);
}

void wifi_set_hotspot_psk(const gchar *psk)
{
    g_mutex_lock(&g_hot_lock);
    g_strlcpy(g_hot_psk, psk ? psk : "", sizeof(g_hot_psk));
    g_mutex_unlock(&g_hot_lock);
}

/* Forward decl — defined with the env helpers below; the worker needs it to
 * persist creds on success. */
void wifi_hotspot_env_write(const gchar *ssid, const gchar *psk);

bool wifi_get_hotspot_buffered(gchar **out_ssid, gchar **out_psk)
{
    g_mutex_lock(&g_hot_lock);
    *out_ssid = g_strdup(g_hot_ssid);
    *out_psk  = (g_hot_psk[0] != '\0') ? g_strdup(g_hot_psk) : NULL;
    gboolean have_ssid = (g_hot_ssid[0] != '\0');
    g_mutex_unlock(&g_hot_lock);
    return have_ssid;
}

static gpointer wifi_hotspot_worker(gpointer user_data)
{
    WorkerCtx *ctx = (WorkerCtx *)user_data;
    WifiResult *r = g_new0(WifiResult, 1);
    r->cb = ctx->cb;
    r->user_data = ctx->user_data;
    g_free(ctx);

    gchar *ssid = NULL, *psk = NULL;
    if (!wifi_get_hotspot_buffered(&ssid, &psk) || !ssid || !*ssid) {
        r->status = STATUS_HOTSPOT_FAILED;
        g_strlcpy(r->message, "missing ssid", sizeof(r->message));
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, deliver_result, r, NULL);
        g_free(ssid); g_free(psk);
        return NULL;
    }

    /* Delete any prior bthot profile so `nmcli device wifi hotspot` (which
     * creates+activates in one shot) doesn't collide with an existing name. */
    char *del_argv[] = { "nmcli", "connection", "delete",
                         (char *)BT_PROV_HOTSPOT_CON_NAME, NULL };
    run_argv(del_argv, NULL);

    /* Build argv. PSK optional → open hotspot. argv members must outlive the
     * call; ssid/psk are heap-allocated above and g_strdup'd into the list. */
    GPtrArray *argv = g_ptr_array_new();
    g_ptr_array_add(argv, "nmcli");
    g_ptr_array_add(argv, "device");
    g_ptr_array_add(argv, "wifi");
    g_ptr_array_add(argv, "hotspot");
    g_ptr_array_add(argv, "con-name");
    g_ptr_array_add(argv, (char *)BT_PROV_HOTSPOT_CON_NAME);
    g_ptr_array_add(argv, "ifname");
    g_ptr_array_add(argv, "wlan0");
    g_ptr_array_add(argv, "ssid");
    g_ptr_array_add(argv, ssid);
    if (psk && *psk) {
        g_ptr_array_add(argv, "password");
        g_ptr_array_add(argv, psk);
    }
    g_ptr_array_add(argv, NULL);

    int rc = run_argv((char **)argv->pdata, NULL);
    g_ptr_array_free(argv, FALSE);

    if (rc == 0) {
        r->status = STATUS_HOTSPOT_ACTIVE;
        g_strlcpy(r->message, "hotspot up", sizeof(r->message));
        wifi_hotspot_env_write(ssid, psk);   /* persist for web prefill + autostart */
    } else {
        r->status = STATUS_HOTSPOT_FAILED;
        g_strlcpy(r->message, "hotspot failed", sizeof(r->message));
    }
    g_free(ssid); g_free(psk);
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, deliver_result, r, NULL);
    return NULL;
}

void wifi_hotspot_apply_async(WifiResultCb on_result, gpointer user_data)
{
    WorkerCtx *ctx = g_new0(WorkerCtx, 1);
    ctx->cb = on_result;
    ctx->user_data = user_data;
    g_thread_try_new("wifi-hotspot", wifi_hotspot_worker, ctx, NULL);
}

static gpointer wifi_disconnect_worker(gpointer user_data)
{
    WorkerCtx *ctx = (WorkerCtx *)user_data;
    WifiResult *r = g_new0(WifiResult, 1);
    r->cb = ctx->cb;
    r->user_data = ctx->user_data;
    g_free(ctx);

    char *argv[] = { "nmcli", "device", "disconnect", "wlan0", NULL };
    gchar *err_text = NULL;
    int rc = run_argv(argv, &err_text);
    if (rc == 0) {
        r->status = STATUS_WIFI_DISCONNECTED;
        g_strlcpy(r->message, "disconnected", sizeof(r->message));
    } else {
        r->status = STATUS_WIFI_FAILED;
        g_strlcpy(r->message, err_text ? err_text : "disconnect failed",
                  sizeof(r->message));
    }
    g_free(err_text);
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, deliver_result, r, NULL);
    return NULL;
}

void wifi_disconnect_async(WifiResultCb on_result, gpointer user_data)
{
    WorkerCtx *ctx = g_new0(WorkerCtx, 1);
    ctx->cb = on_result;
    ctx->user_data = user_data;
    g_thread_try_new("wifi-disconnect", wifi_disconnect_worker, ctx, NULL);
}

/* ---- hotspot.env persistence --------------------------------------- *
 * Simple key=value file, 0600 root-only. Keys: autostart (0/1), ssid, psk.
 * psk may be empty for an open hotspot. Used by the web form (via the
 * hotspot-config read characteristic) and the boot autostart path.
 */
static gboolean hotspot_env_parse(gboolean *autostart_out,
                                  gchar **ssid_out, gchar **psk_out)
{
    gchar *contents = NULL;
    if (!g_file_get_contents(HOTSPOT_FILE, &contents, NULL, NULL))
        return FALSE;
    gboolean autostart = FALSE;
    gchar *ssid = NULL, *psk = NULL;
    gchar **lines = g_strsplit(contents, "\n", -1);
    for (gint i = 0; lines[i]; i++) {
        if (!*lines[i]) continue;
        if (g_str_has_prefix(lines[i], "autostart=")) {
            autostart = (g_strcmp0(lines[i] + strlen("autostart="), "1") == 0);
        } else if (g_str_has_prefix(lines[i], "ssid=")) {
            g_free(ssid);
            ssid = g_strdup(lines[i] + strlen("ssid="));
        } else if (g_str_has_prefix(lines[i], "psk=")) {
            g_free(psk);
            psk = g_strdup(lines[i] + strlen("psk="));
        }
    }
    g_strfreev(lines);
    g_free(contents);
    if (autostart_out) *autostart_out = autostart;
    if (ssid_out)  *ssid_out  = ssid; else g_free(ssid);
    if (psk_out)   *psk_out   = psk;  else g_free(psk);
    return TRUE;
}

void wifi_hotspot_env_write(const gchar *ssid, const gchar *psk)
{
    /* Write ssid/psk, preserving the existing autostart flag (don't clobber it
     * when only apply runs — autostart is toggled independently). */
    gboolean prev_autostart = FALSE;
    hotspot_env_parse(&prev_autostart, NULL, NULL);
    gchar *body = g_strdup_printf("autostart=%d\nssid=%s\npsk=%s\n",
                                  prev_autostart ? 1 : 0,
                                  ssid ? ssid : "",
                                  psk ? psk : "");
    g_mkdir_with_parents("/etc/bt-provision", 0700);
    g_file_set_contents(HOTSPOT_FILE, body, strlen(body), NULL);
    chmod(HOTSPOT_FILE, 0600);
    g_free(body);
}

void wifi_hotspot_autostart_set(gboolean enable)
{
    /* Toggle only the autostart flag; preserve ssid/psk. */
    gchar *cur_ssid = NULL, *cur_psk = NULL;
    hotspot_env_parse(NULL, &cur_ssid, &cur_psk);
    gchar *body = g_strdup_printf("autostart=%d\nssid=%s\npsk=%s\n",
                                  enable ? 1 : 0,
                                  cur_ssid ? cur_ssid : "",
                                  cur_psk ? cur_psk : "");
    g_mkdir_with_parents("/etc/bt-provision", 0700);
    g_file_set_contents(HOTSPOT_FILE, body, strlen(body), NULL);
    chmod(HOTSPOT_FILE, 0600);
    g_free(body);
    g_free(cur_ssid); g_free(cur_psk);
}

gboolean wifi_hotspot_config_load(gboolean *autostart_out,
                                  gchar **ssid_out, gchar **psk_out)
{
    return hotspot_env_parse(autostart_out, ssid_out, psk_out);
}

void wifi_hotspot_autostart_on_boot(void)
{
    gboolean autostart = FALSE;
    gchar *ssid = NULL;
    hotspot_env_parse(&autostart, &ssid, NULL);
    if (autostart && ssid && *ssid) {
        g_message("boot autostart: opening hotspot '%s'", ssid);
        /* Buffer the stored creds and kick the worker (fire-and-forget; the
         * status poller will reflect the result). */
        wifi_set_hotspot_ssid(ssid);
        /* psk loaded separately — autostart path needs the full creds; reload. */
        gchar *psk = NULL;
        hotspot_env_parse(NULL, NULL, &psk);
        if (psk && *psk) wifi_set_hotspot_psk(psk);
        else             wifi_set_hotspot_psk("");
        wifi_hotspot_apply_async(NULL, NULL);
        g_free(psk);
    }
    g_free(ssid);
}
