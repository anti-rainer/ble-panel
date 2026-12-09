import "@xterm/xterm/css/xterm.css";
import "./style.css";
import { Terminal } from "@xterm/xterm";
import { FitAddon } from "@xterm/addon-fit";
import {
  BleError,
  ProvisionClient,
  SVC,
  STATUS,
  type HotspotConfig,
  type ScanItem,
  type ServiceUnit,
  type StatusEvent,
  type SysInfo,
  type UsbStatus,
  type WifiStatus,
} from "./ble";
import { esc } from "./format";
import { deviceCardHtml, resourceCardHtml, servicesCard, unitLabel, usbCardHtml } from "./sysview";

type Tab = "wifi" | "hotspot" | "sys" | "term";
type SysTab = "device" | "resource" | "service" | "usb";

/**
 * 出厂默认口令。连上设备后先用它自动认证，免掉每次手输。
 * 设备端改过 BT_PROV_PASSPHRASE 的话这里会认证失败，页面会自动回落到手动输入。
 * 想改成别的默认值：部署时设置环境变量 VITE_DEFAULT_PASSPHRASE。
 */
const DEFAULT_PASSPHRASE =
  (import.meta.env.VITE_DEFAULT_PASSPHRASE as string | undefined)?.trim() || "410yyds";

const client = new ProvisionClient();
let passphrase = "";
let authed = false;
let wifi: WifiStatus | null = null;
let networks: ScanItem[] = [];
let saved: string[] = [];
let scanning = false;
let statusCode = 0;
let statusMsg = "";
let tab: Tab = "wifi";
let hotspotCfg: HotspotConfig = { autostart: false, ssid: "", psk: "" };
let hotspotLoaded = false;
let sysinfo: SysInfo | null = null;
let services: ServiceUnit[] = [];
let servicesAll = false;
let sysBusy = false;
let svcBusy = "";
let sysSub: SysTab = "device";
let usbStatus: UsbStatus | null = null;
let usbBusy = false;
let term: Terminal | null = null;
let fitAddon: FitAddon | null = null;
let termPing: number | null = null;

const $ = <T extends Element = HTMLElement>(sel: string) => document.querySelector(sel) as T | null;

const ICON_LOCK = `<svg viewBox="0 0 24 24" width="13" height="13" fill="none" stroke="currentColor" stroke-width="2"><rect x="5" y="11" width="14" height="10" rx="2"/><path d="M8 11V7a4 4 0 0 1 8 0v4"/></svg>`;

function signalBars(signal: number): string {
  const level = signal >= 75 ? 4 : signal >= 50 ? 3 : signal >= 25 ? 2 : 1;
  return `<span class="bars" title="信号 ${signal}">${[1, 2, 3, 4]
    .map((i) => `<i class="${i <= level ? "on" : ""}"></i>`)
    .join("")}</span>`;
}

function toast(message: string, kind: "ok" | "err" | "info" = "info") {
  const node = document.createElement("div");
  node.className = `toast ${kind}`;
  node.textContent = message;
  $("#toasts")?.appendChild(node);
  window.setTimeout(() => node.remove(), 4200);
}

function toErr(err: unknown): string {
  if (err instanceof BleError) return err.message;
  if (err instanceof Error) return err.message;
  return String(err);
}

function setTopStatus(text: string, state: "off" | "ok" | "busy") {
  const box = $("#top-status");
  const label = $("#top-status-text");
  if (!box || !label) return;
  box.className = `top-status ${state}`;
  label.textContent = text;
}

// ------------------------------------------------------------------ views

function renderConnect() {
  setTopStatus("未连接", "off");
  const main = $("#main")!;
  main.innerHTML = `
    <section class="hero card">
      <div class="hero-glow" aria-hidden="true"></div>
      <h1>用浏览器直接管这台 410</h1>
      <p class="lead">扫描附近的蓝牙设备，选中 <b>4G-wifi</b> 就进去了 —— 默认口令自动验证，不用手输。看信号、切换 Wi-Fi、开热点、开 root 终端，不用 SSH，也不用记 IP。</p>
      <button class="btn primary lg" data-act="pick">扫描附近设备</button>
      <p class="hint">需要 Chrome / Edge（桌面或 Android）。iOS 请使用 Bluefy 浏览器。设备密码改过的话，连上后会让你手输一次。</p>
    </section>`;
}

function renderAuth(reason?: string) {
  setTopStatus("已连接设备", "busy");
  const main = $("#main")!;
  main.innerHTML = `
    <section class="card auth-card">
      <div class="device-pill"><span class="dot ok"></span>${esc(client.deviceName)}</div>
      <h2>输入设备密码</h2>
      ${reason ? `<p class="auth-reason">${esc(reason)}</p>` : ""}
      <p class="hint">设备端密码在 <code>/etc/bt-provision/config.env</code> 的 <code>BT_PROV_PASSPHRASE</code> 里；没改过的话就是默认的 <code>${esc(DEFAULT_PASSPHRASE)}</code>。</p>
      <form data-form="auth" class="stack">
        <input class="input" type="password" name="pass" autocomplete="current-password" placeholder="设备密码" required value="${reason ? "" : esc(DEFAULT_PASSPHRASE)}" />
        <button class="btn primary" type="submit">验证并进入</button>
      </form>
      <button class="btn ghost sm" data-act="pick">换一台设备</button>
    </section>`;
  main.querySelector<HTMLInputElement>("input[name=pass]")?.focus();
}

function renderAuthBusy() {
  setTopStatus("正在验证…", "busy");
  const main = $("#main")!;
  main.innerHTML = `
    <section class="card auth-card">
      <div class="device-pill"><span class="dot ok"></span>${esc(client.deviceName)}</div>
      <h2>正在用默认密钥验证…</h2>
      <p class="hint">已连接设备，正在尝试默认口令 <code>${esc(DEFAULT_PASSPHRASE)}</code>。改过密码的话稍等就会让你手输。</p>
      <div class="auth-busy"><span class="dot busy"></span>请稍候</div>
    </section>`;
}

function renderDash() {
  setTopStatus("已认证", "ok");
  const main = $("#main")!;
  main.innerHTML = `
    <div class="dash">
      <div class="devicebar card">
        <div class="dev-left">
          <span class="dev-icon">
            <svg viewBox="0 0 24 24" width="22" height="22" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round">
              <rect x="7" y="2.5" width="10" height="19" rx="2.4"/><path d="M10.5 5.5h3"/>
            </svg>
          </span>
          <div>
            <div class="dev-name">${esc(client.deviceName)}</div>
            <div class="dev-sub" id="dev-sub">蓝牙已连接 · 已认证</div>
          </div>
        </div>
        <div class="dev-actions">
          <button class="btn ghost sm" data-act="refresh">刷新</button>
          <button class="btn ghost sm" data-act="ble-disconnect">断开</button>
        </div>
      </div>

      <div class="tabs" role="tablist">
        <button class="tab active" data-tab="wifi">Wi-Fi</button>
        <button class="tab" data-tab="sys">系统</button>
        <button class="tab" data-tab="hotspot">热点</button>
        <button class="tab" data-tab="term">终端</button>
      </div>

      <div id="panel-wifi" class="panel"></div>
      <div id="panel-sys" class="panel" hidden></div>
      <div id="panel-hotspot" class="panel" hidden></div>
      <div id="panel-term" class="panel" hidden></div>

      <div class="status-line" id="status-line"></div>
    </div>`;
  renderWifiPanel();
  updateStatusLine();
  setTab("wifi");
}

function renderWifiPanel() {
  const panel = $("#panel-wifi");
  if (!panel) return;
  panel.innerHTML = `
    ${currentCard()}
    <div class="card">
      <div class="card-head">
        <h3>附近网络</h3>
        <button class="btn sm" data-act="scan" ${scanning ? "disabled" : ""}>${scanning ? "扫描中…" : "扫描"}</button>
      </div>
      ${networksList()}
    </div>
    ${savedCard()}`;
}

function currentCard(): string {
  if (!wifi) {
    return `<div class="card current"><div class="card-head"><h3>当前网络</h3></div><p class="muted">正在读取设备状态…</p></div>`;
  }
  if (!wifi.connected) {
    return `<div class="card current">
      <div class="card-head"><h3>当前网络</h3><span class="chip off">未连接</span></div>
      <p class="muted">设备目前没有连上任何 Wi-Fi，可以从下面选一个连接。</p>
    </div>`;
  }
  return `<div class="card current">
    <div class="card-head">
      <h3>当前网络</h3>
      <span class="chip ${wifi.hotspot ? "warn" : "ok"}">${wifi.hotspot ? "热点模式" : "已连接"}</span>
    </div>
    <div class="ssid-big">${esc(wifi.ssid || "—")}</div>
    <div class="kv"><span>IP 地址</span><b>${esc(wifi.ip || "—")}</b></div>
    <div class="row gap">
      <button class="btn sm danger" data-act="disconnect">断开</button>
      <button class="btn sm ghost" data-act="forget-cur" ${wifi.ssid ? "" : "disabled"}>忘记此网络</button>
    </div>
  </div>`;
}

function networksList(): string {
  if (!networks.length) {
    return `<p class="muted empty">${scanning ? "正在扫描，大约需要 8 秒…" : "点右上角“扫描”查找附近的 Wi-Fi。"}</p>`;
  }
  const rows = networks
    .slice()
    .sort((a, b) => b.signal - a.signal)
    .map((n) => {
      const current = n.ssid === wifi?.ssid;
      return `<li class="net ${current ? "active" : ""}">
        <button class="net-main" data-act="net" data-ssid="${esc(n.ssid)}" ${n.secured ? "" : 'title="后端暂不支持开放网络"'}>
          <span class="net-name">${esc(n.ssid)}</span>
          <span class="net-meta">
            ${n.secured ? ICON_LOCK : `<span class="open-tag">开放</span>`}
            ${signalBars(n.signal)}
          </span>
        </button>
        ${current ? `<span class="chip tiny">当前</span>` : ""}
      </li>`;
    })
    .join("");
  return `<ul class="net-list">${rows}</ul>`;
}

function savedCard(): string {
  return `<div class="card">
    <div class="card-head">
      <h3>已保存网络</h3>
      <button class="btn ghost sm" data-act="refresh-saved">刷新</button>
    </div>
    ${
      saved.length
        ? `<ul class="saved-list">${saved
            .map(
              (s) => `<li><span class="saved-name">${esc(s)}</span><span class="row gap">
                <button class="btn sm" data-act="saved-connect" data-ssid="${esc(s)}">连接</button>
                <button class="btn sm ghost danger" data-act="saved-forget" data-ssid="${esc(s)}">忘记</button>
              </span></li>`,
            )
            .join("")}</ul>`
        : `<p class="muted empty">还没有保存过网络。连上一次后会自动记住密码。</p>`
    }
  </div>`;
}

// ------------------------------------------------------------- 系统 / 服务

function renderSysPanel() {
  const panel = $("#panel-sys");
  if (!panel) return;

  if (!panel.dataset.init) {
    panel.dataset.init = "1";
    panel.innerHTML = `
      <div class="subtabs" role="tablist">
        <button class="subtab active" data-subtab="device">设备</button>
        <button class="subtab" data-subtab="resource">资源</button>
        <button class="subtab" data-subtab="service">服务</button>
        <button class="subtab" data-subtab="usb">USB</button>
      </div>
      <div id="sys-body" class="sys-body"></div>`;
  }
  document
    .querySelectorAll<HTMLElement>(".subtab")
    .forEach((el) => el.classList.toggle("active", el.dataset.subtab === sysSub));

  const body = $("#sys-body");
  if (!body) return;

  const loading = `<div class="card"><div class="auth-busy"><span class="dot busy"></span>正在从设备读取…</div></div>`;
  const empty = `<div class="card"><p class="muted">还没有读取到数据。</p>
    <button class="btn primary" data-act="sys-refresh">读取</button></div>`;

  switch (sysSub) {
    case "device":
      body.innerHTML = sysinfo ? deviceCardHtml(sysinfo, sysBusy) : sysBusy ? loading : empty;
      break;
    case "resource":
      body.innerHTML = sysinfo ? resourceCardHtml(sysinfo) : sysBusy ? loading : empty;
      break;
    case "service":
      body.innerHTML = sysBusy && !services.length
        ? loading
        : servicesCard(services, { busy: sysBusy, busyUnit: svcBusy, all: servicesAll });
      break;
    case "usb":
      body.innerHTML = usbCardHtml(usbStatus, usbBusy);
      break;
  }
}

async function loadUsb() {
  if (usbBusy) return;
  usbBusy = true;
  renderSysPanel();
  try {
    usbStatus = await client.getUsbStatus();
  } catch (err) {
    toast(toErr(err), "err");
  } finally {
    usbBusy = false;
    renderSysPanel();
  }
}

async function switchUsbMode(mode: number) {
  const labels: Record<number, string> = { 1: "RNDIS", 2: "NCM", 3: "RNDIS + NCM", 4: "USB Host" };
  usbBusy = true;
  renderSysPanel();
  try {
    toast(`正在切到 ${labels[mode] ?? mode}…`, "info");
    await client.setUsbMode(mode);
    toast(`已切换到 ${labels[mode] ?? mode}`, "ok");
  } catch (err) {
    toast(toErr(err), "err");
  } finally {
    usbBusy = false;
    try {
      usbStatus = await client.getUsbStatus();
    } catch {
      /* the link may be re-enumerating; keep the old snapshot */
    }
    renderSysPanel();
  }
}

function confirmUsbHost() {
  openModal(
    `<h3>切到 USB Host 模式？</h3>
     <p class="hint">
       设备会从「USB 从设备」变成「USB 主机」。本机的 USB 网卡会消失，
       SSH / 网页都要靠这个蓝牙连接。<br><br>
       再从 Host 切回网络模式时，设备可能需要重启一次才能恢复。
     </p>
     <div class="modal-actions">
       <button class="btn ghost" data-act="modal-cancel">取消</button>
       <button class="btn danger" data-act="usb-host-confirm">我确定，切到 Host</button>
     </div>`,
    (root) => {
      root.querySelector("[data-act=usb-host-confirm]")?.addEventListener("click", () => {
        closeModal();
        void switchUsbMode(4);
      });
    },
  );
}

async function loadSys() {
  if (sysBusy) return;
  sysBusy = true;
  renderSysPanel();
  try {
    sysinfo = await client.getSysinfo();
    const list = await client.getServices(servicesAll);
    services = list.units;
  } catch (err) {
    toast(toErr(err), "err");
  } finally {
    sysBusy = false;
    renderSysPanel();
  }
}

async function toggleServicesAll() {
  servicesAll = !servicesAll;
  services = [];
  sysBusy = true;
  renderSysPanel();
  try {
    const list = await client.getServices(servicesAll);
    services = list.units;
  } catch (err) {
    toast(toErr(err), "err");
  } finally {
    sysBusy = false;
    renderSysPanel();
  }
}

async function runServiceAction(action: "start" | "stop" | "restart" | "enable" | "disable", unit: string) {
  const codeMap: Record<string, number> = {
    start: SVC.START,
    stop: SVC.STOP,
    restart: SVC.RESTART,
    enable: SVC.ENABLE,
    disable: SVC.DISABLE,
  };
  svcBusy = unit;
  renderSysPanel();
  try {
    await client.controlService(codeMap[action], unit);
    toast(`${unitLabel(unit)} ${action} 成功`, "ok");
  } catch (err) {
    toast(`${unitLabel(unit)} ${action} 失败：${toErr(err)}`, "err");
  } finally {
    svcBusy = "";
    try {
      const list = await client.getServices(servicesAll);
      services = list.units;
    } catch {
      /* keep the stale list */
    }
    renderSysPanel();
  }
}

function renderHotspotPanel() {
  const panel = $("#panel-hotspot");
  if (!panel) return;
  const active = wifi?.hotspot ?? false;
  panel.innerHTML = `
    <div class="card">
      <div class="card-head">
        <h3>Wi-Fi 热点</h3>
        ${active ? '<span class="chip ok">运行中</span>' : ""}
      </div>
      <p class="hint">让设备自己发 Wi-Fi。开启后会断开当前的上游 Wi-Fi，客户端通过设备上网。</p>
      <label class="field"><span>热点名称</span>
        <input id="hs-ssid" class="input" maxlength="32" value="${esc(hotspotCfg.ssid || "JZ02-410")}" />
      </label>
      <label class="field"><span>密码（至少 8 位；留空 = 开放热点）</span>
        <input id="hs-psk" class="input" type="password" maxlength="63" value="${esc(hotspotCfg.psk)}" />
      </label>
      <label class="switch"><input id="hs-autostart" type="checkbox" ${hotspotCfg.autostart ? "checked" : ""}/> 开机自动开热点</label>
      <button class="btn primary" data-act="hotspot-start">保存并启动热点</button>
      <div class="status-line" id="hs-status"></div>
    </div>`;
}

function renderTermPanel() {
  const panel = $("#panel-term");
  if (!panel || panel.dataset.init) return;
  panel.dataset.init = "1";
  panel.innerHTML = `
    <div class="card term-card">
      <div class="card-head">
        <h3>BLE 终端</h3>
        <div class="row gap">
          <button class="btn ghost sm" data-act="term-clear">清屏</button>
          <button class="btn ghost sm" data-act="term-reconnect">重连</button>
        </div>
      </div>
      <div id="term-host" class="term-host"></div>
      <p class="hint">设备上的 root shell，走蓝牙传输（约 1–3 KB/s，别跑大输出命令）。点一下黑框再打字；5 分钟无操作会掉认证，重新验证即可。</p>
    </div>`;
  mountTerminal();
}

function mountTerminal() {
  const host = $("#term-host");
  if (!host) return;
  term = new Terminal({
    fontSize: 13,
    fontFamily: 'ui-monospace, "Cascadia Mono", Menlo, Consolas, monospace',
    cursorBlink: true,
    convertEol: false,
    scrollback: 1000,
    theme: {
      background: "#070b14",
      foreground: "#c9d4e5",
      cursor: "#5eead4",
      selectionBackground: "rgba(94,234,212,.25)",
    },
  });
  fitAddon = new FitAddon();
  term.loadAddon(fitAddon);
  term.open(host);
  requestAnimationFrame(() => fitAddon?.fit());

  term.onData((data) => {
    client.writeTerminal(data).catch((err) => toast(toErr(err), "err"));
  });
  term.onResize(({ rows, cols }) => {
    client.resizeTerminal(rows, cols).catch(() => undefined);
  });

  term.writeln("\x1b[2m正在连接设备终端…\x1b[0m");
  client
    .openTerminal()
    .then(async () => {
      // Give the backend a beat to bring the PTY up, then ask bash to redraw
      // its prompt. Without this the first prompt can be lost before BlueZ
      // has actually subscribed to our notifications.
      await new Promise((r) => setTimeout(r, 500));
      await client.resizeTerminal(term?.rows ?? 24, term?.cols ?? 80).catch(() => undefined);
      await client.writeTerminal("\x0c").catch(() => undefined);
      term?.writeln("\x1b[2m已连接。Ctrl-L 重画屏幕。\x1b[0m");
    })
    .catch((err) => term?.writeln(`\r\n\x1b[31m[连接失败] ${toErr(err)}\x1b[0m`));

  if (termPing) window.clearInterval(termPing);
  termPing = window.setInterval(() => {
    if (client.connected) client.pingTerminal().catch(() => undefined);
  }, 20000);
}

// ------------------------------------------------------------------ state

function updateStatusLine() {
  const el = $("#status-line");
  if (!el) return;
  const map: Record<number, { text: string; kind: string }> = {
    [STATUS.IDLE]: { text: "空闲", kind: "" },
    [STATUS.AUTH_OK]: { text: "认证成功", kind: "ok" },
    [STATUS.APPLYING]: { text: "正在应用配置…", kind: "busy" },
    [STATUS.WIFI_CONNECTED]: { text: "Wi-Fi 已连接", kind: "ok" },
    [STATUS.WIFI_FAILED]: { text: "Wi-Fi 连接失败", kind: "err" },
    [STATUS.AUTH_FAILED]: { text: "密码错误", kind: "err" },
    [STATUS.RATE_LIMITED]: { text: "尝试过多，已锁定 60 秒", kind: "err" },
    [STATUS.FORGOTTEN]: { text: "已忘记网络", kind: "ok" },
    [STATUS.HOTSPOT_ACTIVE]: { text: "热点已开启", kind: "ok" },
    [STATUS.WIFI_DISCONNECTED]: { text: "已断开 Wi-Fi", kind: "ok" },
    [STATUS.HOTSPOT_FAILED]: { text: "热点启动失败", kind: "err" },
  };
  const info = map[statusCode];
  if (!info || statusCode === STATUS.IDLE) {
    el.innerHTML = "";
    return;
  }
  el.innerHTML = `<span class="dot ${info.kind}"></span>${info.text}${statusMsg && statusCode !== STATUS.AUTH_OK ? ` · ${esc(statusMsg)}` : ""}`;
}

function setTab(next: Tab) {
  tab = next;
  document.querySelectorAll<HTMLElement>(".tab").forEach((el) => el.classList.toggle("active", el.dataset.tab === next));
  const panels: Record<Tab, string> = {
    wifi: "#panel-wifi",
    sys: "#panel-sys",
    hotspot: "#panel-hotspot",
    term: "#panel-term",
  };
  for (const [key, sel] of Object.entries(panels)) {
    const el = $(sel);
    if (el) el.hidden = key !== next;
  }
  if (next === "hotspot") ensureHotspot();
  if (next === "sys") {
    renderSysPanel();
    if (!sysinfo && !sysBusy) void loadSys();
    if (sysSub === "usb" && !usbStatus && !usbBusy) void loadUsb();
  }
  if (next === "term") {
    renderTermPanel();
    // The panel is only built once; re-fit after it becomes visible so xterm
    // doesn't stay at zero size, and re-subscribe after a reconnect.
    requestAnimationFrame(() => {
      fitAddon?.fit();
      term?.focus();
    });
    if (client.connected) {
      client
        .openTerminal()
        .then(() => client.resizeTerminal(term?.rows ?? 24, term?.cols ?? 80))
        .catch(() => undefined);
    }
  }
}

async function ensureHotspot(force = false) {
  if (hotspotLoaded && !force) {
    renderHotspotPanel();
    return;
  }
  try {
    hotspotCfg = await client.readHotspotConfig();
    hotspotLoaded = true;
  } catch {
    /* older firmware without hotspot-config */
  }
  renderHotspotPanel();
}

async function loadInitial() {
  try {
    wifi = await client.refreshWifiStatus();
    renderWifiPanel();
  } catch (err) {
    toast(toErr(err), "err");
  }
  try {
    saved = await client.listKnown();
    renderWifiPanel();
  } catch {
    /* ignore */
  }
}

async function refreshAll() {
  try {
    wifi = await client.refreshWifiStatus();
  } catch (err) {
    toast(toErr(err), "err");
  }
  try {
    saved = await client.listKnown();
  } catch {
    /* ignore */
  }
  renderWifiPanel();
}

// ----------------------------------------------------------------- actions

async function pickDevice() {
  try {
    setTopStatus("正在扫描…", "busy");
    await client.pickAndConnect();
    await tryDefaultAuth();
  } catch (err) {
    setTopStatus("未连接", "off");
    if (toErr(err) !== "没有选择设备") toast(toErr(err), "err");
  }
}

/** 连上设备后先用默认口令认证，成功就直接进控制台。 */
async function tryDefaultAuth() {
  if (!DEFAULT_PASSPHRASE) {
    renderAuth();
    return;
  }
  renderAuthBusy();
  try {
    const result = await client.authenticate(DEFAULT_PASSPHRASE);
    if (result === "ok") {
      passphrase = DEFAULT_PASSPHRASE;
      authed = true;
      renderDash();
      await loadInitial();
      return;
    }
    renderAuth(
      result === "locked"
        ? "设备已锁定 60 秒（输错太多次），请稍后再试"
        : `默认口令 ${DEFAULT_PASSPHRASE} 不对 —— 你改过设备密码的话，在下面输入你自己的`,
    );
  } catch (err) {
    renderAuth(`自动验证失败：${toErr(err)}`);
  }
}

async function doAuth(pass: string) {
  setTopStatus("正在验证…", "busy");
  const result = await client.authenticate(pass);
  if (result === "ok") {
    passphrase = pass;
    authed = true;
    renderDash();
    await loadInitial();
    return;
  }
  if (result === "locked") throw new BleError("试错次数过多，设备已锁定 60 秒");
  throw new BleError("密码不正确");
}

async function scanNetworks() {
  if (scanning) return;
  scanning = true;
  networks = [];
  renderWifiPanel();
  try {
    await client.scanWiFi((item) => {
      if (networks.some((n) => n.ssid === item.ssid)) return;
      networks.push(item);
      renderWifiPanel();
    });
    if (!networks.length) toast("没有扫描到网络", "info");
  } catch (err) {
    toast(toErr(err), "err");
  } finally {
    scanning = false;
    renderWifiPanel();
  }
}

function openConnectModal(item: ScanItem) {
  const hasSaved = saved.includes(item.ssid);
  const body = `
    <h3>连接 ${esc(item.ssid)}</h3>
    <p class="hint">${item.secured ? "输入这个 Wi-Fi 的密码，设备会用它上网。" : "这是一个开放网络。"}</p>
    <form data-form="join" class="stack">
      <input class="input" type="password" name="psk" placeholder="Wi-Fi 密码" ${hasSaved ? "" : item.secured ? "required" : ""} />
      ${hasSaved ? `<button type="button" class="btn ghost sm" data-act="join-saved">使用已保存的密码</button>` : ""}
      <div class="modal-actions">
        <button type="button" class="btn ghost" data-act="modal-cancel">取消</button>
        <button class="btn primary" type="submit">连接</button>
      </div>
    </form>
    <div class="modal-status" id="join-status"></div>`;
  openModal(body, (root) => {
    const form = root.querySelector("form")!;
    form.addEventListener("submit", (event) => {
      event.preventDefault();
      const psk = String(new FormData(form as HTMLFormElement).get("psk") ?? "");
      void joinNetwork(item, psk, root, form as HTMLFormElement);
    });
    root.querySelector<HTMLButtonElement>("[data-act=join-saved]")?.addEventListener("click", () => {
      void joinNetwork(item, "", root, form as HTMLFormElement);
    });
  });
}

async function joinNetwork(item: ScanItem, psk: string, root: HTMLElement, form: HTMLFormElement) {
  const status = root.querySelector<HTMLElement>("#join-status");
  const buttons = form.querySelectorAll<HTMLButtonElement>("button");
  buttons.forEach((b) => (b.disabled = true));
  if (status) status.innerHTML = `<span class="dot busy"></span>正在连接，最长约 40 秒…`;
  try {
    await client.connectWiFi(item.ssid, psk);
    closeModal();
    toast(`已连接到 ${item.ssid}`, "ok");
    await refreshAll();
  } catch (err) {
    if (status) status.innerHTML = `<span class="dot err"></span>${esc(toErr(err))}`;
    buttons.forEach((b) => (b.disabled = false));
  }
}

function confirmForget(ssid: string) {
  openModal(
    `<h3>忘记 ${esc(ssid)}？</h3>
     <p class="hint">设备会删除保存的密码；如果正在使用该网络，会同时断开。</p>
     <div class="modal-actions">
       <button class="btn ghost" data-act="modal-cancel">取消</button>
       <button class="btn danger" data-act="forget-confirm">忘记</button>
     </div>`,
    (root) => {
      root.querySelector("[data-act=forget-confirm]")?.addEventListener("click", async () => {
        try {
          await client.forgetWiFi(ssid);
          closeModal();
          toast("已忘记该网络", "ok");
          await refreshAll();
        } catch (err) {
          toast(toErr(err), "err");
        }
      });
    },
  );
}

function openModal(html: string, mount?: (root: HTMLElement) => void) {
  const root = $("#modal-root")!;
  root.innerHTML = `<div class="modal-backdrop"><div class="modal card" role="dialog" aria-modal="true">${html}</div></div>`;
  const backdrop = root.querySelector<HTMLElement>(".modal-backdrop")!;
  backdrop.addEventListener("click", (event) => {
    if (event.target === backdrop) closeModal();
  });
  mount?.(root);
  root.querySelector<HTMLInputElement>("input")?.focus();
}

function closeModal() {
  const root = $("#modal-root");
  if (root) root.innerHTML = "";
}

function showDisconnected() {
  setTopStatus("蓝牙已断开", "off");
  openModal(
    `<h3>蓝牙连接已断开</h3>
     <p class="hint">可能是距离过远、设备休眠，或另一台手机占用了蓝牙连接。</p>
     <div class="modal-actions">
       <button class="btn ghost" data-act="modal-cancel">关闭</button>
       <button class="btn primary" data-act="reconnect">重新连接</button>
     </div>`,
    (root) => {
      root.querySelector("[data-act=reconnect]")?.addEventListener("click", async () => {
        if (!client.device) return;
        try {
          await client.connect(client.device);
          closeModal();
          const candidate = passphrase || DEFAULT_PASSPHRASE;
          const result = candidate ? await client.authenticate(candidate) : "bad";
          if (result !== "ok") {
            authed = false;
            renderAuth("重新连接成功，但自动验证没过，请输入密码");
            return;
          }
          passphrase = candidate;
          authed = true;
          renderDash();
          await loadInitial();
        } catch (err) {
          toast(toErr(err), "err");
        }
      });
    },
  );
}

// ------------------------------------------------------------------ events

document.addEventListener("click", (event) => {
  const target = event.target as HTMLElement;
  const tabBtn = target.closest<HTMLElement>("[data-tab]");
  if (tabBtn) {
    setTab(tabBtn.dataset.tab as Tab);
    return;
  }
  const subBtn = target.closest<HTMLElement>("[data-subtab]");
  if (subBtn) {
    sysSub = subBtn.dataset.subtab as SysTab;
    renderSysPanel();
    if (!sysinfo && !sysBusy) void loadSys();
    if (sysSub === "usb" && !usbStatus && !usbBusy) void loadUsb();
    return;
  }
  const el = target.closest<HTMLElement>("[data-act]");
  if (!el) return;
  const act = el.dataset.act!;
  const ssid = el.dataset.ssid ?? "";

  switch (act) {
    case "pick":
      void pickDevice();
      break;
    case "refresh":
    case "refresh-saved":
      void refreshAll();
      break;
    case "ble-disconnect":
      void client.disconnect();
      passphrase = "";
      authed = false;
      wifi = null;
      networks = [];
      saved = [];
      renderConnect();
      break;
    case "scan":
      void scanNetworks();
      break;
    case "sys-refresh":
      void loadSys();
      break;
    case "svc-all":
      void toggleServicesAll();
      break;
    case "svc": {
      const svc = el.dataset.svc as "start" | "stop" | "restart" | "enable" | "disable";
      const unit = el.dataset.unit ?? "";
      if (unit) void runServiceAction(svc, unit);
      break;
    }
    case "usb-refresh":
      void loadUsb();
      break;
    case "usb-mode": {
      const mode = Number(el.dataset.mode ?? 0);
      if (mode === 4) confirmUsbHost();
      else if (mode) void switchUsbMode(mode);
      break;
    }
    case "net": {
      const item = networks.find((n) => n.ssid === ssid);
      if (item) openConnectModal(item);
      break;
    }
    case "disconnect":
      void (async () => {
        try {
          await client.disconnectWiFi();
          toast("已断开 Wi-Fi", "ok");
          await refreshAll();
        } catch (err) {
          toast(toErr(err), "err");
        }
      })();
      break;
    case "forget-cur":
      if (wifi?.ssid) confirmForget(wifi.ssid);
      break;
    case "saved-connect":
      void (async () => {
        const status = $("#status-line");
        try {
          if (status) status.innerHTML = `<span class="dot busy"></span>正在连接 ${esc(ssid)}…`;
          await client.connectWiFi(ssid, "");
          toast(`已连接到 ${ssid}`, "ok");
          await refreshAll();
        } catch (err) {
          toast(toErr(err), "err");
        }
      })();
      break;
    case "saved-forget":
      confirmForget(ssid);
      break;
    case "modal-cancel":
      closeModal();
      break;
    case "hotspot-start":
      void (async () => {
        const ssidInput = $("#hs-ssid") as HTMLInputElement | null;
        const pskInput = $("#hs-psk") as HTMLInputElement | null;
        const autoInput = $("#hs-autostart") as HTMLInputElement | null;
        const status = $("#hs-status");
        const ssid = ssidInput?.value.trim() ?? "";
        const psk = pskInput?.value ?? "";
        if (!ssid) {
          toast("请填写热点名称", "err");
          return;
        }
        if (psk && (psk.length < 8 || psk.length > 63)) {
          toast("热点密码需要 8–63 位", "err");
          return;
        }
        if (status) status.innerHTML = `<span class="dot busy"></span>正在启动热点…`;
        try {
          await client.setHotspotAutostart(Boolean(autoInput?.checked));
          await client.startHotspot(ssid, psk);
          toast("热点已开启", "ok");
          await refreshAll();
          renderHotspotPanel();
        } catch (err) {
          if (status) status.innerHTML = `<span class="dot err"></span>${esc(toErr(err))}`;
        }
      })();
      break;
    case "term-clear":
      term?.clear();
      break;
    case "term-reconnect":
      void (async () => {
        try {
          await client.openTerminal();
          await client.resizeTerminal(term?.rows ?? 24, term?.cols ?? 80);
          await client.writeTerminal("\x0c");
          term?.focus();
          toast("终端已重连", "ok");
        } catch (err) {
          toast(toErr(err), "err");
        }
      })();
      break;
    default:
      break;
  }
});

document.addEventListener("submit", (event) => {
  const form = event.target as HTMLFormElement;
  if (form.dataset.form !== "auth") return;
  event.preventDefault();
  const pass = String(new FormData(form).get("pass") ?? "");
  void (async () => {
    try {
      await doAuth(pass);
    } catch (err) {
      toast(toErr(err), "err");
      setTopStatus("已连接设备", "busy");
    }
  })();
});

document.addEventListener("change", (event) => {
  const input = event.target as HTMLInputElement;
  if (input.id !== "hs-autostart") return;
  void client.setHotspotAutostart(input.checked).catch((err) => toast(toErr(err), "err"));
});

client.addEventListener("status", (event) => {
  const detail = (event as CustomEvent<StatusEvent>).detail;
  statusCode = detail.code;
  statusMsg = detail.message;
  updateStatusLine();
  const sub = $("#dev-sub");
  if (sub) sub.textContent = `蓝牙已连接 · ${detail.code === STATUS.AUTH_OK ? "已认证" : "就绪"}`;
});

client.addEventListener("wifi", (event) => {
  wifi = (event as CustomEvent<WifiStatus>).detail;
  if (tab === "wifi") renderWifiPanel();
  if (tab === "hotspot") renderHotspotPanel();
});

// Terminal output from the device's PTY.
client.addEventListener("term", (event) => {
  const bytes = (event as CustomEvent<Uint8Array>).detail;
  term?.write(bytes);
});

client.addEventListener("disconnected", () => {
  authed = false;
  sysinfo = null;
  services = [];
  usbStatus = null;
  setTopStatus("蓝牙已断开", "off");
  if ($("#panel-wifi")) showDisconnected();
  else renderConnect();
});

window.addEventListener("resize", () => fitAddon?.fit());

// Keep the authenticated session alive: the backend expires it after 300 s
// without an authenticated write.
window.setInterval(() => {
  if (authed && client.connected && passphrase) {
    void client.authenticate(passphrase).catch(() => undefined);
  }
}, 240000);

// ------------------------------------------------------------------ boot

if (!ProvisionClient.available()) {
  $("#main")!.innerHTML = `<section class="card hero"><h1>浏览器不支持蓝牙</h1>
    <p class="lead">当前浏览器没有 Web Bluetooth。请用 Chrome / Edge（桌面或 Android），iOS 请安装 Bluefy / WebBLE 浏览器后再打开本页。</p></section>`;
} else {
  renderConnect();
}
