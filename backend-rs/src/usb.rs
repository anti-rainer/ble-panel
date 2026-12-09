//! USB gadget mode control.
//!
//! The dongle exposes one configfs gadget (`g1`) bound to `ci_hdrc.0` with four
//! functions: `rndis`, `ncm`, `ffs.adb` and `acm`. We keep adb/console as-is and
//! only add/remove the two network functions, plus flip the dual-role port
//! between device and host.
//!
//! Every operation needs the gadget unbound from the UDC first — the kernel
//! rejects function changes while `UDC` is set.

use std::fs;
use std::path::Path;
use std::time::Duration;

const GADGET: &str = "/sys/kernel/config/usb_gadget/g1";
const UDC_FILE: &str = "/sys/kernel/config/usb_gadget/g1/UDC";
const CONFIG_LINK_DIR: &str = "/sys/kernel/config/usb_gadget/g1/configs/c1.1";
const ROLE_FILE: &str = "/sys/class/usb_role/ci_hdrc.0-role-switch/role";
const MODE_FILE: &str = "/etc/bt-provision/usb-mode";
const DRV_DIR: &str = "/sys/bus/platform/drivers/ci_hdrc";

/// Mode codes shared with the web client.
pub const MODE_RNDIS: u8 = 1;
pub const MODE_NCM: u8 = 2;
pub const MODE_BOTH: u8 = 3;
pub const MODE_HOST: u8 = 4;
pub const MODE_DEVICE: u8 = 5; // restore gadget side

fn read_trim(path: &str) -> String {
    fs::read_to_string(path)
        .map(|s| s.trim().to_string())
        .unwrap_or_default()
}

fn write_file(path: &str, value: &str) -> Result<(), String> {
    fs::write(path, value).map_err(|e| format!("write {path}: {e}"))
}

fn link_present(name: &str) -> bool {
    Path::new(&format!("{CONFIG_LINK_DIR}/{name}")).exists()
}

fn set_net_link(name: &str, function: &str, want: bool) -> Result<(), String> {
    let link = format!("{CONFIG_LINK_DIR}/{name}");
    let target = format!("{GADGET}/functions/{function}");
    if want {
        if !Path::new(&target).exists() {
            return Err(format!("function {function} not present in gadget"));
        }
        if !link_present(name) {
            std::os::unix::fs::symlink(&target, &link)
                .map_err(|e| format!("link {name}: {e}"))?;
        }
    } else if link_present(name) {
        fs::remove_file(&link).map_err(|e| format!("unlink {name}: {e}"))?;
    }
    Ok(())
}

fn unbind_udc() -> Result<(), String> {
    // In host mode the UDC node is gone entirely, so there is nothing to unbind.
    if !Path::new("/sys/class/udc").exists() || udc_dir_missing() {
        return Ok(());
    }
    if read_trim(UDC_FILE).is_empty() {
        return Ok(());
    }
    // A zero-byte write is a no-op for sysfs; `echo "" > UDC` actually writes a
    // newline, which is what tells the kernel to unbind the gadget.
    if let Err(e) = fs::write(UDC_FILE, "\n") {
        // "No such device" here means the controller already left gadget mode.
        log::debug!("unbind udc: {e}");
    }
    for _ in 0..30 {
        if read_trim(UDC_FILE).is_empty() {
            // The controller needs a beat to tear down the endpoints before a
            // new bind is accepted; binding immediately returns EBUSY.
            std::thread::sleep(Duration::from_millis(700));
            return Ok(());
        }
        std::thread::sleep(Duration::from_millis(100));
    }
    Err("UDC did not unbind".into())
}

fn udc_dir_missing() -> bool {
    fs::read_dir("/sys/class/udc")
        .map(|mut d| d.next().is_none())
        .unwrap_or(true)
}

/// Wait for the gadget-capable controller to reappear after switching back to
/// device role. On this SoC it takes a second or two, and binding before it
/// exists fails with EBUSY.
fn wait_for_udc(timeout: Duration) -> bool {
    let deadline = std::time::Instant::now() + timeout;
    while std::time::Instant::now() < deadline {
        if !udc_dir_missing() {
            return true;
        }
        std::thread::sleep(Duration::from_millis(200));
    }
    !udc_dir_missing()
}

fn set_role(want: &str) -> Result<(), String> {
    if current_role() == want {
        return Ok(());
    }
    let mut last_err = String::new();
    for _ in 0..12 {
        match fs::write(ROLE_FILE, want) {
            Ok(()) => {
                for _ in 0..25 {
                    if current_role() == want {
                        return Ok(());
                    }
                    std::thread::sleep(Duration::from_millis(100));
                }
            }
            Err(e) => {
                last_err = format!("write role {want}: {e}");
                std::thread::sleep(Duration::from_millis(300));
            }
        }
    }
    if current_role() == want {
        Ok(())
    } else {
        Err(if last_err.is_empty() {
            format!("role did not switch to {want} (still {})", current_role())
        } else {
            last_err
        })
    }
}

fn udc_name() -> String {
    fs::read_dir("/sys/class/udc")
        .ok()
        .and_then(|d| {
            d.filter_map(|e| e.ok())
                .map(|e| e.file_name().to_string_lossy().into_owned())
                .next()
        })
        .unwrap_or_else(|| "ci_hdrc.0".to_string())
}

/// Fully reset the gadget controller. Needed after a host-mode excursion: the
/// UDC comes back but refuses to bind (EBUSY) until the platform device is
/// re-probed.
fn reprobe_controller() -> bool {
    let Ok(entries) = fs::read_dir(DRV_DIR) else {
        return false;
    };
    let dev = entries
        .filter_map(|e| e.ok())
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .find(|n| n.ends_with(".usb"));
    let Some(dev) = dev else {
        return false;
    };
    log::info!("re-probing USB controller {dev}");
    let _ = fs::write(format!("{DRV_DIR}/unbind"), &dev);
    std::thread::sleep(Duration::from_millis(800));
    let _ = fs::write(format!("{DRV_DIR}/bind"), &dev);
    std::thread::sleep(Duration::from_millis(1200));
    wait_for_udc(Duration::from_secs(6))
}

fn bind_udc() -> Result<(), String> {
    let name = udc_name();
    let mut last_err = String::new();
    for _ in 0..10 {
        // Trailing newline, exactly like `echo NAME > UDC`; some sysfs stores
        // behave differently for a zero-terminated write.
        match fs::write(UDC_FILE, format!("{name}\n")) {
            Ok(()) => {
                // Confirm it *stays* bound: binding can be rejected asynchronously
                // (endpoint allocation, VBUS hiccup) and then silently drop again.
                std::thread::sleep(Duration::from_millis(800));
                if read_trim(UDC_FILE) == name {
                    return Ok(());
                }
                last_err = format!("UDC bound then dropped (now '{}')", read_trim(UDC_FILE));
                std::thread::sleep(Duration::from_millis(400));
            }
            Err(e) => {
                last_err = format!("write UDC: {e}");
                std::thread::sleep(Duration::from_millis(400));
            }
        }
    }
    Err(if last_err.is_empty() {
        "could not bind UDC".to_string()
    } else {
        last_err
    })
}

fn current_role() -> String {
    let r = read_trim(ROLE_FILE);
    if r.is_empty() {
        "unknown".to_string()
    } else {
        r
    }
}

// ---------------------------------------------------------------- status

pub fn status_json() -> String {
    let role = current_role();
    let udc = read_trim(UDC_FILE);
    let has_rndis = link_present("rndis.1");
    let has_ncm = link_present("ncm.1");
    let has_adb = link_present("1.adb");
    let has_acm = link_present("1.acm.3");
    let mode = status_mode();

    let mut funcs: Vec<&str> = Vec::new();
    if has_rndis {
        funcs.push("rndis");
    }
    if has_ncm {
        funcs.push("ncm");
    }
    if has_adb {
        funcs.push("adb");
    }
    if has_acm {
        funcs.push("acm");
    }

    let speed = read_trim("/sys/class/udc/ci_hdrc.0/current_speed");
    let state = read_trim("/sys/class/udc/ci_hdrc.0/state");
    // Addresses we currently hand out on the gadget's net interfaces.
    let mut nets = Vec::new();
    for (name, ip) in [
        ("usb0", "192.168.68.1"),
        ("usb1", "192.168.70.1"),
    ] {
        if Path::new(&format!("/sys/class/net/{name}")).exists() {
            nets.push(format!(
                "{{\"n\":\"{name}\",\"ip\":\"{ip}/24\",\"up\":{}}}",
                read_trim(&format!("/sys/class/net/{name}/operstate")) == "up"
            ));
        }
    }

    format!(
        "{{\"mode\":\"{mode}\",\"saved\":\"{}\",\"role\":\"{role}\",\"udc\":\"{udc}\",\"speed\":\"{speed}\",\
         \"state\":\"{state}\",\"functions\":[{}],\"nets\":[{}],\
         \"caps\":{{\"rndis\":{},\"ncm\":{},\"host\":{}}}}}",
        persisted_mode().map(mode_name).unwrap_or("unset"),
        funcs
            .iter()
            .map(|f| format!("\"{f}\""))
            .collect::<Vec<_>>()
            .join(","),
        nets.join(","),
        Path::new(&format!("{GADGET}/functions/rndis.rndis.1")).exists(),
        Path::new(&format!("{GADGET}/functions/ncm.ncm.1")).exists(),
        Path::new(ROLE_FILE).exists(),
    )
}

// ---------------------------------------------------------------- persistence

fn mode_name(mode: u8) -> &'static str {
    match mode {
        MODE_RNDIS => "rndis",
        MODE_NCM => "ncm",
        MODE_BOTH => "both",
        MODE_HOST => "host",
        _ => "device",
    }
}

fn mode_from_name(name: &str) -> Option<u8> {
    match name.trim() {
        "rndis" => Some(MODE_RNDIS),
        "ncm" => Some(MODE_NCM),
        "both" => Some(MODE_BOTH),
        "host" => Some(MODE_HOST),
        "device" => Some(MODE_DEVICE),
        _ => None,
    }
}

/// The mode survives reboots: whatever was last applied is written here and
/// re-applied at startup, instead of silently falling back to the firmware
/// default.
pub fn persisted_mode() -> Option<u8> {
    fs::read_to_string(MODE_FILE)
        .ok()
        .and_then(|s| mode_from_name(&s))
}

fn save_mode(mode: u8) {
    let _ = fs::create_dir_all("/etc/bt-provision");
    if fs::write(MODE_FILE, format!("{}\n", mode_name(mode))).is_ok() {
        use std::os::unix::fs::PermissionsExt;
        let _ = fs::set_permissions(MODE_FILE, fs::Permissions::from_mode(0o600));
    }
}

/// Called once at startup: re-apply the remembered mode.
pub fn apply_persisted() {
    let Some(mode) = persisted_mode() else {
        // First run: record whatever the firmware brought up.
        let current = current_mode_code();
        save_mode(current);
        log::info!("usb: no saved mode, recorded '{:?}'", mode_name(current));
        return;
    };
    if mode == current_mode_code() {
        log::info!("usb: already in saved mode '{}'", mode_name(mode));
        return;
    }
    log::info!("usb: restoring saved mode '{}'", mode_name(mode));
    match apply(mode) {
        Ok(msg) => log::info!("usb: {msg}"),
        Err(e) => log::warn!("usb: restore failed: {e}"),
    }
}

/// The controller can get stuck after a host-mode excursion such that the UDC
/// refuses to bind until the chip is re-initialised by a cold boot. Reboot with
/// the requested mode already saved, so the port comes back in the right state.
fn stuck_reboot(mode: u8) -> Result<String, String> {
    save_mode(mode);
    log::warn!("USB controller stuck leaving host mode; rebooting to {} mode", mode_name(mode));
    let _ = std::process::Command::new("systemctl").arg("reboot").spawn();
    Err(format!(
        "USB 控制器卡在 host 模式，设备正在重启以切到 {}（约 60 秒后恢复）",
        mode_name(mode)
    ))
}

fn current_mode_code() -> u8 {
    match status_mode().as_str() {
        "host" => MODE_HOST,
        "rndis" => MODE_RNDIS,
        "ncm" => MODE_NCM,
        "both" => MODE_BOTH,
        _ => MODE_BOTH,
    }
}

fn status_mode() -> String {
    if current_role() == "host" {
        return "host".into();
    }
    match (link_present("rndis.1"), link_present("ncm.1")) {
        (true, true) => "both".into(),
        (true, false) => "rndis".into(),
        (false, true) => "ncm".into(),
        _ => "none".into(),
    }
}

// ---------------------------------------------------------------- switch

pub fn apply(mode: u8) -> Result<String, String> {
    if !Path::new(GADGET).exists() {
        return Err("USB gadget configfs is not mounted (g1 missing)".into());
    }

    let msg = match mode {
        MODE_HOST => {
            unbind_udc()?;
            set_role("host")?;
            std::thread::sleep(Duration::from_millis(400));
            "switched to USB host mode".to_string()
        }
        MODE_RNDIS | MODE_NCM | MODE_BOTH | MODE_DEVICE => {
            // Coming back from host mode: switch the port first and wait for the
            // controller to show up as a UDC again, otherwise binding is EBUSY.
            set_role("device")?;
            wait_for_udc(Duration::from_secs(6));
            unbind_udc()?;

            let (rndis, ncm) = match mode {
                MODE_RNDIS => (true, false),
                MODE_NCM => (false, true),
                _ => (true, true),
            };
            set_net_link("rndis.1", "rndis.rndis.1", rndis)?;
            set_net_link("ncm.1", "ncm.ncm.1", ncm)?;
            std::thread::sleep(Duration::from_millis(300));

            if bind_udc().is_err() {
                // Host->device on this SoC leaves the controller claiming the
                // gadget resource; a platform re-probe clears it.
                log::warn!("UDC bind failed, re-probing the controller");
                let recovered = reprobe_controller()
                    && {
                        unbind_udc().ok();
                        bind_udc().is_ok()
                    };
                if !recovered {
                    return stuck_reboot(mode);
                }
            }

            let label = match mode {
                MODE_RNDIS => "RNDIS",
                MODE_NCM => "NCM",
                MODE_BOTH => "RNDIS + NCM",
                _ => "device",
            };
            format!("USB network switched to {label}")
        }
        other => return Err(format!("unknown USB mode {other}")),
    };

    save_mode(mode);
    Ok(msg)
}

/// Restore the saved mode on boot. The firmware's own gadget setup always
/// brings up RNDIS+NCM, so if the user picked something else we re-apply it.
pub fn apply_persisted_at_boot() {
    apply_persisted();
    // A previous stuck host->device attempt can leave the gadget unbound while
    // the port is already in device mode; bind it so USB stays usable.
    if current_role() != "host" && read_trim(UDC_FILE).is_empty() && !udc_dir_missing() {
        if let Err(e) = bind_udc() {
            log::warn!("usb: boot-time bind failed: {e}");
        }
    }
}
