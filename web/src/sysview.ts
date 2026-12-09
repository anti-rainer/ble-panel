/**
 * Pure renderer for the "系统" panel and the systemd service list.
 *
 * Kept free of DOM and app state so the layout can be rendered (and visually
 * checked) with canned data — see preview-sys.html during development.
 */

import type { ServiceUnit, SysInfo } from "./ble";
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

export function sysDetailHtml(s: SysInfo, units: ServiceUnit[], opts: SysViewOptions): string {
  const memUsed = Math.max(0, s.mem.t - s.mem.a);
  const memPct = pctOf(memUsed, s.mem.t);
  const swapUsed = Math.max(0, s.swap.t - s.swap.f);
  const swapPct = pctOf(swapUsed, s.swap.t);
  const diskPct = pctOf(s.disk.u, s.disk.t);
  const tempTone = s.cpu.temp >= 70 ? "danger" : s.cpu.temp >= 60 ? "warn" : "ok";

  return `
    <div class="card">
      <div class="card-head">
        <h3>设备信息</h3>
        <button class="btn ghost sm" data-act="sys-refresh" ${opts.busy ? "disabled" : ""}>${opts.busy ? "读取中…" : "刷新"}</button>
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
    </div>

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
    </div>

    ${servicesCard(units, opts)}`;
}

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
