//! btprovd - Rust rewrite of the JZ02 / MSM8916 BLE provisioning backend.
//!
//! Exposes the same GATT service as the original C implementation
//! (c0de2000-...), registers an LE advertisement, and drives Wi-Fi through
//! NetworkManager (nmcli). A PTY-backed bash is bridged over the terminal
//! characteristics.

mod gatt;
mod state;
mod sysinfo;
mod term;
mod usb;
mod wifi;

use std::collections::HashMap;
use std::sync::Arc;
use std::time::Duration;

use anyhow::{bail, Context, Result};
use zbus::Connection;
use zvariant::{OwnedObjectPath, OwnedValue, Value};

use state::*;

const BLUEZ: &str = "org.bluez";
const AGENT_PATH: &str = "/org/btprov/agent0";

#[tokio::main]
async fn main() -> Result<()> {
    env_logger::Builder::from_env(env_logger::Env::default().default_filter_or("info")).init();

    let pass = std::env::var("BT_PROV_PASSPHRASE").unwrap_or_else(|_| "config-1234".into());
    log::info!("starting btprovd (passphrase {} chars)", pass.chars().count());

    let conn = Connection::system().await.context("connect system bus")?;
    let adapter = find_adapter(&conn).await?;
    log::info!("adapter: {adapter}");

    configure_adapter(&conn, &adapter).await;

    let paths = Paths::new();
    let ctx = Arc::new(Ctx {
        conn: conn.clone(),
        adapter: adapter.clone(),
        paths: Paths::new(),
        notify: NotifyFlags::default(),
        status: std::sync::Mutex::new((STATUS_IDLE, String::new())),
        wifi: std::sync::Mutex::new(WifiStatus::default()),
        ssid: std::sync::Mutex::new(String::new()),
        psk: std::sync::Mutex::new(String::new()),
        hot_ssid: std::sync::Mutex::new(String::new()),
        hot_psk: std::sync::Mutex::new(String::new()),
        session: std::sync::Mutex::new(Session::default()),
        pass,
        scan_busy: std::sync::atomic::AtomicBool::new(false),
        term: term::Terminal::new(),
    });

    // Register the GATT object hierarchy.
    let objects = gatt::build_objects(&paths);
    conn.object_server()
        .at(
            paths.root.clone(),
            gatt::ObjectManagerIface { entries: objects },
        )
        .await
        .context("register ObjectManager")?;
    conn.object_server()
        .at(
            paths.service.clone(),
            gatt::ServiceIface { chars: paths.chars.clone() },
        )
        .await
        .context("register GattService1")?;
    for idx in 0..NUM_CHARS {
        conn.object_server()
            .at(
                paths.chars[idx].clone(),
                gatt::CharIface { ctx: ctx.clone(), idx },
            )
            .await
            .with_context(|| format!("register characteristic {idx}"))?;
    }
    conn.object_server()
        .at(paths.adv.clone(), gatt::AdvIface)
        .await
        .context("register advertisement")?;

    let agent_path = OwnedObjectPath::try_from(AGENT_PATH).unwrap();
    conn.object_server()
        .at(agent_path.clone(), gatt::AgentIface)
        .await
        .context("register agent")?;

    // Register with BlueZ (retry on startup races).
    for attempt in 0..10 {
        match register_app(&conn, &adapter, &paths.root).await {
            Ok(()) => {
                log::info!("RegisterApplication OK");
                break;
            }
            Err(e) => {
                log::warn!("RegisterApplication attempt {attempt}: {e}");
                tokio::time::sleep(Duration::from_secs(1)).await;
            }
        }
    }
    for attempt in 0..10 {
        match register_advert(&conn, &adapter, &paths.adv).await {
            Ok(()) => {
                log::info!("RegisterAdvertisement OK");
                break;
            }
            Err(e) => {
                log::warn!("RegisterAdvertisement attempt {attempt}: {e}");
                tokio::time::sleep(Duration::from_secs(1)).await;
            }
        }
    }
    if let Err(e) = register_agent(&conn, &adapter, &agent_path).await {
        log::warn!("agent registration failed: {e}");
    }

    // Wi-Fi status poller (10 s), like the C backend.
    {
        let ctx = ctx.clone();
        tokio::spawn(async move {
            loop {
                wifi::poll_and_emit(&ctx).await;
                tokio::time::sleep(Duration::from_secs(10)).await;
            }
        });
    }

    // BlueZ drops external GATT applications on plugin reloads; re-register.
    {
        let conn = conn.clone();
        let adapter = adapter.clone();
        let root = paths.root.clone();
        tokio::spawn(async move {
            loop {
                tokio::time::sleep(Duration::from_secs(15)).await;
                if let Err(e) = register_app(&conn, &adapter, &root).await {
                    log::debug!("re-register app: {e}");
                }
            }
        });
    }

    // ...and drops advertisements on connect / conflicts; re-register.
    {
        let conn = conn.clone();
        let adapter = adapter.clone();
        let adv = paths.adv.clone();
        tokio::spawn(async move {
            loop {
                tokio::time::sleep(Duration::from_secs(5)).await;
                if let Err(e) = register_advert(&conn, &adapter, &adv).await {
                    log::debug!("re-register advert: {e}");
                }
            }
        });
    }

    // Boot autostart hotspot.
    let hs = hotspot_load();
    if hs.autostart && !hs.ssid.is_empty() {
        log::info!("boot autostart: opening hotspot {:?}", hs.ssid);
        *ctx.hot_ssid.lock().unwrap() = hs.ssid.clone();
        *ctx.hot_psk.lock().unwrap() = hs.psk.clone();
        let ctx = ctx.clone();
        tokio::spawn(async move {
            match wifi::start_hotspot(&hs.ssid, &hs.psk).await {
                Ok(()) => log::info!("autostart hotspot up"),
                Err(e) => log::warn!("autostart hotspot failed: {e}"),
            }
            wifi::poll_and_emit(&ctx).await;
        });
    }

    log::info!("btprovd ready: service {SVC_UUID}");

    // Re-apply the USB mode the user last selected (it survives reboots).
    usb::apply_persisted_at_boot();

    futures_util::future::pending::<()>().await;
    Ok(())
}

async fn find_adapter(conn: &Connection) -> Result<OwnedObjectPath> {
    let reply = conn
        .call_method(
            Some(BLUEZ),
            "/",
            Some("org.freedesktop.DBus.ObjectManager"),
            "GetManagedObjects",
            &(),
        )
        .await
        .context("GetManagedObjects")?;
    let objects: HashMap<OwnedObjectPath, HashMap<String, HashMap<String, OwnedValue>>> =
        reply.body().deserialize().context("parse managed objects")?;
    for (path, ifaces) in objects {
        if ifaces.contains_key("org.bluez.GattManager1") {
            return Ok(path);
        }
    }
    bail!("no BlueZ adapter exposing GattManager1 (is bluetoothd running with --experimental?)")
}

async fn set_prop(
    conn: &Connection,
    path: &OwnedObjectPath,
    iface: &str,
    name: &str,
    value: Value<'static>,
) -> Result<()> {
    conn.call_method(
        Some(BLUEZ),
        path,
        Some("org.freedesktop.DBus.Properties"),
        "Set",
        &(iface, name, value),
    )
    .await
    .with_context(|| format!("Set {iface}.{name}"))?;
    Ok(())
}

async fn configure_adapter(conn: &Connection, adapter: &OwnedObjectPath) {
    let _ = set_prop(conn, adapter, "org.bluez.Adapter1", "Powered", Value::from(true)).await;
    let _ = set_prop(
        conn,
        adapter,
        "org.bluez.Adapter1",
        "DiscoverableTimeout",
        Value::from(0u32),
    )
    .await;
    let _ = set_prop(
        conn,
        adapter,
        "org.bluez.Adapter1",
        "Discoverable",
        Value::from(true),
    )
    .await;
    let _ = set_prop(conn, adapter, "org.bluez.Adapter1", "Pairable", Value::from(true)).await;
}

async fn register_app(
    conn: &Connection,
    adapter: &OwnedObjectPath,
    root: &OwnedObjectPath,
) -> zbus::Result<()> {
    conn.call_method(
        Some(BLUEZ),
        adapter,
        Some("org.bluez.GattManager1"),
        "RegisterApplication",
        &(root.clone(), HashMap::<String, OwnedValue>::new()),
    )
    .await
    .map(|_| ())
}

async fn register_advert(
    conn: &Connection,
    adapter: &OwnedObjectPath,
    adv: &OwnedObjectPath,
) -> zbus::Result<()> {
    conn.call_method(
        Some(BLUEZ),
        adapter,
        Some("org.bluez.LEAdvertisingManager1"),
        "RegisterAdvertisement",
        &(adv.clone(), HashMap::<String, OwnedValue>::new()),
    )
    .await
    .map(|_| ())
}

async fn register_agent(
    conn: &Connection,
    _adapter: &OwnedObjectPath,
    agent: &OwnedObjectPath,
) -> zbus::Result<()> {
    conn.call_method(
        Some(BLUEZ),
        "/org/bluez",
        Some("org.bluez.AgentManager1"),
        "RegisterAgent",
        &(agent.clone(), "NoInputNoOutput"),
    )
    .await?;
    let _ = conn
        .call_method(
            Some(BLUEZ),
            "/org/bluez",
            Some("org.bluez.AgentManager1"),
            "RequestDefaultAgent",
            &(agent.clone(),),
        )
        .await;
    Ok(())
}
