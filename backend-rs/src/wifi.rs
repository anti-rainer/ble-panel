//! nmcli wrappers: status, scan, apply, disconnect, hotspot.

use std::sync::Arc;

use tokio::process::Command;

use crate::state::{
    Ctx, WifiStatus, HOTSPOT_PROFILE, IDX_WIFI_STATUS, NM_PROFILE,
};

async fn run(args: &[&str]) -> Result<String, String> {
    let out = Command::new("nmcli")
        .args(args)
        .output()
        .await
        .map_err(|e| format!("spawn nmcli: {e}"))?;
    if out.status.success() {
        Ok(String::from_utf8_lossy(&out.stdout).into_owned())
    } else {
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        let err = if err.is_empty() {
            format!("nmcli exited {}", out.status)
        } else {
            err
        };
        Err(err)
    }
}

fn unescape(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    let mut chars = s.chars();
    while let Some(c) = chars.next() {
        if c == '\\' {
            if let Some(n) = chars.next() {
                out.push(n);
            }
        } else {
            out.push(c);
        }
    }
    out
}

pub async fn query_status() -> WifiStatus {
    let mut st = WifiStatus::default();
    let Ok(out) = run(&[
        "-t",
        "-f",
        "GENERAL.STATE,GENERAL.CONNECTION,IP4.ADDRESS",
        "device",
        "show",
        "wlan0",
    ])
    .await
    else {
        return st;
    };

    let mut profile: Option<String> = None;
    for line in out.lines() {
        if let Some(v) = line.strip_prefix("GENERAL.STATE:") {
            st.connected = v.starts_with("100");
        } else if let Some(v) = line.strip_prefix("GENERAL.CONNECTION:") {
            let v = unescape(v);
            if !v.is_empty() && v != "--" {
                profile = Some(v);
            }
        } else if let Some(v) = line.strip_prefix("IP4.ADDRESS[1]:") {
            st.ip = v.split('/').next().unwrap_or("").to_string();
        }
    }

    if let Some(profile) = profile {
        if let Ok(out) = run(&[
            "-t",
            "-f",
            "802-11-wireless.ssid,802-11-wireless.mode",
            "connection",
            "show",
            &profile,
        ])
        .await
        {
            for line in out.lines() {
                if let Some(v) = line.strip_prefix("802-11-wireless.ssid:") {
                    let v = unescape(v).trim().to_string();
                    if !v.is_empty() && v != "--" {
                        st.ssid = v;
                    }
                } else if let Some(v) = line.strip_prefix("802-11-wireless.mode:") {
                    st.hotspot = v.trim() == "ap";
                }
            }
        }
    }

    if !st.connected {
        st.ssid.clear();
        st.ip.clear();
    }
    st
}

pub async fn poll_and_emit(ctx: &Arc<Ctx>) {
    let st = query_status().await;
    *ctx.wifi.lock().unwrap() = st;
    if ctx.notify.get(IDX_WIFI_STATUS) {
        ctx.emit_wifi_status().await;
    }
}

/// Returns (ssid, signal, secured) deduped by SSID keeping the strongest.
pub async fn scan() -> Result<Vec<(String, u8, bool)>, String> {
    let out = run(&[
        "-t",
        "-f",
        "SSID,SIGNAL,SECURITY",
        "device",
        "wifi",
        "list",
        "--rescan",
        "yes",
    ])
    .await?;

    let mut items: Vec<(String, u8, bool)> = Vec::new();
    for line in out.lines() {
        if line.is_empty() {
            continue;
        }
        let mut parts = line.rsplitn(3, ':');
        let Some(sec) = parts.next() else { continue };
        let Some(sig) = parts.next() else { continue };
        let Some(ssid) = parts.next() else { continue };
        let Ok(signal) = sig.parse::<u8>() else { continue };
        if ssid.is_empty() || signal > 100 {
            continue;
        }
        let ssid = unescape(ssid);
        let secured = !sec.is_empty() && sec != "--";
        if let Some(existing) = items.iter_mut().find(|(s, _, _)| *s == ssid) {
            if signal > existing.1 {
                existing.1 = signal;
                existing.2 = secured;
            }
        } else {
            items.push((ssid, signal, secured));
        }
    }
    Ok(items)
}

pub async fn apply(ssid: &str, psk: &str) -> Result<(), String> {
    let exists = run(&["connection", "show", NM_PROFILE]).await.is_ok();
    if exists {
        run(&[
            "connection",
            "modify",
            NM_PROFILE,
            "802-11-wireless.ssid",
            ssid,
            "802-11-wireless-security.key-mgmt",
            "wpa-psk",
            "802-11-wireless-security.psk",
            psk,
            "connection.autoconnect",
            "yes",
        ])
        .await?;
    } else {
        run(&[
            "connection",
            "add",
            "type",
            "wifi",
            "ifname",
            "wlan0",
            "con-name",
            NM_PROFILE,
            "ssid",
            ssid,
            "802-11-wireless-security.key-mgmt",
            "wpa-psk",
            "802-11-wireless-security.psk",
            psk,
            "ipv4.method",
            "auto",
            "connection.autoconnect",
            "yes",
        ])
        .await?;
    }
    run(&["connection", "up", NM_PROFILE]).await.map(|_| ())
}

pub async fn disconnect() -> Result<(), String> {
    run(&["device", "disconnect", "wlan0"]).await.map(|_| ())
}

pub async fn start_hotspot(ssid: &str, psk: &str) -> Result<(), String> {
    let _ = run(&["connection", "delete", HOTSPOT_PROFILE]).await;
    let mut args: Vec<&str> = vec![
        "device",
        "wifi",
        "hotspot",
        "con-name",
        HOTSPOT_PROFILE,
        "ifname",
        "wlan0",
        "ssid",
        ssid,
    ];
    if !psk.is_empty() {
        args.push("password");
        args.push(psk);
    }
    run(&args).await.map(|_| ())
}

async fn active_profile() -> Option<String> {
    let out = run(&[
        "-t",
        "-f",
        "GENERAL.CONNECTION",
        "device",
        "show",
        "wlan0",
    ])
    .await
    .ok()?;
    out.lines()
        .find_map(|l| l.strip_prefix("GENERAL.CONNECTION:"))
        .map(unescape)
        .filter(|v| !v.is_empty() && v != "--")
}

/// Delete the btprov NM profile if it currently points at `ssid`.
/// Returns true when the active profile was removed.
pub async fn forget_active(ssid: &str) -> bool {
    let Some(profile) = active_profile().await else {
        return false;
    };
    if profile != NM_PROFILE {
        return false;
    }
    let Ok(out) = run(&[
        "-t",
        "-f",
        "802-11-wireless.ssid",
        "connection",
        "show",
        &profile,
    ])
    .await
    else {
        return false;
    };
    let matches = out
        .lines()
        .find_map(|l| l.strip_prefix("802-11-wireless.ssid:"))
        .map(|v| unescape(v).trim() == ssid)
        .unwrap_or(false);
    if matches {
        let _ = run(&["connection", "delete", NM_PROFILE]).await;
        true
    } else {
        false
    }
}
