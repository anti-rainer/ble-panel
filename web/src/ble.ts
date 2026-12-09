/**
 * Web Bluetooth client for the bt-provision GATT server running on the
 * JZ02 / MSM8916 4G Wi-Fi dongle.
 *
 * Wire protocol (little-endian, raw bytes):
 *   auth            write  passphrase (UTF-8, no newline)
 *   wifi-ssid       write  SSID (UTF-8)
 *   wifi-psk        write  PSK (UTF-8); empty clears so the backend can
 *                          autofill the saved PSK for that SSID
 *   apply           write  any byte -> nmcli connection up
 *   scan            write  any byte -> stream results on scan-results
 *   scan-results    notify [flags][signal][secured][len][ssid...]
 *                          flags bit0 = end-of-list, bit1 = error
 *   status          notify [status][0][message...]
 *   wifi-status     notify [connected][slen][ssid][ilen][ip][mode?]
 *   known-networks  notify same framing as scan-results (one per SSID)
 *   forget          write  SSID
 *   wifi-disconnect write  any byte
 *   hotspot-*       write  SSID / PSK / enable byte / autostart byte
 *   hotspot-config  read   [autostart][slen][ssid][plen][psk]
 *   term-stdin      write  raw bytes
 *   term-stdout     notify raw bytes
 *   term-ctrl       write  0x01 rows cols | 0x02 keepalive
 */

const C = (id: string) => `c0de20${id}-0000-1000-8000-00805f9b34fb`;

export const UUID = {
  service: C("00"),
  auth: C("01"),
  ssid: C("02"),
  psk: C("03"),
  scan: C("04"),
  scanResults: C("05"),
  apply: C("06"),
  status: C("07"),
  info: C("08"),
  wifiStatus: C("09"),
  knownNets: C("0a"),
  forget: C("0b"),
  termIn: C("0c"),
  termOut: C("0d"),
  termCtrl: C("0e"),
  hotspotSsid: C("0f"),
  hotspotPsk: C("10"),
  hotspotEnable: C("11"),
  hotspotAutostart: C("12"),
  wifiDisconnect: C("13"),
  hotspotConfig: C("14"),
  sysinfo: C("15"),
  services: C("16"),
  svcControl: C("17"),
  usb: C("18"),
  usbControl: C("19"),
} as const;

type CharKey = Exclude<keyof typeof UUID, "service">;

export interface WifiStatus {
  connected: boolean;
  ssid: string;
  ip: string;
  hotspot: boolean;
}

export interface ScanItem {
  ssid: string;
  signal: number;
  secured: boolean;
}

export interface StatusEvent {
  code: number;
  message: string;
}

export interface SysInfo {
  host: string;
  model: string;
  soc: string;
  os: string;
  kernel: string;
  build: string;
  arch: string;
  uptime: number;
  cpu: { n: number; part: string; load: [string, string, string]; temp: number };
  mem: { t: number; a: number; f: number; c: number; b: number };
  swap: { t: number; f: number };
  disk: { t: number; u: number; a: number };
  thermal: Array<{ z: string; t: number }>;
  bt: { addr: string };
  mid: string;
  net: Array<{ n: string; s: string; ip: string }>;
}

export interface ServiceUnit {
  n: string;
  a: string;
  s: string;
  e: string;
  d: string;
  p: boolean;
}

export interface ServiceList {
  all: boolean;
  units: ServiceUnit[];
}

export const SVC = {
  START: 1,
  STOP: 2,
  RESTART: 3,
  ENABLE: 4,
  DISABLE: 5,
} as const;

export const USB_MODES = {
  RNDIS: 1,
  NCM: 2,
  BOTH: 3,
  HOST: 4,
  DEVICE: 5,
} as const;

export interface UsbStatus {
  mode: string;
  saved: string;
  role: string;
  udc: string;
  speed: string;
  state: string;
  functions: string[];
  nets: Array<{ n: string; ip: string; up: boolean }>;
  caps: { rndis: boolean; ncm: boolean; host: boolean };
}

interface ScanPacket extends ScanItem {
  flags: number;
  end: boolean;
  error: boolean;
}

export interface HotspotConfig {
  autostart: boolean;
  ssid: string;
  psk: string;
}

export const STATUS = {
  IDLE: 0,
  AUTH_OK: 1,
  APPLYING: 2,
  WIFI_CONNECTED: 3,
  WIFI_FAILED: 4,
  AUTH_FAILED: 6,
  RATE_LIMITED: 7,
  FORGOTTEN: 8,
  HOTSPOT_ACTIVE: 9,
  WIFI_DISCONNECTED: 10,
  HOTSPOT_FAILED: 11,
  SERVICE_OK: 12,
  SERVICE_FAILED: 13,
  USB_OK: 14,
  USB_FAILED: 15,
} as const;

export class BleError extends Error {
  constructor(message: string, readonly code?: number) {
    super(message);
    this.name = "BleError";
  }
}

const delay = (ms: number) => new Promise<void>((r) => setTimeout(r, ms));

function toBytes(dv: DataView): Uint8Array {
  return new Uint8Array(dv.buffer, dv.byteOffset, dv.byteLength);
}

function parseWifi(bytes: Uint8Array): WifiStatus {
  let i = 0;
  const connected = (bytes[i++] ?? 0) === 1;
  const slen = bytes[i++] ?? 0;
  const ssid = new TextDecoder().decode(bytes.subarray(i, i + slen));
  i += slen;
  const ilen = bytes[i++] ?? 0;
  const ip = new TextDecoder().decode(bytes.subarray(i, i + ilen));
  i += ilen;
  const hotspot = i < bytes.length ? bytes[i] === 1 : false;
  return { connected, ssid, ip, hotspot };
}

function parseScan(bytes: Uint8Array): ScanPacket {
  const flags = bytes[0] ?? 0;
  const signal = bytes[1] ?? 0;
  const secured = (bytes[2] ?? 0) === 1;
  const len = bytes[3] ?? 0;
  const ssid = new TextDecoder().decode(bytes.subarray(4, 4 + len));
  return { flags, signal, secured, ssid, end: (flags & 1) !== 0, error: (flags & 2) !== 0 };
}

function parseHotspot(bytes: Uint8Array): HotspotConfig {
  let i = 0;
  const autostart = (bytes[i++] ?? 0) === 1;
  const slen = bytes[i++] ?? 0;
  const ssid = new TextDecoder().decode(bytes.subarray(i, i + slen));
  i += slen;
  const plen = bytes[i++] ?? 0;
  const psk = new TextDecoder().decode(bytes.subarray(i, i + plen));
  return { autostart, ssid, psk };
}

interface StatusWaiter {
  codes: number[];
  resolve: (code: number) => void;
  reject: (err: Error) => void;
  timer: number;
}

export class ProvisionClient extends EventTarget {
  device: BluetoothDevice | null = null;
  connected = false;
  lastMessage = "";

  private chars = new Map<CharKey, BluetoothRemoteGATTCharacteristic>();
  private enc = new TextEncoder();
  private listeners = new Set<CharKey>();
  private statusWaiters: StatusWaiter[] = [];
  /** Serialises GATT writes: the stack rejects overlapping operations. */
  private writeChain: Promise<void> = Promise.resolve();
  /** In-flight chunked JSON transfers (sysinfo / services). */
  private streams = new Map<
    CharKey,
    {
      chunks: Uint8Array[];
      timer: number;
      resolve: (out: Uint8Array) => void;
      reject: (err: Error) => void;
    }
  >();

  static available(): boolean {
    return typeof navigator !== "undefined" && "bluetooth" in navigator;
  }

  get deviceName(): string {
    return this.device?.name || "4G-wifi";
  }

  /** Opens the browser's Bluetooth chooser and connects to the selected device. */
  async pickAndConnect(): Promise<void> {
    if (!ProvisionClient.available()) {
      throw new BleError("当前浏览器不支持 Web Bluetooth，请使用 Chrome / Edge（桌面或 Android）");
    }
    let device: BluetoothDevice;
    try {
      device = await navigator.bluetooth.requestDevice({
        filters: [{ services: [UUID.service] }],
        optionalServices: [UUID.service],
      });
    } catch (err) {
      if (err instanceof DOMException && err.name === "NotFoundError") {
        throw new BleError("没有选择设备");
      }
      throw translate(err);
    }
    await this.connect(device);
  }

  async connect(device: BluetoothDevice, attempt = 1): Promise<void> {
    this.device = device;
    device.addEventListener("gattserverdisconnected", this.onDisconnected);
    let server: BluetoothRemoteGATTServer | undefined;
    try {
      server = await device.gatt?.connect();
    } catch (err) {
      throw translate(err);
    }
    if (!server) throw new BleError("无法建立 GATT 连接（设备可能已被其它手机占用）");

    let service: BluetoothRemoteGATTService;
    try {
      service = await server.getPrimaryService(UUID.service);
    } catch (err) {
      // 系统蓝牙栈有时会拿上一次的旧服务缓存应答（设备重启过 GATT 后尤其明显），
      // 表现为“连上了但找不到服务”。断开重连一次通常就能拿到新的服务表。
      if (attempt < 3) {
        device.gatt?.disconnect();
        await delay(700);
        return this.connect(device, attempt + 1);
      }
      throw new BleError("设备上没有找到 410 配置服务，请确认设备已开机并在附近", 0);
    }

    this.chars.clear();
    this.listeners.clear();
    for (const key of Object.keys(UUID) as Array<keyof typeof UUID>) {
      if (key === "service") continue;
      try {
        this.chars.set(key, await service.getCharacteristic(UUID[key]));
      } catch {
        // Not every firmware build exposes every characteristic; ignore missing ones.
      }
    }

    // 特征拿到一半（系统缓存了不完整的服务表）时，同样重连一次再说。
    if (this.chars.size < 20 && attempt < 3) {
      device.gatt?.disconnect();
      await delay(700);
      return this.connect(device, attempt + 1);
    }

    this.connected = true;
    this.dispatchEvent(new Event("connected"));

    await this.subscribe("status");
    await this.subscribe("wifiStatus");
    // Let the initial (cached) status notification land before the caller
    // starts waiting on a fresh auth result.
    await delay(250);
  }

  async disconnect(): Promise<void> {
    this.device?.gatt?.disconnect();
    this.connected = false;
  }

  private onDisconnected = () => {
    this.connected = false;
    this.chars.clear();
    this.listeners.clear();
    this.dispatchEvent(new Event("disconnected"));
  };

  private require(key: CharKey): BluetoothRemoteGATTCharacteristic {
    const ch = this.chars.get(key);
    if (!ch) throw new BleError("设备未连接或该功能不受固件支持");
    return ch;
  }

  private async subscribe(key: CharKey): Promise<void> {
    const ch = this.require(key);
    if (!this.listeners.has(key)) {
      ch.addEventListener("characteristicvaluechanged", (event) => {
        const target = event.target as BluetoothRemoteGATTCharacteristic;
        if (!target.value) return;
        this.handleValue(key, toBytes(target.value));
      });
      this.listeners.add(key);
    }
    await ch.startNotifications();
  }

  private handleValue(key: CharKey, bytes: Uint8Array): void {
    switch (key) {
      case "status": {
        const code = bytes[0] ?? 0;
        const message = new TextDecoder().decode(bytes.subarray(2));
        this.lastMessage = message;
        this.dispatchEvent(new CustomEvent<StatusEvent>("status", { detail: { code, message } }));
        this.settleStatus(code);
        break;
      }
      case "wifiStatus":
        this.dispatchEvent(new CustomEvent<WifiStatus>("wifi", { detail: parseWifi(bytes) }));
        break;
      case "scanResults":
        this.dispatchEvent(new CustomEvent<ScanPacket>("scan", { detail: parseScan(bytes) }));
        break;
      case "knownNets":
        this.dispatchEvent(new CustomEvent<ScanPacket>("known", { detail: parseScan(bytes) }));
        break;
      case "termOut":
        this.dispatchEvent(new CustomEvent<Uint8Array>("term", { detail: bytes }));
        break;
      case "sysinfo":
      case "services":
      case "usb":
        // Every chunked-JSON characteristic must be listed here, otherwise the
        // notifications are dropped and the awaiting stream times out.
        this.feedStream(key, bytes);
        break;
      default:
        break;
    }
  }

  /** Chunked JSON stream: [flags][payload...], flags bit0 = last chunk. */
  private feedStream(key: CharKey, bytes: Uint8Array): void {
    const stream = this.streams.get(key);
    if (!stream) return;
    if (bytes.length > 1) stream.chunks.push(bytes.slice(1));
    if ((bytes[0] ?? 0) & 1) {
      this.streams.delete(key);
      window.clearTimeout(stream.timer);
      let total = 0;
      for (const c of stream.chunks) total += c.length;
      const out = new Uint8Array(total);
      let off = 0;
      for (const c of stream.chunks) {
        out.set(c, off);
        off += c.length;
      }
      stream.resolve(out);
    }
  }

  private beginStream(key: CharKey, timeoutMs: number): Promise<Uint8Array> {
    return new Promise<Uint8Array>((resolve, reject) => {
      const timer = window.setTimeout(() => {
        this.streams.delete(key);
        reject(new BleError("读取设备数据超时"));
      }, timeoutMs);
      this.streams.set(key, { chunks: [], timer, resolve, reject });
    });
  }

  private settleStatus(code: number): void {
    const waiter = this.statusWaiters.find((w) => w.codes.includes(code));
    if (!waiter) return;
    window.clearTimeout(waiter.timer);
    this.statusWaiters = this.statusWaiters.filter((w) => w !== waiter);
    waiter.resolve(code);
  }

  private waitStatus(codes: number[], timeoutMs: number): Promise<number> {
    return new Promise<number>((resolve, reject) => {
      const waiter: StatusWaiter = {
        codes,
        resolve,
        reject,
        timer: window.setTimeout(() => {
          this.statusWaiters = this.statusWaiters.filter((w) => w !== waiter);
          reject(new BleError("等待设备响应超时", 0));
        }, timeoutMs),
      };
      this.statusWaiters.push(waiter);
    });
  }

  private async write(key: CharKey, data: string | Uint8Array): Promise<void> {
    const ch = this.require(key);
    let bytes: Uint8Array;
    if (typeof data === "string") {
      // The C side receives a NUL-terminated copy; a zero-length string and a
      // single 0x00 byte both end up as "".
      bytes = data.length === 0 ? new Uint8Array([0]) : this.enc.encode(data);
    } else {
      bytes = data;
    }
    try {
      await ch.writeValueWithResponse(bytes);
    } catch (err) {
      throw translate(err);
    }
  }

  // ---------------------------------------------------------------- auth

  async authenticate(passphrase: string): Promise<"ok" | "bad" | "locked"> {
    const waiter = this.waitStatus([STATUS.AUTH_OK, STATUS.AUTH_FAILED, STATUS.RATE_LIMITED], 10000);
    await this.write("auth", passphrase);
    const code = await waiter;
    if (code === STATUS.AUTH_OK) return "ok";
    if (code === STATUS.RATE_LIMITED) return "locked";
    return "bad";
  }

  // ---------------------------------------------------------------- wifi

  async refreshWifiStatus(): Promise<WifiStatus> {
    const ch = this.require("wifiStatus");
    const value = await ch.readValue();
    const status = parseWifi(toBytes(value));
    this.dispatchEvent(new CustomEvent<WifiStatus>("wifi", { detail: status }));
    return status;
  }

  async scanWiFi(onItem: (item: ScanItem) => void, timeoutMs = 30000): Promise<void> {
    await this.subscribe("scanResults");
    await new Promise<void>((resolve, reject) => {
      let done = false;
      const timer = window.setTimeout(() => finish(new BleError("扫描超时，请重试")), timeoutMs);
      const onPacket = (event: Event) => {
        const packet = (event as CustomEvent<ScanPacket>).detail;
        if (packet.end) {
          finish(packet.error ? new BleError("设备扫描失败") : null);
          return;
        }
        if (packet.ssid) onItem({ ssid: packet.ssid, signal: packet.signal, secured: packet.secured });
      };
      const finish = (err: Error | null) => {
        if (done) return;
        done = true;
        window.clearTimeout(timer);
        this.removeEventListener("scan", onPacket);
        if (err) reject(err);
        else resolve();
      };
      this.addEventListener("scan", onPacket);
      this.write("scan", new Uint8Array([1])).catch((err) => finish(translate(err)));
    });
  }

  /**
   * Connect wlan0 to a network. Pass an empty `psk` to let the backend reuse
   * the saved PSK for that SSID.
   */
  async connectWiFi(ssid: string, psk: string): Promise<void> {
    await this.write("ssid", ssid);
    await this.write("psk", psk);
    const waiter = this.waitStatus([STATUS.WIFI_CONNECTED, STATUS.WIFI_FAILED], 60000);
    await this.write("apply", new Uint8Array([1]));
    const code = await waiter;
    if (code !== STATUS.WIFI_CONNECTED) {
      throw new BleError(this.lastMessage || "连接失败", code);
    }
  }

  async forgetWiFi(ssid: string): Promise<void> {
    const waiter = this.waitStatus([STATUS.FORGOTTEN], 15000);
    await this.write("forget", ssid);
    await waiter;
  }

  async disconnectWiFi(): Promise<void> {
    const waiter = this.waitStatus([STATUS.WIFI_DISCONNECTED, STATUS.WIFI_FAILED], 25000);
    await this.write("wifiDisconnect", new Uint8Array([1]));
    const code = await waiter;
    if (code !== STATUS.WIFI_DISCONNECTED) throw new BleError(this.lastMessage || "断开失败", code);
  }

  async listKnown(): Promise<string[]> {
    const ch = this.require("knownNets");
    await this.subscribe("knownNets");
    const result = new Promise<string[]>((resolve) => {
      let done = false;
      const timer = window.setTimeout(() => finish(), 5000);
      const onPacket = (event: Event) => {
        const packet = (event as CustomEvent<ScanPacket>).detail;
        if (packet.end) finish();
        else if (packet.ssid) items.push(packet.ssid);
      };
      const items: string[] = [];
      const finish = () => {
        if (done) return;
        done = true;
        window.clearTimeout(timer);
        this.removeEventListener("known", onPacket);
        resolve(items);
      };
      this.addEventListener("known", onPacket);
    });
    // Re-trigger the backend stream: it pushes the list on StartNotify.
    await ch.stopNotifications();
    await ch.startNotifications();
    return result;
  }

  // ------------------------------------------------------------- hotspot

  async readHotspotConfig(): Promise<HotspotConfig> {
    const ch = this.require("hotspotConfig");
    const value = await ch.readValue();
    return parseHotspot(toBytes(value));
  }

  async startHotspot(ssid: string, psk: string): Promise<void> {
    await this.write("hotspotSsid", ssid);
    await this.write("hotspotPsk", psk);
    const waiter = this.waitStatus([STATUS.HOTSPOT_ACTIVE, STATUS.HOTSPOT_FAILED], 60000);
    await this.write("hotspotEnable", new Uint8Array([1]));
    const code = await waiter;
    if (code !== STATUS.HOTSPOT_ACTIVE) throw new BleError(this.lastMessage || "热点启动失败", code);
  }

  async setHotspotAutostart(enabled: boolean): Promise<void> {
    await this.write("hotspotAutostart", new Uint8Array([enabled ? 1 : 0]));
  }

  /** Queue a write behind any in-flight one. */
  private enqueue(key: CharKey, data: string | Uint8Array): Promise<void> {
    const next = this.writeChain.then(() => this.write(key, data));
    this.writeChain = next.catch(() => undefined);
    return next;
  }

  // -------------------------------------------------------------- system

  /**
   * Re-arm a notify characteristic so the backend re-streams it. A plain
   * startNotifications() on an already-notifying characteristic does not
   * reach the device, so the CCCD is toggled off first.
   */
  private async rearm(key: CharKey): Promise<void> {
    const ch = this.require(key);
    await this.subscribe(key);
    try {
      await ch.stopNotifications();
    } catch {
      /* not subscribed on the device side - fine */
    }
    await ch.startNotifications();
  }

  private static decodeJson<T>(bytes: Uint8Array): T {
    const text = new TextDecoder().decode(bytes);
    try {
      return JSON.parse(text) as T;
    } catch {
      // A truncated stream (dropped notification) lands here; retrying is the
      // user's only sane option, so say that instead of leaking a JSON error.
      throw new BleError("设备返回的数据不完整，请再点一次刷新");
    }
  }

  async getSysinfo(): Promise<SysInfo> {
    const waiter = this.beginStream("sysinfo", 25000);
    try {
      await this.rearm("sysinfo");
    } catch (err) {
      throw translate(err);
    }
    return ProvisionClient.decodeJson<SysInfo>(await waiter);
  }

  async getServices(all = false): Promise<ServiceList> {
    const waiter = this.beginStream("services", 40000);
    try {
      if (all) {
        await this.subscribe("services");
        await this.enqueue("services", new Uint8Array([1]));
      } else {
        await this.rearm("services");
      }
    } catch (err) {
      throw translate(err);
    }
    return ProvisionClient.decodeJson<ServiceList>(await waiter);
  }

  /** action: 1 start, 2 stop, 3 restart, 4 enable, 5 disable. */
  async controlService(action: number, unit: string): Promise<void> {
    const raw = this.enc.encode(unit);
    const payload = new Uint8Array(1 + raw.length);
    payload[0] = action;
    payload.set(raw, 1);
    const waiter = this.waitStatus([STATUS.SERVICE_OK, STATUS.SERVICE_FAILED], 30000);
    await this.enqueue("svcControl", payload);
    const code = await waiter;
    if (code !== STATUS.SERVICE_OK) throw new BleError(this.lastMessage || "操作失败", code);
  }

  // ----------------------------------------------------------------- usb

  async getUsbStatus(): Promise<UsbStatus> {
    const waiter = this.beginStream("usb", 20000);
    try {
      await this.rearm("usb");
    } catch (err) {
      throw translate(err);
    }
    return ProvisionClient.decodeJson<UsbStatus>(await waiter);
  }

  /**
   * Switch the gadget mode. Leaving host mode can take the backend up to ~40 s
   * (it re-probes the controller), and may end with a reboot.
   */
  async setUsbMode(mode: number): Promise<void> {
    const waiter = this.waitStatus([STATUS.USB_OK, STATUS.USB_FAILED], 120000);
    await this.enqueue("usbControl", new Uint8Array([mode]));
    const code = await waiter;
    if (code !== STATUS.USB_OK) throw new BleError(this.lastMessage || "切换失败", code);
  }

  // ------------------------------------------------------------ terminal

  async openTerminal(): Promise<void> {
    await this.subscribe("termOut");
  }

  async writeTerminal(text: string): Promise<void> {
    if (!text) return;
    await this.enqueue("termIn", this.enc.encode(text));
  }

  async resizeTerminal(rows: number, cols: number): Promise<void> {
    const r = Math.min(255, Math.max(1, Math.floor(rows)));
    const c = Math.min(255, Math.max(1, Math.floor(cols)));
    await this.enqueue("termCtrl", new Uint8Array([1, r, c]));
  }

  async pingTerminal(): Promise<void> {
    await this.enqueue("termCtrl", new Uint8Array([2]));
  }
}

function translate(err: unknown): BleError {
  if (err instanceof BleError) return err;
  if (err instanceof DOMException) {
    switch (err.name) {
      case "NotFoundError":
        return new BleError("没有选择设备");
      case "SecurityError":
        return new BleError("浏览器拦截了蓝牙访问，请确认页面为 HTTPS 且已授权");
      case "NotPermittedError":
        return new BleError("设备拒绝操作：登录已过期或未认证");
      case "NetworkError":
        return new BleError("蓝牙链路中断，请重新连接设备");
      case "InvalidStateError":
        return new BleError("蓝牙状态异常，请重试");
      case "NotSupportedError":
        return new BleError("设备不支持该操作");
      default:
        return new BleError(err.message || err.name);
    }
  }
  if (err instanceof Error) return new BleError(err.message);
  return new BleError(String(err));
}
