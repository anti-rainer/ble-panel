# 410 随身 Wi-Fi 蓝牙控制台

给 **JZ02 V1.0 / 高通 MSM8916（骁龙 410）4G 随身 Wi-Fi** 做的无线上位机：手机或电脑用浏览器，
通过 **BLE（Web Bluetooth）** 直连设备，看 Wi-Fi 状态、扫描并切换网络、开热点、拖一个 root 终端。
不用记 IP、不用 SSH、不用装 App。

```
浏览器 (Chrome/Edge)  ──BLE GATT──▶  410 设备上的 btprovd (Rust)
        ▲                                   │ nmcli
        │ HTTPS                             ▼
Cloudflare Pages (静态前端)            NetworkManager → wlan0
```

## 目录

| 路径 | 说明 |
|---|---|
| `web/` | 前端（Vite + TypeScript + Web Bluetooth），产出 `web/dist` 静态站点 |
| `backend-rs/` | 设备端后端（Rust，静态 aarch64-musl 单文件二进制 `btprovd`） |
| `bt410/bt-provision/` | 原 C 实现（保留作参考，已被 Rust 版替换） |
| `check_ble.py` | 端到端 BLE 协议自检脚本（bleak） |
| `install_backend.sh` | 在设备上安装 systemd 服务 |

## 口令与自动登录

前端内置一个**默认口令**，连上设备后先用它自动认证 —— 不成功再让你手输，所以日常是
「点扫描 → 选设备 → 直接进控制台」两步。

| | 位置 | 说明 |
|---|---|---|
| 设备端口令 | `/etc/bt-provision/config.env` 的 `BT_PROV_PASSPHRASE` | 出厂设为 `410yyds`，0600 root only |
| 前端默认尝试的口令 | `web/src/main.ts` 的 `DEFAULT_PASSPHRASE` | 默认 `410yyds`；构建时可用 `VITE_DEFAULT_PASSPHRASE` 覆盖 |

改设备密码：

```bash
ssh root@192.168.68.1 'printf "BT_PROV_PASSPHRASE=你的新密码\n" > /etc/bt-provision/config.env \
  && chmod 600 /etc/bt-provision/config.env && systemctl restart btprovd'
```

改完前端不用动：默认口令会认证失败，页面自动回落到手动输入框（并提示「默认口令不对」）。
想让网页也免输，就重新构建一次并设置 `VITE_DEFAULT_PASSPHRASE=你的新密码`。

> 注意：默认口令是**明文写进前端 JS 的**，谁都能下载看到。它只是省掉一次输入，
> 不构成访问控制。真要防别人，改掉设备密码，让网页走手动输入。

## BLE 协议（与原 C 版完全兼容）

服务 UUID `c0de2000-0000-1000-8000-00805f9b34fb`，20 个特征：

| 特征 | 权限 | 载荷 |
|---|---|---|
| `…2001` auth | write | 口令 UTF-8 |
| `…2002` ssid | write | SSID |
| `…2003` psk | write | 密码；**写空** = 用已保存的密码重连 |
| `…2004` scan | write | 任意字节触发扫描 |
| `…2005` scan-results | notify | `[flags][signal][secured][len][ssid]`，`flags&1` 结束、`&2` 出错 |
| `…2006` apply | write | 触发连接（用已写入的 ssid/psk） |
| `…2007` status | read/notify | `[code][0][message]` |
| `…2008` info | read | 设备信息 |
| `…2009` wifi-status | read/notify | `[connected][slen][ssid][ilen][ip][mode]`，mode 1=热点 |
| `…200a` known-networks | read/notify | 同 scan-results 帧格式，每行一个已保存 SSID |
| `…200b` forget | write | SSID |
| `…200c/200d/200e` term stdin/stdout/ctrl | write/notify/write | 原始字节；ctrl: `0x01 rows cols` / `0x02` 保活 |
| `…200f`…`…2012` hotspot ssid/psk/enable/autostart | write | 热点配置 |
| `…2013` wifi-disconnect | write | 断开 wlan0 |
| `…2014` hotspot-config | read | `[autostart][slen][ssid][plen][psk]` |

状态码：1 认证成功、2 应用中、3 已连上、4 失败、6 认证失败、7 限流锁定、8 已忘记、
9 热点启动、10 已断开、11 热点失败。

## 设备端部署

```bash
# 交叉编译（Windows/macOS/Linux 均可，需要 Rust + aarch64-unknown-linux-musl）
cd backend-rs
rustup target add aarch64-unknown-linux-musl
RUSTFLAGS="-C linker=rust-lld -C link-self-contained=yes" \
  cargo build --release --target aarch64-unknown-linux-musl

# 拷到设备
scp target/aarch64-unknown-linux-musl/release/btprovd root@192.168.68.1:/tmp/btprovd
ssh root@192.168.68.1 'bash -s' < ../install_backend.sh
```

口令在 `/etc/bt-provision/config.env` 的 `BT_PROV_PASSPHRASE`（0600，root only）。

服务：`systemctl status btprovd` / `journalctl -u btprovd -f`。
`bt-healthcheck.service` 会在 WCN36xx 固件崩掉恢复后把 bluetooth + btprovd 拉回一致状态。

## 前端开发与部署

```bash
cd web
npm install
npm run dev     # http://127.0.0.1:5173
npm run build   # -> dist/
npx wrangler pages deploy dist --project-name jz02-ble-panel
```

已部署：

- 生产地址：<https://jz02-ble-panel.pages.dev>
- 自定义域：<https://bl.223500.xyz>（Cloudflare Pages，项目 `jz02-ble-panel`，
  账户 `80193b9f…ecccd`，zone `223500.xyz` 里的 CNAME 指向
  `jz02-ble-panel.pages.dev`）

Web Bluetooth 需要**安全上下文**：`https://` 或 `localhost`。Cloudflare Pages 默认是 https。
iOS 需要 Bluefy / WebBLE 浏览器（Safari 至今不支持 Web Bluetooth）。

## 自检

```bash
pip install bleak
python check_ble.py <口令>
```

覆盖：连接、20 个特征、wifi-status 读、热点配置读、认证、扫描、已保存网络、
BLE 终端回显。Windows 的 WinRT 栈偶发 `0x800704C7`（ERROR_CANCELLED），脚本会自动重试。

## 已知限制

- 开放（无密码）Wi-Fi 无法通过 BLE 配置：`apply` 强制走 `wpa-psk` profile。
- BLE 吞吐约 1–3 KB/s，终端适合应急排障，不适合跑大输出命令。
- WCN36xx 固件偶发 `Dog bark timeout` 崩溃，会断 BLE；`bt-healthcheck` 负责恢复。
- 同时只建议一台手机连 GATT，多设备连会触发 BlueZ 的广告冲突自恢复循环。
- **系统蓝牙缓存**：设备重启 `btprovd` / `bluetooth` 后，主机（Windows 最明显）可能
  仍然拿着旧的 GATT 服务表，表现为「连上了但找不到服务」。前端已内置自动断连重试
  （最多 3 次，每次间隔 700ms）；其他客户端遇到时，断开重连或关开一次系统蓝牙即可。
