/**
 * Pure renderers for the "系统" tab and its four sub-tabs.
 *
 * Kept free of DOM and app state so the layout can be rendered (and visually
 * checked) with canned data.
 */

import type { ServiceUnit, SysInfo, UsbStatus } from "./ble";
import { bar, esc, kbToMb, pctOf, humanUptime } from "./format";

export interface SysViewOptions {
  busy: boolean;
  busyUnit: string;
  all: boolean;
}

export function unitLabel(unit: string): string {
  return unit.replace(/\.service$/, "").replace(/\.mount$/, "");
}

export function unitTone(u: ServiceUnit): string {
  if (u.a === "active") return "ok";
  if (u.a === "failed") return "danger";
  if (u.a === "activating") return "warn";
  return "off";
}

// ---------------------------------------------------------------- 设备

export function deviceCardHtml(s: SysInfo, busy: boolean): string {
  return `
    <div class="card">
      <div class="card-head">
        <h3>设备信息</h3>
        <button class="btn ghost sm" data-act="sys-refresh" ${busy ? "disabled" : ""}>${busy ? "读取中…" : "刷新"}</button>
      </div>
      <div class="kv-grid">
        <div><span>主机名</span><b>${esc(s.host)}</b></div>
        <div><span>型号</span><b>${esc(s.model || "—")}</b></div>
        <div><span>SoC</span><b>${esc(s.soc || "—")}</b></div>
        <div><span>系统</span><b>${esc(s.os)}</b></div>
        <div><span>内核</span><b>${esc(s.kernel)}</b></div>
        <div><span>架构</span><b>${esc(s.arch)}</b></div>
        <div><span>运行时长</span><b>${humanUptime(s.uptime)}</b></div>
        <div><span>蓝牙地址</span><b>${esc(s.bt.addr || "—")}</b></div>
        ${s.mid ? `<div class="wide"><span>machine-id</span><b class="mono">${esc(s.mid)}</b></div>` : ""}
        ${s.build ? `<div class="wide"><span>内核构建</span><b class="mono small">${esc(s.build)}</b></div>` : ""}
      </div>
    </div>`;
}

// ---------------------------------------------------------------- 资源

export function resourceCardHtml(s: SysInfo): string {
  const memUsed = Math.max(0, s.mem.t - s.mem.a);
  const memPct = pctOf(memUsed, s.mem.t);
  const swapUsed = Math.max(0, s.swap.t - s.swap.f);
  const swapPct = pctOf(swapUsed, s.swap.t);
  const diskPct = pctOf(s.disk.u, s.disk.t);
  const tempTone = s.cpu.temp >= 70 ? "danger" : s.cpu.temp >= 60 ? "warn" : "ok";

  return `
    <div class="card">
      <div class="card-head"><h3>资源</h3>
        <span class="chip ${tempTone}">CPU ${s.cpu.temp >= 0 ? s.cpu.temp + "°C" : "—"}</span>
      </div>
      <div class="res-row"><span>CPU</span><b>${s.cpu.n} 核</b><span class="muted small">负载 ${s.cpu.load.join(" / ")}</span></div>
      <div class="res-row"><span>内存</span><b>${kbToMb(memUsed)} / ${kbToMb(s.mem.t)} MB</b><span class="muted small">${memPct}%</span></div>
      ${bar(memPct, "ok")}
      <div class="res-row"><span>交换</span><b>${kbToMb(swapUsed)} / ${kbToMb(s.swap.t)} MB</b><span class="muted small">${swapPct}%</span></div>
      ${bar(swapPct, "warn")}
      <div class="res-row"><span>磁盘 /</span><b>${kbToMb(s.disk.u)} / ${kbToMb(s.disk.t)} MB</b><span class="muted small">${diskPct}%</span></div>
      ${bar(diskPct, "ok")}
      ${
        s.thermal.length
          ? `<div class="thermal-list">${s.thermal
              .map(
                (t) =>
                  `<span class="thermal ${t.t >= 70 ? "danger" : t.t >= 60 ? "warn" : ""}">${esc(t.z.replace(/-thermal$/, ""))} ${t.t}°C</span>`,
              )
              .join("")}</div>`
          : ""
      }
      ${
        s.net.length
          ? `<div class="net-list-mini">${s.net
              .map(
                (n) =>
                  `<span class="net-chip ${n.s === "UP" ? "up" : ""}"><b>${esc(n.n)}</b> ${esc(n.ip)} <i>${esc(n.s)}</i></span>`,
              )
              .join("")}</div>`
          : ""
      }
    </div>`;
}

// ---------------------------------------------------------------- 服务

export function servicesCard(units: ServiceUnit[], opts: SysViewOptions): string {
  const rows = units
    .slice()
    .sort((a, b) => {
      const rank = (u: ServiceUnit) => (u.a === "active" ? 0 : u.a === "failed" ? 1 : 2);
      return rank(a) - rank(b) || a.n.localeCompare(b.n);
    })
    .map((u) => {
      const busy = opts.busyUnit === u.n;
      const active = u.a === "active";
      const enabled = u.e.startsWith("enabled");
      const ban = u.p || u.n === "btprovd.service";
      return `<li class="svc ${active ? "on" : ""}">
        <span class="dot ${unitTone(u)}"></span>
        <span class="svc-name" title="${esc(u.n)}">${esc(unitLabel(u.n))}</span>
        <span class="svc-meta"><span class="chip tiny ${enabled ? "ok" : ""}">${esc(u.e)}</span></span>
        <span class="svc-actions">
          ${
            busy
              ? `<span class="dot busy"></span>`
              : `<button class="icon-btn" data-act="svc" data-svc="${active ? "stop" : "start"}" data-unit="${esc(u.n)}" title="${active ? "停止" : "启动"}" ${ban ? "disabled" : ""}>${active ? "■" : "▶"}</button>
                 <button class="icon-btn" data-act="svc" data-svc="restart" data-unit="${esc(u.n)}" title="重启" ${ban ? "disabled" : ""}>⟳</button>
                 <button class="icon-btn" data-act="svc" data-svc="${enabled ? "disable" : "enable"}" data-unit="${esc(u.n)}" title="${enabled ? "取消开机自启" : "开机自启"}" ${ban ? "disabled" : ""}>${enabled ? "◉" : "○"}</button>`
          }
        </span>
      </li>`;
    })
    .join("");

  return `<div class="card">
    <div class="card-head">
      <h3>服务 <span class="muted small">${units.length}${opts.all ? "（全部）" : "（运行中 / 自启）"}</span></h3>
      <div class="row gap">
        <button class="btn ghost sm" data-act="svc-all">${opts.all ? "只看运行中" : "显示全部"}</button>
        <button class="btn ghost sm" data-act="sys-refresh" ${opts.busy ? "disabled" : ""}>刷新</button>
      </div>
    </div>
    ${units.length ? `<ul class="svc-list">${rows}</ul>` : `<p class="muted empty">没有服务数据</p>`}
    <p class="hint">灰色按钮的是受保护单元（蓝牙栈、dbus、btprovd），不提供一键停用。</p>
  </div>`;
}

// ---------------------------------------------------------------- USB

const MODE_LABEL: Record<string, string> = {
  rndis: "RNDIS",
  ncm: "NCM",
  both: "RNDIS + NCM",
  host: "USB Host",
  none: "无网络功能",
  device: "Device",
};

const MODE_HINT: Record<string, string> = {
  rndis: "只做 RNDIS：Windows 免驱，Linux/macOS 需要 usb-rndis 驱动",
  ncm: "只做 NCM：Linux / macOS 原生，Windows 10+ 免驱",
  both: "两个都开：兼容性最好，主机占用两个网卡",
  host: "USB Host：设备反过来当主机（接 U 盘/网卡），本机会失去控制通道",
};

export function usbCardHtml(u: UsbStatus | null, busy: boolean): string {
  if (!u) {
    return `<div class="card"><div class="auth-busy"><span class="dot busy"></span>正在读取 USB 状态…</div></div>`;
  }

  const modeLabel = MODE_LABEL[u.mode] ?? u.mode;
  const nets = u.nets.length
    ? u.nets
        .map(
          (n) =>
            `<span class="net-chip ${n.up ? "up" : ""}"><b>${esc(n.n)}</b> ${esc(n.ip)} <i>${n.up ? "up" : "down"}</i></span>`,
        )
        .join("")
    : `<span class="muted small">当前没有 USB 网络接口</span>`;

  const options: Array<{ code: number; key: string; label: string; icon: string; tone: string }> = [
    { code: 1, key: "rndis", label: "RNDIS", icon: "🪟", tone: "" },
    { code: 2, key: "ncm", label: "NCM", icon: "🐧", tone: "" },
    { code: 3, key: "both", label: "双模", icon: "🔀", tone: "" },
    { code: 4, key: "host", label: "USB Host", icon: "🔌", tone: "warn" },
  ];

  const buttons = options
    .map((o) => {
      const current = u.mode === o.key;
      return `<button class="mode-btn ${current ? "active" : ""} ${o.tone}"
                data-act="usb-mode" data-mode="${o.code}"
                ${busy ? "disabled" : ""} title="${esc(MODE_HINT[o.key] ?? "")}">
        <span class="mode-icon">${o.icon}</span>
        <span class="mode-label">${o.label}</span>
        ${current ? '<span class="mode-now">当前</span>' : ""}
      </button>`;
    })
    .join("");

  return `
    <div class="card">
      <div class="card-head">
        <h3>USB 状态</h3>
        <span class="chip ${u.mode === "host" ? "warn" : "ok"}">${esc(modeLabel)}</span>
      </div>
      <div class="kv-grid">
        <div><span>当前模式</span><b>${esc(modeLabel)}</b></div>
        <div><span>重启后保持</span><b>${esc(MODE_LABEL[u.saved] ?? u.saved ?? "未设置")}</b></div>
        <div><span>端口角色</span><b>${esc(u.role || "—")}</b></div>
        <div><span>UDC</span><b>${esc(u.udc || "未绑定")}</b></div>
        <div><span>链路状态</span><b>${esc(u.state || "—")}</b></div>
        <div><span>速率</span><b>${esc(u.speed || "—")}</b></div>
        <div class="wide"><span>功能</span><b class="mono small">${u.functions.length ? esc(u.functions.join(" · ")) : "—"}</b></div>
      </div>
      <div class="net-list-mini">${nets}</div>
    </div>

    <div class="card">
      <div class="card-head">
        <h3>切换模式</h3>
        <button class="btn ghost sm" data-act="usb-refresh" ${busy ? "disabled" : ""}>${busy ? "执行中…" : "刷新"}</button>
      </div>
      <div class="mode-grid">${buttons}</div>
      <p class="hint">
        切换会让 USB 重新枚举：SSH / 本机网卡会瞬断几秒，**蓝牙不受影响**。
        选中的模式会写入设备并<strong>重启后保持</strong>。
      </p>
      <p class="hint danger-hint">
        选 <strong>USB Host</strong> 后设备变成 USB 主机，本机将无法再通过网络访问它 ——
        只能靠这个蓝牙页面。从 Host 切回来通常需要设备重启一次（页面会提示）。
      </p>
    </div>`;
}
