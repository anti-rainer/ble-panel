//! Shared protocol constants, app state, session/auth, and small persistent stores.

use std::collections::HashMap;
use std::fs;
use std::io;
use std::os::unix::fs::PermissionsExt;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::{Duration, Instant};

use zvariant::OwnedObjectPath;
use zbus::Connection;
use zvariant::{OwnedValue, Value};

// ---------------------------------------------------------------- protocol

pub const SVC_UUID: &str = "c0de2000-0000-1000-8000-00805f9b34fb";

pub const UUIDS: [&str; 25] = [
    "c0de2001-0000-1000-8000-00805f9b34fb", // auth
    "c0de2002-0000-1000-8000-00805f9b34fb", // ssid
    "c0de2003-0000-1000-8000-00805f9b34fb", // psk
    "c0de2004-0000-1000-8000-00805f9b34fb", // scan
    "c0de2005-0000-1000-8000-00805f9b34fb", // scan results
    "c0de2006-0000-1000-8000-00805f9b34fb", // apply
    "c0de2007-0000-1000-8000-00805f9b34fb", // status
    "c0de2008-0000-1000-8000-00805f9b34fb", // device info
    "c0de2009-0000-1000-8000-00805f9b34fb", // wifi status
    "c0de200a-0000-1000-8000-00805f9b34fb", // known networks
    "c0de200b-0000-1000-8000-00805f9b34fb", // forget
    "c0de200c-0000-1000-8000-00805f9b34fb", // term stdin
    "c0de200d-0000-1000-8000-00805f9b34fb", // term stdout
    "c0de200e-0000-1000-8000-00805f9b34fb", // term ctrl
    "c0de200f-0000-1000-8000-00805f9b34fb", // hotspot ssid
    "c0de2010-0000-1000-8000-00805f9b34fb", // hotspot psk
    "c0de2011-0000-1000-8000-00805f9b34fb", // hotspot enable
    "c0de2012-0000-1000-8000-00805f9b34fb", // hotspot autostart
    "c0de2013-0000-1000-8000-00805f9b34fb", // wifi disconnect
    "c0de2014-0000-1000-8000-00805f9b34fb", // hotspot config
    "c0de2015-0000-1000-8000-00805f9b34fb", // sysinfo (JSON)
    "c0de2016-0000-1000-8000-00805f9b34fb", // services (JSON)
    "c0de2017-0000-1000-8000-00805f9b34fb", // service control (write)
    "c0de2018-0000-1000-8000-00805f9b34fb", // usb status (JSON)
    "c0de2019-0000-1000-8000-00805f9b34fb", // usb mode control (write)
];

pub const IDX_AUTH: usize = 0;
pub const IDX_SSID: usize = 1;
pub const IDX_PSK: usize = 2;
pub const IDX_SCAN: usize = 3;
pub const IDX_SCAN_RESULTS: usize = 4;
pub const IDX_APPLY: usize = 5;
pub const IDX_STATUS: usize = 6;
pub const IDX_INFO: usize = 7;
pub const IDX_WIFI_STATUS: usize = 8;
pub const IDX_KNOWN: usize = 9;
pub const IDX_FORGET: usize = 10;
pub const IDX_TERM_IN: usize = 11;
pub const IDX_TERM_OUT: usize = 12;
pub const IDX_TERM_CTRL: usize = 13;
pub const IDX_HOT_SSID: usize = 14;
pub const IDX_HOT_PSK: usize = 15;
pub const IDX_HOT_ENABLE: usize = 16;
pub const IDX_HOT_AUTOSTART: usize = 17;
pub const IDX_DISCONNECT: usize = 18;
pub const IDX_HOT_CONFIG: usize = 19;
pub const IDX_SYSINFO: usize = 20;
pub const IDX_SERVICES: usize = 21;
pub const IDX_SVC_CTRL: usize = 22;
pub const IDX_USB: usize = 23;
pub const IDX_USB_CTRL: usize = 24;
pub const NUM_CHARS: usize = 25;

pub fn char_flags(idx: usize) -> Vec<String> {
    let f: &[&str] = match idx {
        IDX_AUTH | IDX_SSID | IDX_PSK | IDX_SCAN | IDX_APPLY | IDX_FORGET | IDX_TERM_IN
        | IDX_TERM_CTRL | IDX_HOT_SSID | IDX_HOT_PSK | IDX_HOT_ENABLE | IDX_HOT_AUTOSTART
        | IDX_DISCONNECT | IDX_SVC_CTRL | IDX_USB_CTRL => &["write"],
        IDX_STATUS | IDX_SCAN_RESULTS | IDX_WIFI_STATUS | IDX_KNOWN | IDX_TERM_OUT
        | IDX_SYSINFO | IDX_USB => &["read", "notify"],
        IDX_SERVICES => &["read", "notify", "write"],
        IDX_INFO => &["read"],
        IDX_HOT_CONFIG => &["read"],
        _ => &[],
    };
    f.iter().map(|s| s.to_string()).collect()
}

// status codes
pub const STATUS_IDLE: u8 = 0;
pub const STATUS_AUTH_OK: u8 = 1;
pub const STATUS_APPLYING: u8 = 2;
pub const STATUS_WIFI_CONNECTED: u8 = 3;
pub const STATUS_WIFI_FAILED: u8 = 4;
pub const STATUS_AUTH_FAILED: u8 = 6;
pub const STATUS_RATE_LIMITED: u8 = 7;
pub const STATUS_FORGOTTEN: u8 = 8;
pub const STATUS_HOTSPOT_ACTIVE: u8 = 9;
pub const STATUS_WIFI_DISCONNECTED: u8 = 10;
pub const STATUS_HOTSPOT_FAILED: u8 = 11;
pub const STATUS_SERVICE_OK: u8 = 12;
pub const STATUS_SERVICE_FAILED: u8 = 13;
pub const STATUS_USB_OK: u8 = 14;
pub const STATUS_USB_FAILED: u8 = 15;

pub const ADVERTISED_NAME: &str = "4G-wifi";
pub const NM_PROFILE: &str = "btprov";
pub const HOTSPOT_PROFILE: &str = "bthot";

pub const CONFIG_DIR: &str = "/etc/bt-provision";
pub const KNOWN_SSID_FILE: &str = "/etc/bt-provision/known_networks";
pub const KNOWN_PSK_FILE: &str = "/etc/bt-provision/known_psks";
pub const HOTSPOT_FILE: &str = "/etc/bt-provision/hotspot.env";

const AUTH_FAIL_LIMIT: usize = 5;
const AUTH_FAIL_WINDOW: Duration = Duration::from_secs(60);
const AUTH_LOCK: Duration = Duration::from_secs(60);
const AUTH_IDLE: Duration = Duration::from_secs(300);

// ---------------------------------------------------------------- paths

pub struct Paths {
    pub root: OwnedObjectPath,
    pub service: OwnedObjectPath,
    pub chars: Vec<OwnedObjectPath>,
    pub adv: OwnedObjectPath,
}

impl Paths {
    pub fn new() -> Self {
        let p = |s: &str| OwnedObjectPath::try_from(s).expect("valid object path");
        let mut chars = Vec::with_capacity(NUM_CHARS);
        for i in 0..NUM_CHARS {
            chars.push(p(&format!("/org/btprov/service0/char{i}")));
        }
        Self {
            root: p("/org/btprov"),
            service: p("/org/btprov/service0"),
            chars,
            adv: p("/org/btprov/adv0"),
        }
    }
}

// ---------------------------------------------------------------- wifi cache

#[derive(Clone, Debug, Default)]
pub struct WifiStatus {
    pub connected: bool,
    pub ssid: String,
    pub ip: String,
    pub hotspot: bool,
}

impl WifiStatus {
    pub fn encode(&self) -> Vec<u8> {
        let s = self.ssid.as_bytes();
        let i = self.ip.as_bytes();
        let mut out = Vec::with_capacity(3 + s.len() + i.len());
        out.push(self.connected as u8);
        out.push(s.len().min(32) as u8);
        out.extend_from_slice(&s[..s.len().min(32)]);
        out.push(i.len().min(47) as u8);
        out.extend_from_slice(&i[..i.len().min(47)]);
        out.push(self.hotspot as u8);
        out
    }
}

// ---------------------------------------------------------------- notify flags

#[derive(Default)]
pub struct NotifyFlags {
    pub status: AtomicBool,
    pub scan: AtomicBool,
    pub wifi: AtomicBool,
    pub known: AtomicBool,
    pub term: AtomicBool,
    pub sysinfo: AtomicBool,
    pub services: AtomicBool,
    pub usb: AtomicBool,
}

impl NotifyFlags {
    pub fn get(&self, idx: usize) -> bool {
        match idx {
            IDX_STATUS => self.status.load(Ordering::Relaxed),
            IDX_SCAN_RESULTS => self.scan.load(Ordering::Relaxed),
            IDX_WIFI_STATUS => self.wifi.load(Ordering::Relaxed),
            IDX_KNOWN => self.known.load(Ordering::Relaxed),
            IDX_TERM_OUT => self.term.load(Ordering::Relaxed),
            IDX_SYSINFO => self.sysinfo.load(Ordering::Relaxed),
            IDX_SERVICES => self.services.load(Ordering::Relaxed),
            IDX_USB => self.usb.load(Ordering::Relaxed),
            _ => false,
        }
    }

    pub fn set(&self, idx: usize, on: bool) {
        let a = match idx {
            IDX_STATUS => &self.status,
            IDX_SCAN_RESULTS => &self.scan,
            IDX_WIFI_STATUS => &self.wifi,
            IDX_KNOWN => &self.known,
            IDX_TERM_OUT => &self.term,
            IDX_SYSINFO => &self.sysinfo,
            IDX_SERVICES => &self.services,
            IDX_USB => &self.usb,
            _ => return,
        };
        a.store(on, Ordering::Relaxed);
    }
}

// ---------------------------------------------------------------- session

pub enum AuthResult {
    Ok,
    Bad,
    Locked,
}

pub struct Session {
    authed: bool,
    expires: Option<Instant>,
    fails: Vec<Instant>,
    locked_until: Option<Instant>,
}

impl Default for Session {
    fn default() -> Self {
        Self { authed: false, expires: None, fails: Vec::new(), locked_until: None }
    }
}

impl Session {
    pub fn locked(&mut self) -> bool {
        if let Some(t) = self.locked_until {
            if Instant::now() < t {
                return true;
            }
            self.locked_until = None;
        }
        false
    }

    pub fn authenticate(&mut self, given: &str, expected: &str) -> AuthResult {
        if self.locked() {
            return AuthResult::Locked;
        }
        let now = Instant::now();
        if ct_eq(given.as_bytes(), expected.as_bytes()) {
            self.authed = true;
            self.expires = Some(now + AUTH_IDLE);
            self.fails.clear();
            AuthResult::Ok
        } else {
            self.fails.retain(|t| now.duration_since(*t) < AUTH_FAIL_WINDOW);
            if self.fails.len() < AUTH_FAIL_LIMIT {
                self.fails.push(now);
            } else {
                self.locked_until = Some(now + AUTH_LOCK);
                self.fails.clear();
            }
            AuthResult::Bad
        }
    }

    pub fn is_authed(&mut self) -> bool {
        if !self.authed {
            return false;
        }
        let now = Instant::now();
        match self.expires {
            Some(t) if now <= t => {
                self.expires = Some(now + AUTH_IDLE);
                true
            }
            _ => {
                self.authed = false;
                self.expires = None;
                false
            }
        }
    }

    pub fn touch(&mut self) {
        if self.authed {
            self.expires = Some(Instant::now() + AUTH_IDLE);
        }
    }
}

fn ct_eq(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut r = 0u8;
    for (x, y) in a.iter().zip(b) {
        r |= x ^ y;
    }
    r == 0
}

// ---------------------------------------------------------------- app context

#[allow(dead_code)]
pub struct Ctx {
    pub conn: Connection,
    pub adapter: OwnedObjectPath,
    pub paths: Paths,
    pub notify: NotifyFlags,
    pub status: Mutex<(u8, String)>,
    pub wifi: Mutex<WifiStatus>,
    pub ssid: Mutex<String>,
    pub psk: Mutex<String>,
    pub hot_ssid: Mutex<String>,
    pub hot_psk: Mutex<String>,
    pub session: Mutex<Session>,
    pub pass: String,
    pub scan_busy: AtomicBool,
    pub term: crate::term::Terminal,
}

impl Ctx {
    pub async fn emit_value(&self, idx: usize, bytes: Vec<u8>) {
        if !self.notify.get(idx) {
            return;
        }
        let value = match OwnedValue::try_from(Value::from(bytes)) {
            Ok(v) => v,
            Err(_) => return,
        };
        let mut changed: HashMap<String, OwnedValue> = HashMap::new();
        changed.insert("Value".to_string(), value);
        let body = ("org.bluez.GattCharacteristic1", changed, Vec::<String>::new());
        if let Err(e) = self
            .conn
            .emit_signal(
                None::<&str>,
                self.paths.chars[idx].as_ref(),
                "org.freedesktop.DBus.Properties",
                "PropertiesChanged",
                &body,
            )
            .await
        {
            log::warn!("emit PropertiesChanged failed: {e}");
        }
    }

    pub async fn emit_status(&self, code: u8, msg: &str) {
        {
            let mut s = self.status.lock().unwrap();
            *s = (code, msg.to_string());
        }
        let mut payload = vec![code, 0u8];
        // Status payload is [code][0][message]; keep it inside one notification.
        let raw = msg.as_bytes();
        let n = raw.len().min(200);
        payload.extend_from_slice(&raw[..n]);
        self.emit_value(IDX_STATUS, payload).await;
    }

    pub async fn emit_wifi_status(&self) {
        let w = self.wifi.lock().unwrap().clone();
        self.emit_value(IDX_WIFI_STATUS, w.encode()).await;
    }

    /// payload: [flags][signal][secured][len][ssid]
    pub async fn emit_scan_item(&self, flags: u8, signal: u8, secured: bool, ssid: &str) {
        let raw = ssid.as_bytes();
        let n = raw.len().min(32);
        let mut p = Vec::with_capacity(4 + n);
        p.push(flags);
        p.push(signal);
        p.push(secured as u8);
        p.push(n as u8);
        p.extend_from_slice(&raw[..n]);
        log::debug!("scan notify flags={flags:#x} ssid={ssid:?} signal={signal}");
        self.emit_value(IDX_SCAN_RESULTS, p).await;
    }

    pub fn is_authed(&self) -> bool {
        self.session.lock().unwrap().is_authed()
    }

    pub fn touch(&self) {
        self.session.lock().unwrap().touch();
    }
}

// ---------------------------------------------------------------- known networks

fn ensure_dir() {
    let _ = fs::create_dir_all(CONFIG_DIR);
    let _ = fs::set_permissions(CONFIG_DIR, fs::Permissions::from_mode(0o700));
}

pub fn known_store(ssid: &str, psk: &str) -> io::Result<()> {
    if ssid.is_empty() {
        return Ok(());
    }
    ensure_dir();
    let mut list = fs::read_to_string(KNOWN_SSID_FILE).unwrap_or_default();
    if !list.lines().any(|l| l == ssid) {
        list.push_str(ssid);
        list.push('\n');
        fs::write(KNOWN_SSID_FILE, list)?;
    }

    if psk.is_empty() {
        return Ok(());
    }
    let old = fs::read_to_string(KNOWN_PSK_FILE).unwrap_or_default();
    let mut out = String::new();
    let mut found = false;
    for line in old.lines() {
        if line.is_empty() {
            continue;
        }
        match line.split_once('\t') {
            Some((s, _)) if s == ssid => {
                out.push_str(&format!("{ssid}\t{psk}\n"));
                found = true;
            }
            _ => {
                out.push_str(line);
                out.push('\n');
            }
        }
    }
    if !found {
        out.push_str(&format!("{ssid}\t{psk}\n"));
    }
    fs::write(KNOWN_PSK_FILE, out)?;
    let _ = fs::set_permissions(KNOWN_PSK_FILE, fs::Permissions::from_mode(0o600));
    Ok(())
}

pub fn known_psk(ssid: &str) -> Option<String> {
    let raw = fs::read_to_string(KNOWN_PSK_FILE).ok()?;
    for line in raw.lines() {
        if let Some((s, p)) = line.split_once('\t') {
            if s == ssid {
                return Some(p.to_string());
            }
        }
    }
    None
}

pub fn known_list() -> Vec<String> {
    fs::read_to_string(KNOWN_SSID_FILE)
        .map(|raw| raw.lines().filter(|l| !l.is_empty()).map(|s| s.to_string()).collect())
        .unwrap_or_default()
}

pub fn known_forget(ssid: &str) -> io::Result<()> {
    ensure_dir();
    if let Ok(raw) = fs::read_to_string(KNOWN_SSID_FILE) {
        let kept: String = raw
            .lines()
            .filter(|l| *l != ssid && !l.is_empty())
            .map(|l| format!("{l}\n"))
            .collect();
        fs::write(KNOWN_SSID_FILE, kept)?;
    }
    if let Ok(raw) = fs::read_to_string(KNOWN_PSK_FILE) {
        let kept: String = raw
            .lines()
            .filter(|l| !l.is_empty())
            .filter(|l| l.split_once('\t').map(|(s, _)| s != ssid).unwrap_or(true))
            .map(|l| format!("{l}\n"))
            .collect();
        fs::write(KNOWN_PSK_FILE, kept)?;
        let _ = fs::set_permissions(KNOWN_PSK_FILE, fs::Permissions::from_mode(0o600));
    }
    Ok(())
}

// ---------------------------------------------------------------- hotspot env

pub struct HotspotConfig {
    pub autostart: bool,
    pub ssid: String,
    pub psk: String,
}

pub fn hotspot_load() -> HotspotConfig {
    let mut cfg = HotspotConfig { autostart: false, ssid: String::new(), psk: String::new() };
    if let Ok(raw) = fs::read_to_string(HOTSPOT_FILE) {
        for line in raw.lines() {
            if let Some(v) = line.strip_prefix("autostart=") {
                cfg.autostart = v.trim() == "1";
            } else if let Some(v) = line.strip_prefix("ssid=") {
                cfg.ssid = v.to_string();
            } else if let Some(v) = line.strip_prefix("psk=") {
                cfg.psk = v.to_string();
            }
        }
    }
    cfg
}

fn hotspot_write(autostart: bool, ssid: &str, psk: &str) {
    ensure_dir();
    let body = format!("autostart={}\nssid={}\npsk={}\n", autostart as u8, ssid, psk);
    let _ = fs::write(HOTSPOT_FILE, body);
    let _ = fs::set_permissions(HOTSPOT_FILE, fs::Permissions::from_mode(0o600));
}

pub fn hotspot_save(ssid: &str, psk: &str) {
    let prev = hotspot_load();
    hotspot_write(prev.autostart, ssid, psk);
}

pub fn hotspot_set_autostart(on: bool) {
    let cfg = hotspot_load();
    hotspot_write(on, &cfg.ssid, &cfg.psk);
}

pub fn hotspot_encode() -> Vec<u8> {
    let cfg = hotspot_load();
    let s = cfg.ssid.as_bytes();
    let p = cfg.psk.as_bytes();
    let mut out = vec![cfg.autostart as u8, s.len().min(32) as u8];
    out.extend_from_slice(&s[..s.len().min(32)]);
    out.push(p.len().min(63) as u8);
    out.extend_from_slice(&p[..p.len().min(63)]);
    out
}
