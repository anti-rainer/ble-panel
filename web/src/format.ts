/** Small formatting helpers shared by the panels. */

export const esc = (s: string) =>
  s.replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c] as string);

export const kbToMb = (kb: number) => (kb / 1024).toFixed(0);

export const pctOf = (used: number, total: number) =>
  total > 0 ? Math.round((used / total) * 100) : 0;

export function humanUptime(secs: number): string {
  if (!secs) return "—";
  const d = Math.floor(secs / 86400);
  const h = Math.floor((secs % 86400) / 3600);
  const m = Math.floor((secs % 3600) / 60);
  if (d) return `${d} 天 ${h} 小时`;
  if (h) return `${h} 小时 ${m} 分`;
  return `${m} 分`;
}

export function bar(percent: number, tone: "ok" | "warn" | "danger"): string {
  const cls = percent >= 90 ? "danger" : percent >= 75 ? "warn" : tone;
  return `<span class="bar"><i class="${cls}" style="width:${Math.min(100, Math.max(0, percent))}%"></i></span>`;
}

export function humanBytes(kb: number): string {
  if (kb >= 1024 * 1024) return `${(kb / 1024 / 1024).toFixed(1)} GB`;
  if (kb >= 1024) return `${(kb / 1024).toFixed(0)} MB`;
  return `${kb} KB`;
}
