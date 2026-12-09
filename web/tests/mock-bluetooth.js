/**
 * Mock Web Bluetooth for exercising the real front-end without a device.
 *
 * Usage: open the deployed page, paste this whole file into the devtools
 * console, then click “扫描附近设备”. The page connects to a fake 4G-wifi and
 * every tab (设备 / 资源 / 服务 / USB) reads canned data.
 *
 * It speaks just enough of the btprovd protocol: auth, chunked sysinfo /
 * services / usb notifications, and the two write-based controls.
 */
(() => {
  const SVC = "c0de2000-0000-1000-8000-00805f9b34fb";
  const U = (n) => `c0de20${n}-0000-1000-8000-00805f9b34fb`;
  const enc = new TextEncoder();

  const sysinfo = {
    host: "4G-wifi",
    model: "jz02v10 4G Modem Stick",
    soc: "thwc,jz02v10 qcom,msm8916",
    os: "Debian GNU/Linux 13 (trixie)",
    kernel: "7.4.0-rc1-lkiuyu-compile+",
    build: "#4 SMP PREEMPT Sat Nov 21 15:41:34 CST 2026",
    arch: "aarch64",
    uptime: 13000,
    cpu: { n: 4, part: "0xd03", load: ["0.21", "0.36", "0.19"], temp: 38 },
    mem: { t: 371628, a: 148460, f: 17684, c: 149652, b: 13676 },
    swap: { t: 185340, f: 176192 },
    disk: { t: 3398672, u: 1022340, a: 2211432 },
    thermal: [{ z: "cpu0-1-thermal", t: 38 }, { z: "modem-thermal", t: 41 }],
    bt: { addr: "02:00:05:A2:10:39" },
    mid: "071a1409f2f79d23f96e9b6c644e355d",
    net: [{ n: "wlan0", s: "UP", ip: "172.16.2.53/21" }],
  };

  const services = {
    all: false,
    units: [
      { n: "bluetooth.service", a: "active", s: "running", e: "enabled", d: "Bluetooth service", p: true },
      { n: "btprovd.service", a: "active", s: "running", e: "enabled", d: "BLE provisioning", p: true },
      { n: "cron.service", a: "failed", s: "failed", e: "enabled", d: "cron", p: false },
    ],
  };

  const usb = {
    mode: "both",
    saved: "both",
    role: "device",
    udc: "ci_hdrc.0",
    speed: "high-speed",
    state: "configured",
    functions: ["rndis", "ncm", "adb", "acm"],
    nets: [
      { n: "usb0", ip: "192.168.68.1/24", up: true },
      { n: "usb1", ip: "192.168.70.1/24", up: true },
    ],
    caps: { rndis: true, ncm: true, host: true },
  };

  const chars = new Map();
  const CHUNK = 180;

  function emitChunked(ch, obj) {
    // One timer per characteristic, cancelled by stopNotifications: two
    // back-to-back startNotifications must not interleave frames, or the
    // reassembled JSON is garbage.
    if (ch._timer) clearTimeout(ch._timer);
    const data = enc.encode(JSON.stringify(obj));
    const frames = [];
    for (let off = 0; off < data.length; off += CHUNK) {
      const end = Math.min(off + CHUNK, data.length);
      const f = new Uint8Array(1 + end - off);
      f[0] = end === data.length ? 1 : 0;
      f.set(data.subarray(off, end), 1);
      frames.push(f);
    }
    let i = 0;
    const tick = () => {
      if (!ch._on || i >= frames.length) {
        ch._timer = null;
        return;
      }
      ch._emit(frames[i++]);
      ch._timer = setTimeout(tick, 15);
    };
    ch._timer = setTimeout(tick, 10);
  }

  function status(code, msg) {
    const body = enc.encode(msg);
    const p = new Uint8Array(2 + body.length);
    p[0] = code;
    p.set(body, 2);
    chars.get(U("07"))._emit(p);
  }

  function makeChar(uuid) {
    const listeners = [];
    const ch = {
      uuid,
      value: new DataView(new ArrayBuffer(0)),
      properties: { notify: true, read: true, write: true, readWithoutResponse: false },
      addEventListener(type, fn) {
        if (type === "characteristicvaluechanged") listeners.push(fn);
      },
      removeEventListener() {},
      _emit(bytes) {
        this.value = new DataView(new Uint8Array(bytes).buffer.slice(0));
        listeners.forEach((f) => f({ target: this }));
      },
      async startNotifications() {
        this._on = true;
        setTimeout(() => {
          if (!this._on) return;
          if (uuid === U("15")) emitChunked(ch, sysinfo);
          if (uuid === U("16")) emitChunked(ch, services);
          if (uuid === U("18")) emitChunked(ch, usb);
          if (uuid === U("07")) status(0, "");
        }, 25);
        return this;
      },
      async stopNotifications() {
        this._on = false;
        if (this._timer) {
          clearTimeout(this._timer);
          this._timer = null;
        }
        return this;
      },
      async readValue() {
        if (uuid === U("09")) {
          const p = new Uint8Array([1, 4, 0x4a, 0x54, 0x4a, 0x44, 11, ...enc.encode("172.16.2.53"), 0]);
          return new DataView(p.buffer);
        }
        return this.value;
      },
      async writeValueWithResponse(v) {
        window.__mockWrites = (window.__mockWrites || []).concat({ uuid, bytes: Array.from(v) });
        const bytes = v instanceof Uint8Array ? v : new Uint8Array(v.buffer || v);
        if (uuid === U("01")) setTimeout(() => status(1, "auth ok"), 20);
        if (uuid === U("19")) {
          const mode = bytes[0];
          const names = { 1: "rndis", 2: "ncm", 3: "both", 4: "host", 5: "device" };
          usb.mode = names[mode] || usb.mode;
          usb.saved = usb.mode;
          setTimeout(() => status(14, `USB network switched to ${usb.mode}`), 150);
        }
        if (uuid === U("17")) setTimeout(() => status(12, "restart ok"), 100);
        if (uuid === U("16")) {
          services.all = bytes[0] !== 0;
        }
        return undefined;
      },
      async writeValueWithoutResponse(v) {
        return this.writeValueWithResponse(v);
      },
    };
    return ch;
  }

  const serviceObj = {
    uuid: SVC,
    async getCharacteristic(uuid) {
      const key = String(uuid).toLowerCase();
      if (!chars.has(key)) throw new Error("no such characteristic");
      return chars.get(key);
    },
  };

  const server = {
    connected: true,
    device: null,
    async getPrimaryService() {
      return serviceObj;
    },
    disconnect() {
      window.__mockDisconnected = true;
    },
  };

  // pre-create every characteristic
  const keys = [
    "01","02","03","04","05","06","07","08","09","0a","0b","0c","0d","0e","0f","10",
    "11","12","13","14","15","16","17","18","19",
  ];
  keys.forEach((k) => chars.set(U(k), makeChar(U(k))));

  const device = {
    id: "mock",
    name: "4G-wifi",
    gatt: {
      connected: false,
      async connect() {
        this.connected = true;
        server.device = device;
        return server;
      },
      disconnect() {
        this.connected = false;
      },
    },
    addEventListener() {},
    removeEventListener() {},
  };

  Object.defineProperty(navigator, "bluetooth", {
    configurable: true,
    value: {
      requestDevice: async () => device,
      getAvailability: async () => true,
    },
  });
  window.__mockReady = true;
})();
