//! System information and systemd unit control, rendered as compact JSON.
//!
//! Everything here is read-only except `control()`, which is gated by the BLE
//! session auth in `gatt.rs`. JSON is hand-built with short keys so the payload
//! stays small over BLE, and so we don't need serde.

use std::fs;
use std::time::Duration;

use tokio::process::Command;

const CMD_TIMEOUT: Duration = Duration::from_secs(6);

// ---------------------------------------------------------------- helpers

fn read(path: &str) -> Option<String> {
    fs::read_to_string(path).ok()
}

fn read_trim(path: &str) -> Option<String> {
    read(path).map(|s| s.trim().to_string()).filter(|s| !s.is_empty())
}

fn escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 8);
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out
}

fn jstr(s: &str) -> String {
    format!("\"{}\"", escape(s))
}

async fn run(cmd: &str, args: &[&str]) -> Option<String> {
    let fut = Command::new(cmd).args(args).output();
    match tokio::time::timeout(CMD_TIMEOUT, fut).await {
        Ok(Ok(out)) if out.status.success() => {
            Some(String::from_utf8_lossy(&out.stdout).into_owned())
        }
        Ok(Ok(out)) => {
            log::debug!(
                "{cmd} exited {}: {}",
                out.status,
                String::from_utf8_lossy(&out.stderr)
            );
            None
        }
        Ok(Err(e)) => {
            log::debug!("{cmd} spawn failed: {e}");
            None
        }
        Err(_) => {
            log::warn!("{cmd} timed out");
            None
        }
    }
}

fn meminfo() -> Vec<(String, u64)> {
    let mut out = Vec::new();
    if let Some(raw) = read("/proc/meminfo") {
        for line in raw.lines() {
            if let Some((k, v)) = line.split_once(':') {
                let n = v
                    .trim()
                    .trim_end_matches("kB")
                    .trim()
                    .parse::<u64>()
                    .unwrap_or(0);
                out.push((k.to_string(), n));
            }
        }
    }
    out
}

fn memval(map: &[(String, u64)], key: &str) -> u64 {
    map.iter().find(|(k, _)| k == key).map(|(_, v)| *v).unwrap_or(0)
}

fn os_name() -> String {
    if let Some(raw) = read("/etc/os-release") {
        for line in raw.lines() {
            if let Some(v) = line.strip_prefix("PRETTY_NAME=") {
                return v.trim_matches('"').to_string();
            }
        }
    }
    "Linux".to_string()
}

fn cpu_part() -> String {
    if let Some(raw) = read("/proc/cpuinfo") {
        for line in raw.lines() {
            if let Some((k, v)) = line.split_once(':') {
                if k.trim() == "CPU part" {
                    return v.trim().to_string();
                }
            }
        }
    }
    String::new()
}

fn cpu_cores() -> u32 {
    read("/proc/cpuinfo")
        .map(|raw| raw.lines().filter(|l| l.starts_with("processor")).count() as u32)
        .filter(|n| *n > 0)
        .unwrap_or(1)
}

fn loadavg() -> (String, String, String) {
    let raw = read_trim("/proc/loadavg").unwrap_or_default();
    let mut it = raw.split_whitespace();
    (
        it.next().unwrap_or("0").to_string(),
        it.next().unwrap_or("0").to_string(),
        it.next().unwrap_or("0").to_string(),
    )
}

fn uptime_secs() -> u64 {
    read_trim("/proc/uptime")
        .and_then(|s| {
            s.split_whitespace()
                .next()
                .and_then(|v| v.parse::<f64>().ok())
        })
        .unwrap_or(0.0) as u64
}

fn thermals() -> Vec<(String, i64)> {
    let mut out = Vec::new();
    for i in 0..12 {
        let base = format!("/sys/class/thermal/thermal_zone{i}");
        if !std::path::Path::new(&base).exists() {
            continue;
        }
        let z = read_trim(&format!("{base}/type")).unwrap_or_else(|| format!("zone{i}"));
        let t = read_trim(&format!("{base}/temp"))
            .and_then(|v| v.parse::<i64>().ok())
            .map(|v| v / 1000)
            .unwrap_or(-1);
        if t >= 0 {
            out.push((z, t));
        }
    }
    out
}

/// /proc/device-tree strings are NUL-terminated lists.
fn dt_string(path: &str) -> String {
    read(path)
        .map(|s| s.replace('\0', " ").trim().to_string())
        .unwrap_or_default()
}

/// "Linux version 7.4.0 ... #4 SMP PREEMPT Sat Nov 21 15:41:34 CST 2026"
/// -> "#4 SMP PREEMPT Sat Nov 21 15:41:34 CST 2026"
fn kernel_build() -> String {
    read("/proc/version")
        .and_then(|v| {
            // drop "Linux version <release> "
            let mut parts = v.splitn(3, ' ');
            parts.next();
            parts.next();
            parts.next().map(|s| s.trim().to_string())
        })
        .unwrap_or_default()
}

/// Adapter address via D-Bus; the sysfs node does not exist on this kernel.
async fn bt_address() -> String {
    if let Some(out) = run(
        "busctl",
        &[
            "get-property",
            "org.bluez",
            "/org/bluez/hci0",
            "org.bluez.Adapter1",
            "Address",
        ],
    )
    .await
    {
        // output: s "02:00:05:A2:10:39"
        if let Some(start) = out.find('"') {
            if let Some(end) = out[start + 1..].find('"') {
                return out[start + 1..start + 1 + end].to_string();
            }
        }
    }
    read_trim("/sys/class/bluetooth/hci0/address").unwrap_or_default()
}

// ---------------------------------------------------------------- sysinfo

pub async fn sysinfo_json() -> String {
    let (l1, l5, l15) = loadavg();
    let mem = meminfo();

    let (disk_total, disk_used, disk_avail) = match run("df", &["-k", "/"]).await {
        Some(out) => {
            let line = out.lines().nth(1).unwrap_or("");
            let f: Vec<&str> = line.split_whitespace().collect();
            let p = |i: usize| {
                f.get(i)
                    .and_then(|v| v.parse::<u64>().ok())
                    .unwrap_or(0)
            };
            (p(1), p(2), p(3))
        }
        None => (0, 0, 0),
    };

    let net_raw = run("ip", &["-4", "-br", "addr"]).await.unwrap_or_default();
    let mut net_items = Vec::new();
    for line in net_raw.lines() {
        let f: Vec<&str> = line.split_whitespace().collect();
        if f.len() < 3 || f[0] == "lo" {
            continue;
        }
        let ip = f.iter().skip(2).find(|s| s.contains('/')).copied().unwrap_or("-");
        net_items.push(format!(
            "{{\"n\":{},\"s\":{},\"ip\":{}}}",
            jstr(f[0]),
            jstr(f[1]),
            jstr(ip)
        ));
    }

    let zones = thermals();
    let thermal_items: Vec<String> = zones
        .iter()
        .map(|(z, t)| format!("{{\"z\":{},\"t\":{}}}", jstr(z), t))
        .collect();
    let cpu_temp = zones
        .iter()
        .find(|(z, _)| z.contains("cpu0"))
        .map(|(_, t)| *t)
        .unwrap_or(-1);

    let mut out = String::with_capacity(900);
    out.push('{');
    out.push_str(&format!(
        "\"host\":{},\"model\":{},\"soc\":{},\"os\":{},",
        jstr(&read_trim("/etc/hostname").unwrap_or_else(|| "unknown".into())),
        jstr(&dt_string("/proc/device-tree/model")),
        jstr(&dt_string("/proc/device-tree/compatible")),
        jstr(&os_name())
    ));    out.push_str(&format!(
        "\"kernel\":{},\"build\":{},\"arch\":{},\"uptime\":{},",
        jstr(&read_trim("/proc/sys/kernel/osrelease").unwrap_or_default()),
        jstr(&kernel_build()),
        jstr(std::env::consts::ARCH),
        uptime_secs()
    ));
    out.push_str(&format!(
        "\"cpu\":{{\"n\":{},\"part\":{},\"load\":[{},{},{}],\"temp\":{}}},",
        cpu_cores(),
        jstr(&cpu_part()),
        l1,
        l5,
        l15,
        cpu_temp
    ));
    out.push_str(&format!(
        "\"mem\":{{\"t\":{},\"a\":{},\"f\":{},\"c\":{},\"b\":{}}},",
        memval(&mem, "MemTotal"),
        memval(&mem, "MemAvailable"),
        memval(&mem, "MemFree"),
        memval(&mem, "Cached"),
        memval(&mem, "Buffers")
    ));
    out.push_str(&format!(
        "\"swap\":{{\"t\":{},\"f\":{}}},",
        memval(&mem, "SwapTotal"),
        memval(&mem, "SwapFree")
    ));
    out.push_str(&format!(
        "\"disk\":{{\"t\":{},\"u\":{},\"a\":{}}},",
        disk_total, disk_used, disk_avail
    ));
    out.push_str(&format!("\"thermal\":[{}],", thermal_items.join(",")));
    out.push_str(&format!(
        "\"bt\":{{\"addr\":{}}},",
        jstr(&bt_address().await)
    ));
    out.push_str(&format!(
        "\"mid\":{},",
        jstr(&read_trim("/etc/machine-id").unwrap_or_default())
    ));
    out.push_str(&format!("\"net\":[{}]", net_items.join(",")));
    out.push('}');
    out
}

// ---------------------------------------------------------------- services

/// Whitelisted unit-name shape: blocks argument injection into `systemctl`.
/// Only `.service` units are controllable.
pub fn valid_unit(unit: &str) -> bool {
    if !unit.ends_with(".service") || unit.len() > 96 || unit.starts_with('-') {
        return false;
    }
    unit.chars()
        .all(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | '-' | '_' | '@' | ':'))
}

/// Units the web UI should not offer a stop/disable button for: turning these
/// off either kills our own BLE link or drops the network we are reachable on.
fn protected(unit: &str) -> bool {
    matches!(
        unit,
        "btprovd.service" | "bluetooth.service" | "dbus.service" | "systemd-logind.service"
    )
}

pub async fn services_json(all: bool) -> String {
    let units_raw = run(
        "systemctl",
        &[
            "list-units",
            "--type=service",
            "--all",
            "--no-legend",
            "--plain",
            "--no-pager",
        ],
    )
    .await
    .unwrap_or_default();

    let files_raw = run(
        "systemctl",
        &["list-unit-files", "--type=service", "--no-legend", "--no-pager"],
    )
    .await
    .unwrap_or_default();

    let mut enabled: Vec<(String, String)> = Vec::new();
    for line in files_raw.lines() {
        let f: Vec<&str> = line.split_whitespace().collect();
        if f.len() >= 2 {
            enabled.push((f[0].to_string(), f[1].to_string()));
        }
    }

    let mut items = Vec::new();
    for line in units_raw.lines() {
        let f: Vec<&str> = line.split_whitespace().collect();
        if f.len() < 4 {
            continue;
        }
        let unit = f[0];
        if !valid_unit(unit) || unit == "systemd-journald.service" {
            continue;
        }
        let state = enabled
            .iter()
            .find(|(u, _)| u == unit)
            .map(|(_, s)| s.clone())
            .unwrap_or_else(|| "static".to_string());

        // Default view: only what is running or boot-enabled. The full unit
        // list is ~100 entries / 12 KB, which takes ~4 s over BLE, so the web
        // client asks for it explicitly when the user wants it.
        if !all {
            let active = f[2] == "active";
            let on_boot = state.starts_with("enabled");
            if !active && !on_boot {
                continue;
            }
        }

        let desc: String = f[4..].join(" ");
        let desc = if desc.chars().count() > 40 {
            let t: String = desc.chars().take(38).collect();
            format!("{t}…")
        } else {
            desc
        };
        items.push(format!(
            "{{\"n\":{},\"a\":{},\"s\":{},\"e\":{},\"d\":{},\"p\":{}}}",
            jstr(unit),
            jstr(f[2]),
            jstr(f[3]),
            jstr(&state),
            jstr(&desc),
            protected(unit)
        ));
    }

    format!(
        "{{\"all\":{},\"units\":[{}]}}",
        all,
        items.join(",")
    )
}

/// Run `systemctl <verb> <unit>`. Action codes match the web client:
/// 1 start, 2 stop, 3 restart, 4 enable, 5 disable.
pub async fn control(action: u8, unit: &str) -> Result<String, String> {
    let verb = match action {
        1 => "start",
        2 => "stop",
        3 => "restart",
        4 => "enable",
        5 => "disable",
        _ => return Err(format!("unknown action {action}")),
    };
    if !valid_unit(unit) {
        return Err(format!("refusing suspicious unit name: {unit}"));
    }
    if unit == "btprovd.service" && matches!(action, 2 | 3 | 5) {
        // Restarting/disabling ourselves kills the BLE link mid-command; the
        // installer is the right tool for that.
        return Err("btprovd cannot stop/restart itself over BLE — use install.sh".into());
    }

    log::info!("systemctl {verb} {unit}");
    let out = Command::new("systemctl")
        .arg(verb)
        .arg(unit)
        .output()
        .await
        .map_err(|e| format!("spawn systemctl: {e}"))?;

    if out.status.success() {
        Ok(format!("{verb} {unit} ok"))
    } else {
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        Err(if err.is_empty() {
            format!("{verb} {unit} failed ({})", out.status)
        } else {
            err
        })
    }
}
