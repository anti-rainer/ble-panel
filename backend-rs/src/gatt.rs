//! BlueZ GATT application: service, 20 characteristics, advertisement, agent.

use std::collections::HashMap;
use std::sync::atomic::Ordering;
use std::sync::Arc;

use zbus::fdo;
use zbus::interface;
use zvariant::OwnedObjectPath;
use zvariant::{OwnedValue, Value};

use crate::state::*;
use crate::sysinfo;
use crate::wifi;

// ---------------------------------------------------------------- helpers

fn ov(value: Value<'static>) -> OwnedValue {
    OwnedValue::try_from(value).expect("owned value")
}

fn packet(flags: u8, signal: u8, secured: bool, ssid: &str) -> Vec<u8> {
    let raw = ssid.as_bytes();
    let n = raw.len().min(32);
    let mut p = Vec::with_capacity(4 + n);
    p.push(flags);
    p.push(signal);
    p.push(secured as u8);
    p.push(n as u8);
    p.extend_from_slice(&raw[..n]);
    p
}

fn text(value: &[u8]) -> String {
    String::from_utf8_lossy(value)
        .trim_end_matches('\0')
        .to_string()
}

/// Push a large JSON blob as a sequence of notifications.
/// Frame: `[flags][payload...]`, flags bit0 = last chunk.
/// A single ATT notification cannot exceed MTU-3, and Read Blob turns out not
/// to be reliable across Web Bluetooth implementations, so we stream instead.
async fn emit_chunked(ctx: Arc<Ctx>, idx: usize, body: Vec<u8>) {
    const CHUNK: usize = 180;
    if body.is_empty() {
        ctx.emit_value(idx, vec![1]).await;
        return;
    }
    let total = body.len();
    let mut off = 0;
    while off < total {
        let end = (off + CHUNK).min(total);
        let last = end == total;
        let mut frame = Vec::with_capacity(1 + end - off);
        frame.push(if last { 1u8 } else { 0u8 });
        frame.extend_from_slice(&body[off..end]);
        ctx.emit_value(idx, frame).await;
        off = end;
        if !last {
            // BlueZ paces notifications on the connection interval anyway;
            // a longer sleep here only makes the transfer slower.
            tokio::task::yield_now().await;
        }
    }
}

// ---------------------------------------------------------------- service

pub struct ServiceIface {
    pub chars: Vec<OwnedObjectPath>,
}

#[interface(name = "org.bluez.GattService1")]
impl ServiceIface {
    #[zbus(property, name = "UUID")]
    fn uuid(&self) -> String {
        SVC_UUID.to_string()
    }

    #[zbus(property)]
    fn primary(&self) -> bool {
        true
    }

    #[zbus(property)]
    fn characteristics(&self) -> Vec<OwnedObjectPath> {
        self.chars.clone()
    }

    #[zbus(property)]
    fn includes(&self) -> Vec<OwnedObjectPath> {
        Vec::new()
    }

    #[zbus(property)]
    fn device(&self) -> OwnedObjectPath {
        OwnedObjectPath::try_from("/").unwrap()
    }
}

// ---------------------------------------------------------------- characteristic

pub struct CharIface {
    pub ctx: Arc<Ctx>,
    pub idx: usize,
}

#[interface(name = "org.bluez.GattCharacteristic1")]
impl CharIface {
    #[zbus(property, name = "UUID")]
    fn uuid(&self) -> String {
        UUIDS[self.idx].to_string()
    }

    #[zbus(property)]
    fn service(&self) -> OwnedObjectPath {
        self.ctx.paths.service.clone()
    }

    #[zbus(property)]
    fn flags(&self) -> Vec<String> {
        char_flags(self.idx)
    }

    #[zbus(property)]
    fn notifying(&self) -> bool {
        self.ctx.notify.get(self.idx)
    }

    #[zbus(property)]
    fn descriptors(&self) -> Vec<OwnedObjectPath> {
        Vec::new()
    }

    async fn read_value(&self, _options: HashMap<String, OwnedValue>) -> fdo::Result<Vec<u8>> {
        let bytes = match self.idx {
            IDX_STATUS => {
                let (code, msg) = {
                    let s = self.ctx.status.lock().unwrap();
                    (s.0, s.1.clone())
                };
                let mut p = vec![code, 0u8];
                let raw = msg.as_bytes();
                let n = raw.len().min(200);
                p.extend_from_slice(&raw[..n]);
                p
            }
            IDX_INFO => b"410 provisioning".to_vec(),
            IDX_SCAN_RESULTS | IDX_KNOWN => vec![1, 0, 0, 0],
            IDX_WIFI_STATUS => self.ctx.wifi.lock().unwrap().encode(),
            IDX_TERM_OUT => vec![0],
            IDX_HOT_CONFIG => hotspot_encode(),
            IDX_SYSINFO => {
                self.ensure_auth()?;
                sysinfo::sysinfo_json().await.into_bytes()
            }
            IDX_SERVICES => {
                self.ensure_auth()?;
                // Read returns the compact (running + boot-enabled) list; the
                // full one is streamed by writing a non-zero byte.
                sysinfo::services_json(false).await.into_bytes()
            }
            IDX_USB => {
                self.ensure_auth()?;
                crate::usb::status_json().into_bytes()
            }
            _ => return Err(fdo::Error::NotSupported("write-only".into())),
        };
        Ok(bytes)
    }

    async fn write_value(
        &self,
        value: Vec<u8>,
        _options: HashMap<String, OwnedValue>,
    ) -> fdo::Result<()> {
        match self.idx {
            IDX_AUTH => {
                let pass = text(&value);
                let result = {
                    let mut s = self.ctx.session.lock().unwrap();
                    s.authenticate(&pass, &self.ctx.pass)
                };
                match result {
                    AuthResult::Ok => self.ctx.emit_status(STATUS_AUTH_OK, "auth ok").await,
                    AuthResult::Locked => {
                        self.ctx.emit_status(STATUS_RATE_LIMITED, "rate limited").await
                    }
                    AuthResult::Bad => self.ctx.emit_status(STATUS_AUTH_FAILED, "auth failed").await,
                }
                Ok(())
            }
            IDX_SSID => {
                self.ensure_auth()?;
                let v = text(&value);
                if v.len() > 32 {
                    return Err(fdo::Error::InvalidArgs("ssid too long".into()));
                }
                *self.ctx.ssid.lock().unwrap() = v;
                Ok(())
            }
            IDX_PSK => {
                self.ensure_auth()?;
                let v = text(&value);
                if v.len() > 63 {
                    return Err(fdo::Error::InvalidArgs("psk too long".into()));
                }
                *self.ctx.psk.lock().unwrap() = v;
                Ok(())
            }
            IDX_APPLY => {
                self.ensure_auth()?;
                self.ctx.emit_status(STATUS_APPLYING, "applying").await;
                let ctx = self.ctx.clone();
                tokio::spawn(async move { apply_task(ctx).await });
                Ok(())
            }
            IDX_SCAN => {
                self.ensure_auth()?;
                if self.ctx.scan_busy.swap(true, Ordering::SeqCst) {
                    return Ok(());
                }
                let ctx = self.ctx.clone();
                tokio::spawn(async move {
                    match wifi::scan().await {
                        Ok(items) => {
                            log::info!("scan: {} networks", items.len());
                            for (ssid, signal, secured) in items {
                                ctx.emit_scan_item(0, signal, secured, &ssid).await;
                            }
                            ctx.emit_scan_item(0x01, 0, false, "").await;
                        }
                        Err(e) => {
                            log::warn!("scan failed: {e}");
                            ctx.emit_scan_item(0x03, 0, false, "").await;
                        }
                    }
                    ctx.scan_busy.store(false, Ordering::SeqCst);
                });
                Ok(())
            }
            IDX_FORGET => {
                self.ensure_auth()?;
                let ssid = text(&value);
                let active = wifi::forget_active(&ssid).await;
                let _ = known_forget(&ssid);
                self.ctx
                    .emit_status(
                        STATUS_FORGOTTEN,
                        if active { "forgotten+disconnected" } else { "forgotten" },
                    )
                    .await;
                if self.ctx.notify.known.load(Ordering::Relaxed) {
                    stream_known(&self.ctx).await;
                }
                if active {
                    wifi::poll_and_emit(&self.ctx).await;
                }
                Ok(())
            }
            IDX_TERM_IN => {
                self.ensure_auth()?;
                if !self.ctx.term.running() {
                    self.ctx.term.start(self.ctx.clone());
                }
                self.ctx.term.write(&value);
                Ok(())
            }
            IDX_TERM_CTRL => {
                self.ensure_auth()?;
                if !self.ctx.term.running() {
                    self.ctx.term.start(self.ctx.clone());
                }
                match value.first().copied() {
                    Some(1) => {
                        let rows = value.get(1).copied().unwrap_or(24) as u16;
                        let cols = value.get(2).copied().unwrap_or(80) as u16;
                        self.ctx.term.resize(rows, cols);
                    }
                    Some(2) => {
                        self.ctx.emit_value(IDX_TERM_OUT, vec![0]).await;
                    }
                    _ => {}
                }
                Ok(())
            }
            IDX_HOT_SSID | IDX_HOT_PSK => {
                self.ensure_auth()?;
                let v = text(&value);
                if self.idx == IDX_HOT_SSID {
                    if v.len() > 32 {
                        return Err(fdo::Error::InvalidArgs("ssid too long".into()));
                    }
                    *self.ctx.hot_ssid.lock().unwrap() = v;
                } else {
                    if !v.is_empty() && !(8..=63).contains(&v.len()) {
                        return Err(fdo::Error::InvalidArgs("psk must be 8-63 or empty".into()));
                    }
                    *self.ctx.hot_psk.lock().unwrap() = v;
                }
                Ok(())
            }
            IDX_HOT_ENABLE => {
                self.ensure_auth()?;
                self.ctx.emit_status(STATUS_APPLYING, "starting hotspot").await;
                let ctx = self.ctx.clone();
                tokio::spawn(async move {
                    let ssid = ctx.hot_ssid.lock().unwrap().clone();
                    let psk = ctx.hot_psk.lock().unwrap().clone();
                    if ssid.is_empty() {
                        ctx.emit_status(STATUS_HOTSPOT_FAILED, "missing ssid").await;
                        return;
                    }
                    match wifi::start_hotspot(&ssid, &psk).await {
                        Ok(()) => {
                            hotspot_save(&ssid, &psk);
                            ctx.emit_status(STATUS_HOTSPOT_ACTIVE, "hotspot up").await;
                        }
                        Err(e) => {
                            log::warn!("hotspot failed: {e}");
                            ctx.emit_status(STATUS_HOTSPOT_FAILED, "hotspot failed").await;
                        }
                    }
                    wifi::poll_and_emit(&ctx).await;
                });
                Ok(())
            }
            IDX_HOT_AUTOSTART => {
                self.ensure_auth()?;
                hotspot_set_autostart(value.first().copied().unwrap_or(0) != 0);
                Ok(())
            }
            IDX_DISCONNECT => {
                self.ensure_auth()?;
                self.ctx.emit_status(STATUS_APPLYING, "disconnecting").await;
                let ctx = self.ctx.clone();
                tokio::spawn(async move {
                    match wifi::disconnect().await {
                        Ok(()) => ctx.emit_status(STATUS_WIFI_DISCONNECTED, "disconnected").await,
                        Err(e) => {
                            log::warn!("disconnect failed: {e}");
                            ctx.emit_status(STATUS_WIFI_FAILED, &e).await
                        }
                    }
                    wifi::poll_and_emit(&ctx).await;
                });
                Ok(())
            }
            IDX_SVC_CTRL => {
                self.ensure_auth()?;
                let action = *value
                    .first()
                    .ok_or_else(|| fdo::Error::InvalidArgs("empty service command".into()))?;
                let unit = text(&value[1..]);
                let ctx = self.ctx.clone();
                tokio::spawn(async move {
                    match sysinfo::control(action, &unit).await {
                        Ok(msg) => ctx.emit_status(STATUS_SERVICE_OK, &msg).await,
                        Err(e) => {
                            log::warn!("service control failed: {e}");
                            ctx.emit_status(STATUS_SERVICE_FAILED, &e).await
                        }
                    }
                    // The unit list is a few KB, far past one notification: the
                    // client re-reads it instead of us pushing it.
                });
                Ok(())
            }
            IDX_USB_CTRL => {
                self.ensure_auth()?;
                let mode = *value
                    .first()
                    .ok_or_else(|| fdo::Error::InvalidArgs("empty usb mode".into()))?;
                let ctx = self.ctx.clone();
                ctx.emit_status(STATUS_APPLYING, "switching usb mode").await;
                tokio::spawn(async move {
                    let result = tokio::task::spawn_blocking(move || crate::usb::apply(mode))
                        .await
                        .unwrap_or_else(|e| Err(format!("usb task failed: {e}")));
                    match result {
                        Ok(msg) => {
                            log::info!("usb: {msg}");
                            ctx.emit_status(STATUS_USB_OK, &msg).await;
                        }
                        Err(e) => {
                            log::warn!("usb switch failed: {e}");
                            ctx.emit_status(STATUS_USB_FAILED, &e).await;
                        }
                    }
                    // give NetworkManager a moment, then push the new state
                    tokio::time::sleep(std::time::Duration::from_millis(1500)).await;
                    let json = crate::usb::status_json().into_bytes();
                    ctx.emit_value(IDX_USB, json).await;
                });
                Ok(())
            }
            IDX_SERVICES => {
                // Writing a non-zero byte asks for the *full* unit list; the
                // notify stream is then re-sent with every unit.
                self.ensure_auth()?;
                let all = value.first().copied().unwrap_or(0) != 0;
                let ctx = self.ctx.clone();
                tokio::spawn(async move {
                    let json = sysinfo::services_json(all).await.into_bytes();
                    emit_chunked(ctx, IDX_SERVICES, json).await;
                });
                Ok(())
            }
            _ => Err(fdo::Error::NotSupported("read-only".into())),
        }
    }

    async fn start_notify(&self) -> fdo::Result<()> {
        self.ctx.notify.set(self.idx, true);
        match self.idx {
            IDX_STATUS => {
                let ctx = self.ctx.clone();
                // Emit AFTER the StartNotify reply: BlueZ only subscribes to
                // our PropertiesChanged once the method returns, so inline
                // emissions inside the handler are lost.
                tokio::spawn(async move {
                    let (code, msg) = {
                        let s = ctx.status.lock().unwrap();
                        (s.0, s.1.clone())
                    };
                    let mut p = vec![code, 0u8];
                    p.extend_from_slice(msg.as_bytes());
                    ctx.emit_value(IDX_STATUS, p).await;
                });
            }
            IDX_WIFI_STATUS => {
                let ctx = self.ctx.clone();
                tokio::spawn(async move {
                    ctx.emit_wifi_status().await;
                    wifi::poll_and_emit(&ctx).await;
                });
            }
            IDX_KNOWN => {
                let ctx = self.ctx.clone();
                tokio::spawn(async move { stream_known(&ctx).await });
            }
            IDX_TERM_OUT => {
                // StartNotify returns before BlueZ has actually subscribed to our
                // PropertiesChanged, so anything the PTY prints in between is lost
                // (that is why the first prompt used to vanish). Give BlueZ a
                // moment, then spawn bash so its prompt lands on a live link.
                if !self.ctx.term.running() {
                    let ctx = self.ctx.clone();
                    tokio::spawn(async move {
                        tokio::time::sleep(std::time::Duration::from_millis(300)).await;
                        if !ctx.term.running() {
                            ctx.term.start(ctx.clone());
                        }
                    });
                }
            }
            IDX_SYSINFO => {
                let ctx = self.ctx.clone();
                tokio::spawn(async move {
                    tokio::time::sleep(std::time::Duration::from_millis(200)).await;
                    let json = sysinfo::sysinfo_json().await.into_bytes();
                    emit_chunked(ctx, IDX_SYSINFO, json).await;
                });
            }
            IDX_SERVICES => {
                let ctx = self.ctx.clone();
                tokio::spawn(async move {
                    tokio::time::sleep(std::time::Duration::from_millis(200)).await;
                    let json = sysinfo::services_json(false).await.into_bytes();
                    emit_chunked(ctx, IDX_SERVICES, json).await;
                });
            }
            IDX_USB => {
                let ctx = self.ctx.clone();
                tokio::spawn(async move {
                    tokio::time::sleep(std::time::Duration::from_millis(200)).await;
                    let json = crate::usb::status_json().into_bytes();
                    emit_chunked(ctx, IDX_USB, json).await;
                });
            }
            _ => {}
        }
        Ok(())
    }

    async fn stop_notify(&self) -> fdo::Result<()> {
        self.ctx.notify.set(self.idx, false);
        Ok(())
    }
}

impl CharIface {
    fn ensure_auth(&self) -> fdo::Result<()> {
        if !self.ctx.is_authed() {
            return Err(fdo::Error::Failed("not authenticated".into()));
        }
        self.ctx.touch();
        Ok(())
    }
}

async fn apply_task(ctx: Arc<Ctx>) {
    let (ssid, mut psk) = {
        let s = ctx.ssid.lock().unwrap().clone();
        let p = ctx.psk.lock().unwrap().clone();
        (s, p)
    };
    if psk.is_empty() {
        if let Some(saved) = known_psk(&ssid) {
            psk = saved;
        }
    }
    if ssid.is_empty() || psk.is_empty() {
        ctx.emit_status(STATUS_WIFI_FAILED, "missing ssid/psk").await;
        return;
    }
    match wifi::apply(&ssid, &psk).await {
        Ok(()) => {
            let _ = known_store(&ssid, &psk);
            ctx.emit_status(STATUS_WIFI_CONNECTED, "ok").await;
        }
        Err(e) => {
            log::warn!("apply failed: {e}");
            ctx.emit_status(STATUS_WIFI_FAILED, &e).await;
        }
    }
    wifi::poll_and_emit(&ctx).await;
}

async fn stream_known(ctx: &Arc<Ctx>) {
    for ssid in known_list() {
        ctx.emit_value(IDX_KNOWN, packet(0, 0, false, &ssid)).await;
    }
    ctx.emit_value(IDX_KNOWN, vec![1, 0, 0, 0]).await;
}

// ---------------------------------------------------------------- advertisement

pub struct AdvIface;

#[interface(name = "org.bluez.LEAdvertisement1")]
impl AdvIface {
    async fn release(&self) {
        log::info!("advertisement released by BlueZ");
    }

    #[zbus(property, name = "Type")]
    fn adv_type(&self) -> String {
        "peripheral".into()
    }

    #[zbus(property, name = "ServiceUUIDs")]
    fn service_uuids(&self) -> Vec<String> {
        vec![SVC_UUID.to_string()]
    }

    #[zbus(property, name = "LocalName")]
    fn local_name(&self) -> String {
        ADVERTISED_NAME.to_string()
    }

    #[zbus(property)]
    fn discoverable(&self) -> bool {
        true
    }

    #[zbus(property)]
    fn includes(&self) -> Vec<String> {
        vec!["tx-power".into()]
    }
}

// ---------------------------------------------------------------- agent

pub struct AgentIface;

#[interface(name = "org.bluez.Agent1")]
impl AgentIface {
    async fn release(&self) {}

    async fn request_pin_code(&self, _device: OwnedObjectPath) -> fdo::Result<String> {
        Ok("000000".into())
    }

    async fn display_pin_code(&self, _device: OwnedObjectPath, _pincode: String) {}

    async fn request_passkey(&self, _device: OwnedObjectPath) -> fdo::Result<u32> {
        Ok(0)
    }

    async fn display_passkey(&self, _device: OwnedObjectPath, _passkey: u32, _entered: u16) {}

    async fn request_confirmation(&self, _device: OwnedObjectPath, _passkey: u32) {}

    async fn request_authorization(&self, _device: OwnedObjectPath) {}

    async fn authorize_service(&self, _device: OwnedObjectPath, _uuid: String) {}

    async fn cancel(&self) {}
}

// ---------------------------------------------------------------- object manager

pub struct ObjectManagerIface {
    pub entries: Vec<(OwnedObjectPath, HashMap<String, HashMap<String, OwnedValue>>)>,
}

#[interface(name = "org.freedesktop.DBus.ObjectManager")]
impl ObjectManagerIface {
    fn get_managed_objects(
        &self,
    ) -> HashMap<OwnedObjectPath, HashMap<String, HashMap<String, OwnedValue>>> {
        self.entries.iter().cloned().collect()
    }
}

pub fn build_objects(
    paths: &Paths,
) -> Vec<(OwnedObjectPath, HashMap<String, HashMap<String, OwnedValue>>)> {
    let mut out = Vec::new();

    // Matches the C implementation's GetManagedObjects payload: service UUID +
    // Primary, characteristic UUID/Service/Flags(+Notifying)/Descriptors, and
    // the advertisement object.
    let mut svc = HashMap::new();
    svc.insert("UUID".to_string(), ov(Value::from(SVC_UUID.to_string())));
    svc.insert("Primary".to_string(), ov(Value::from(true)));
    let mut svc_ifaces = HashMap::new();
    svc_ifaces.insert("org.bluez.GattService1".to_string(), svc);
    out.push((paths.service.clone(), svc_ifaces));

    for (idx, path) in paths.chars.iter().enumerate() {
        let mut props = HashMap::new();
        props.insert("UUID".to_string(), ov(Value::from(UUIDS[idx].to_string())));
        props.insert(
            "Service".to_string(),
            ov(Value::from(paths.service.clone())),
        );
        props.insert("Flags".to_string(), ov(Value::from(char_flags(idx))));
        if char_flags(idx).contains(&"notify".to_string()) {
            props.insert("Notifying".to_string(), ov(Value::from(false)));
        }
        props.insert(
            "Descriptors".to_string(),
            ov(Value::from(Vec::<OwnedObjectPath>::new())),
        );
        let mut ifaces = HashMap::new();
        ifaces.insert("org.bluez.GattCharacteristic1".to_string(), props);
        out.push((path.clone(), ifaces));
    }

    let mut adv = HashMap::new();
    adv.insert("Type".to_string(), ov(Value::from("peripheral".to_string())));
    adv.insert(
        "ServiceUUIDs".to_string(),
        ov(Value::from(vec![SVC_UUID.to_string()])),
    );
    adv.insert("LocalName".to_string(), ov(Value::from(ADVERTISED_NAME.to_string())));
    adv.insert("Discoverable".to_string(), ov(Value::from(true)));
    adv.insert(
        "Includes".to_string(),
        ov(Value::from(vec!["tx-power".to_string()])),
    );
    let mut adv_ifaces = HashMap::new();
    adv_ifaces.insert("org.bluez.LEAdvertisement1".to_string(), adv);
    out.push((paths.adv.clone(), adv_ifaces));

    out
}
