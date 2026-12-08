/*
 * term.c — interactive shell terminal over BLE GATT.
 *
 * Design notes (new pattern for this codebase — no prior g_io_add_watch use):
 *
 *  - forkpty(3) opens a pseudo-terminal and forks; the child execs /bin/bash.
 *    Requires -lutil (Makefile).
 *  - The PTY master fd is set non-blocking and watched with g_io_add_watch on
 *    G_IO_IN | G_IO_HUP | G_IO_ERR. That source attaches to the thread-default
 *    MainContext, which is the one g_main_loop_run() pumps in gatt-server.c —
 *    so on_pty_readable runs on the main loop and can call emit_chrc_value()
 *    directly, same thread as every other notify emitter. No worker thread,
 *    no marshalling: unlike wifi.c's g_spawn_sync workers (which exist to keep
 *    20-40s nmcli calls off the loop), a PTY is a long-lived fd best served by
 *    an event source.
 *  - Output is read in ≤180-byte chunks; each chunk is forwarded as one
 *    PropertiesChanged notify via the TermOutputCb. 180 stays well under the
 *    default 23-byte MTU after BlueZ's GATT notify path is done with it
 *    (BlueZ fragments large notify payloads itself), and avoids a giant
 *    single D-Bus signal for big dumps like `dmesg`.
 */
#include "term.h"

#include <glib.h>
#include <gio/gio.h>

#include <errno.h>
#include <fcntl.h>
#include <pty.h>          /* forkpty */
#include <signal.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

/* ---- module state ---------------------------------------------------- */
static TermOutputCb s_output_cb   = NULL;
static gpointer     s_output_data = NULL;

static int          s_master_fd  = -1;
static GPid         s_child_pid  = 0;
static guint        s_io_watch   = 0;
static GIOChannel   *s_io_chan    = NULL;

/* Bound on the size of a single forwarded stdout chunk. */
#define TERM_CHUNK 180

void term_set_output_cb(TermOutputCb cb, gpointer user_data)
{
    s_output_cb   = cb;
    s_output_data = user_data;
}

bool term_is_running(void)
{
    return s_master_fd >= 0;
}

/* Forward a byte range to the web client via the registered callback. */
static void push_output(const guint8 *data, gsize len)
{
    if (s_output_cb && len)
        s_output_cb(data, len, s_output_data);
}

/* GLib IO watch callback: drain the PTY master fd and push each chunk. */
static gboolean on_pty_readable(GIOChannel *source, GIOCondition cond,
                                gpointer user_data)
{
    (void)source;
    (void)user_data;

    if (cond & (G_IO_HUP | G_IO_ERR)) {
        /* child exited or PTY closed. Drain anything left first. */
        if (cond & G_IO_IN) {
            guint8 buf[TERM_CHUNK];
            gssize n;
            do {
                n = read(s_master_fd, buf, sizeof(buf));
                if (n > 0)
                    push_output(buf, (gsize)n);
            } while (n > 0);
        }
        push_output((const guint8 *)"\r\n[pty closed]\r\n", 16);
        term_stop();
        return G_SOURCE_REMOVE;
    }

    guint8 buf[TERM_CHUNK];
    gssize n;
    /* Non-blocking fd: loop until EAGAIN so a bursty dump flushes fully. */
    do {
        n = read(s_master_fd, buf, sizeof(buf));
        if (n > 0)
            push_output(buf, (gsize)n);
    } while (n > 0);

    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        push_output((const guint8 *)"\r\n[pty read error]\r\n", 20);
        term_stop();
        return G_SOURCE_REMOVE;
    }

    return G_SOURCE_CONTINUE;
}

bool term_start(void)
{
    if (term_is_running())
        return true;
    if (!s_output_cb) {
        g_warning("term_start: no output callback registered");
        return false;
    }

    struct winsize ws = { .ws_row = 24, .ws_col = 80,
                          .ws_xpixel = 0, .ws_ypixel = 0 };
    int master_fd = -1;
    GPid pid = (GPid)forkpty(&master_fd, NULL, NULL, &ws);
    if (pid < 0) {
        g_warning("term_start: forkpty failed: %s", g_strerror(errno));
        return false;
    }

    if (pid == 0) {
        /* child */
        setsid();
        setenv("TERM", "xterm-256color", 1);
        execl("/bin/bash", "bash", "--login", (char *)NULL);
        /* if we get here, exec failed */
        const char *msg = "exec /bin/bash failed\r\n";
        write(STDERR_FILENO, msg, strlen(msg));
        _exit(127);
    }

    /* parent: make the master fd non-blocking and arm a readable watch. */
    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0)
        fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);

    s_master_fd = master_fd;
    s_child_pid = pid;
    s_io_chan = g_io_channel_unix_new(master_fd);
    g_io_channel_set_encoding(s_io_chan, NULL, NULL);   /* raw bytes */
    g_io_channel_set_buffered(s_io_chan, FALSE);
    s_io_watch = g_io_add_watch(s_io_chan,
                                G_IO_IN | G_IO_HUP | G_IO_ERR,
                                on_pty_readable, NULL);

    g_message("term: PTY started (pid %d, master fd %d)", (int)pid, master_fd);
    return true;
}

void term_stop(void)
{
    if (s_io_watch) {
        g_source_remove(s_io_watch);
        s_io_watch = 0;
    }
    if (s_io_chan) {
        g_io_channel_unref(s_io_chan);
        s_io_chan = NULL;
    }
    if (s_master_fd >= 0) {
        close(s_master_fd);
        s_master_fd = -1;
    }
    if (s_child_pid) {
        /* Reap if already dead; otherwise signal the child. bash exits on
         * master-fd close (SIGHUP) in the normal case, but be explicit. */
        kill(s_child_pid, SIGHUP);
        int status = 0;
        /* Non-blocking reap; if the child hasn't exited yet it becomes a
         * zombie that init will collect. Avoid blocking the main loop. */
        waitpid(s_child_pid, &status, WNOHANG);
        s_child_pid = 0;
    }
    g_message("term: PTY stopped");
}

gssize term_write_stdin(const guint8 *data, gsize len)
{
    if (!term_is_running())
        return -1;
    /* Normalize spaces: iOS's Chinese IME (and some others) emits a
     * NO-BREAK SPACE (U+00A0, UTF-8 c2 a0) when the user hits the spacebar in
     * symbol/Chinese mode, instead of ASCII space (0x20). bash doesn't treat
     * U+00A0 as a word separator, so "mmcli<U+00A0>-L" is parsed as a single
     * command token "mmcli\xa0-L" → "command not found". Rewrite c2 a0 → 20
     * in-place before writing to the PTY (data is the GATT write buffer;
     * we copy first since we shouldn't mutate BlueZ's buffer). */
    guint8 *buf = NULL;
    const guint8 *p = data;
    gsize plen = len;
    if (len >= 2) {
        gboolean has_nbsp = FALSE;
        for (gsize i = 0; i + 1 < len; i++) {
            if (data[i] == 0xc2 && data[i+1] == 0xa0) { has_nbsp = TRUE; break; }
        }
        if (has_nbsp) {
            buf = g_malloc(len);
            gsize o = 0;
            for (gsize i = 0; i < len; i++) {
                if (i + 1 < len && data[i] == 0xc2 && data[i+1] == 0xa0) {
                    buf[o++] = ' ';
                    i++;   /* skip the a0 */
                } else {
                    buf[o++] = data[i];
                }
            }
            p = buf;
            plen = o;
            g_message("term stdin: normalized %zu U+00A0 → ASCII space (was %zu bytes, now %zu)",
                      len - plen + 1, len, plen);
        }
    }
    /* DIAG: hex-dump every stdin write so we can prove what bytes the bash PTY
     * actually received (vs what the web thinks it sent). Remove once the
     * iOS mmcli mystery is resolved. */
    if (plen > 0 && plen <= 64) {
        char hex[3 * 64 + 1];
        gsize hp = 0;
        for (gsize i = 0; i < plen && i < 64; i++)
            hp += g_snprintf(hex + hp, sizeof(hex) - hp, "%02x ", p[i]);
        char ascii[65] = {0};
        for (gsize i = 0; i < plen && i < 64; i++) {
            guint8 c = p[i];
            ascii[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
        }
        g_message("term stdin write [%zu]: %s| %s", plen, hex, ascii);
    }
    gssize total = 0;
    /* Non-blocking: push all of it, tolerating partial writes. */
    while (total < (gssize)plen) {
        gssize n = write(s_master_fd, p + total, plen - (gsize)total);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            g_free(buf);
            return total > 0 ? total : -1;
        }
        total += n;
    }
    g_free(buf);
    return total;
}


void term_handle_ctrl(const guint8 *data, gsize len)
{
    if (!data || len < 1)
        return;

    switch (data[0]) {
    case 0x01: {  /* resize: [0x01][rows][cols] */
        if (len < 3 || !term_is_running())
            break;
        struct winsize ws;
        memset(&ws, 0, sizeof(ws));
        ws.ws_row = data[1];
        ws.ws_col = data[2];
        if (ioctl(s_master_fd, TIOCSWINSZ, &ws) < 0)
            g_warning("term: TIOCSWINSZ failed: %s", g_strerror(errno));
        break;
    }
    case 0x02: {  /* keepalive ping — emit one NUL byte to refresh the link */
        static const guint8 keepalive = 0x00;
        push_output(&keepalive, 1);
        break;
    }
    default:
        break;
    }
}
