/*
 * term.h — interactive shell terminal over BLE GATT.
 *
 * Spawns /bin/bash on a pseudo-terminal (forkpty) and bridges its stdin/stdout
 * to the term-stdin / term-stdout GATT characteristics. The PTY master fd is
 * watched by a GLib IO source attached to the main GMainLoop; output read from
 * the PTY is forwarded via the TermOutputCb registered at startup.
 *
 * Lifecycle: the PTY is started lazily on the first StartNotify of
 * term-stdout and torn down when the child exits (G_IO_HUP). Control commands
 * (window resize, keepalive ping) come in via term-ctrl writes.
 */
#ifndef BT_PROV_TERM_H
#define BT_PROV_TERM_H

#include <glib.h>
#include <stdbool.h>

/* Sink for PTY output. Called on the main loop whenever the PTY produces data.
 * (data, len, user_data) where user_data is the app handle passed to
 * term_set_output_cb. Implementations are expected to forward to a GATT
 * notify via gatt_objects_emit_term_stdout(). */
typedef void (*TermOutputCb)(const guint8 *data, gsize len, gpointer user_data);

/* Register the output sink + the app handle carried into each callback. Called
 * once at startup from gatt-server.c main. */
void term_set_output_cb(TermOutputCb cb, gpointer user_data);

/* Spawn /bin/bash on a fresh PTY and arm the readable watch. Safe to call only
 * when not already running. Returns true on success; on failure logs and
 * returns false (non-fatal — WiFi provisioning keeps working without a terminal).
 * The output callback (term_set_output_cb) must already be set, because the
 * ctrl 0x02 ping path also routes through it. */
bool term_start(void);

/* Stop the PTY: drop the IO watch, close the master fd, reap the child.
 * Idempotent. */
void term_stop(void);

/* Write user input (term-stdin) into the PTY master fd. Returns bytes written
 * or -1 on error. Non-blocking fd; short writes are retried by the caller. */
gssize term_write_stdin(const guint8 *data, gsize len);

/* Handle a term-ctrl write. payload layout:
 *   0x01 [rows u8] [cols u8]  → ioctl TIOCSWINSZ
 *   0x02                       → keepalive ping: emit one NUL stdout byte
 *                               (xterm.js ignores it) to refresh the BLE link.
 * Auth gating + session_touch happens in the GATT write handler, not here. */
void term_handle_ctrl(const guint8 *data, gsize len);

/* Whether a PTY child is currently running. */
bool term_is_running(void);

#endif /* BT_PROV_TERM_H */
