//! Interactive bash over a PTY, bridged to the BLE term characteristics.

use std::io::{Read, Write};
use std::sync::{Arc, Mutex};

use portable_pty::{native_pty_system, Child, CommandBuilder, MasterPty, PtySize};
use tokio::sync::mpsc;

use crate::state::{Ctx, IDX_TERM_OUT};

struct TermState {
    master: Box<dyn MasterPty + Send>,
    writer: Box<dyn Write + Send>,
    child: Box<dyn Child + Send + Sync>,
}

pub struct Terminal {
    inner: Mutex<Option<TermState>>,
}

impl Default for Terminal {
    fn default() -> Self {
        Self::new()
    }
}

impl Terminal {
    pub fn new() -> Self {
        Self { inner: Mutex::new(None) }
    }

    pub fn running(&self) -> bool {
        self.inner.lock().unwrap().is_some()
    }

    /// Start /bin/bash on a fresh PTY and forward its output to term-stdout.
    pub fn start(&self, ctx: Arc<Ctx>) -> bool {
        let mut guard = self.inner.lock().unwrap();
        if guard.is_some() {
            return true;
        }

        let pty = native_pty_system();
        let pair = match pty.openpty(PtySize {
            rows: 24,
            cols: 80,
            pixel_width: 0,
            pixel_height: 0,
        }) {
            Ok(p) => p,
            Err(e) => {
                log::error!("openpty failed: {e}");
                return false;
            }
        };

        let mut cmd = CommandBuilder::new("/bin/bash");
        cmd.env("TERM", "xterm-256color");
        cmd.env("LANG", "C.UTF-8");
        cmd.cwd("/root");

        let child = match pair.slave.spawn_command(cmd) {
            Ok(c) => c,
            Err(e) => {
                log::error!("spawn bash failed: {e}");
                return false;
            }
        };
        drop(pair.slave);

        let master = pair.master;
        let mut reader = match master.try_clone_reader() {
            Ok(r) => r,
            Err(e) => {
                log::error!("pty reader failed: {e}");
                return false;
            }
        };
        let writer = match master.take_writer() {
            Ok(w) => w,
            Err(e) => {
                log::error!("pty writer failed: {e}");
                return false;
            }
        };

        let (tx, mut rx) = mpsc::unbounded_channel::<Vec<u8>>();
        std::thread::Builder::new()
            .name("pty-reader".into())
            .spawn(move || {
                let mut buf = [0u8; 2048];
                loop {
                    match reader.read(&mut buf) {
                        Ok(0) => break,
                        Ok(n) => {
                            if tx.send(buf[..n].to_vec()).is_err() {
                                break;
                            }
                        }
                        Err(_) => break,
                    }
                }
            })
            .ok();

        let ctx2 = ctx.clone();
        tokio::spawn(async move {
            // A GATT notification can carry at most (MTU-3) bytes; BlueZ silently
            // drops or truncates anything larger. 180 bytes is what the original
            // C backend used and stays under the smallest MTU Windows/Android
            // negotiate in practice (185 => 182 usable).
            const CHUNK: usize = 180;
            while let Some(bytes) = rx.recv().await {
                for part in bytes.chunks(CHUNK) {
                    ctx2.emit_value(IDX_TERM_OUT, part.to_vec()).await;
                }
            }
        });

        *guard = Some(TermState { master, writer, child });
        log::info!("terminal started");
        true
    }

    pub fn write(&self, data: &[u8]) {
        if let Some(st) = self.inner.lock().unwrap().as_mut() {
            if let Err(e) = st.writer.write_all(data) {
                log::warn!("pty write failed: {e}");
            }
            let _ = st.writer.flush();
        }
    }

    pub fn resize(&self, rows: u16, cols: u16) {
        if let Some(st) = self.inner.lock().unwrap().as_mut() {
            let _ = st.master.resize(PtySize {
                rows: rows.max(1),
                cols: cols.max(1),
                pixel_width: 0,
                pixel_height: 0,
            });
        }
    }

    pub fn stop(&self) {
        if let Some(mut st) = self.inner.lock().unwrap().take() {
            let _ = st.child.kill();
        }
    }
}
