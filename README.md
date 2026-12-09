# 410 随身 Wi-Fi 蓝牙控制台

[![release](https://github.com/anti-rainer/ble-panel/actions/workflows/release.yml/badge.svg)](https://github.com/anti-rainer/ble-panel/actions/workflows/release.yml)
[![ci](https://github.com/anti-rainer/ble-panel/actions/workflows/ci.yml/badge.svg)](https://github.com/anti-rainer/ble-panel/actions/workflows/ci.yml)
[![license](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

给 **JZ02 V1.0 / 高通 MSM8916（骁龙 410）4G 随身 Wi-Fi** 做的无线上位机：
手机或电脑用浏览器，通过 **BLE（Web Bluetooth）** 直连设备 —— 看 Wi-Fi 状态、扫描并切换网络、
开热点、查看系统资源、启停 systemd 服务，还能拖一个 root 终端出来。
不用记 IP、不用 SSH、不用装 App。

```
浏览器 (Chrome/Edge)  ──BLE GATT──▶  410 设备上的 btprovd (Rust)
        ▲                                   │ nmcli
        │ HTTPS                             ▼
静态前端（Pages/Vercel）               NetworkManager → wlan0
```

## 一键部署

### 前端（静态站）

[![Deploy to Cloudflare Pages](https://img.shields.io/badge/Deploy-Cloudflare%20Pages-F38020?style=for-the-badge&logo=cloudflare&logoColor=white)](https://deploy.workers.cloudflare.com/?url=https://github.com/anti-rainer/ble-panel)
[![Deploy with Vercel](https://img.shields.io/badge/Deploy-Vercel-000000?style=for-the-badge&logo=vercel&logoColor=white)](https://vercel.com/new/clone?repository-url=https://github.com/anti-rainer/ble-panel&root-directory=web&framework=vite)

两个平台的参数都一样：

| 设置项 | 值 |
|---|---|
| Root Directory | `web` |
| Build Command | `npm run build` |
| Output Directory | `dist` |
| Node.js | 20+ |

> Web Bluetooth 只在**安全上下文**可用，所以必须 HTTPS。Pages / Vercel 默认就给你 HTTPS；
> 本地开发用 `npm run dev` 走 `http://127.0.0.1` 也可以。
> iOS 请用 Bluefy / WebBLE（Safari 至今不支持 Web Bluetooth）。

### 设备端（一条命令）

设备开机、能 SSH 上去之后，跑这一条就行：

```bash
curl -fsSL https://raw.githubusercontent.com/anti-rainer/ble-panel/main/install.sh \
  | sudo bash -s -- --pass '你的口令'
```

国内网络拉 raw.githubusercontent 慢的话，加个加速前缀：

```bash
curl -fsSL https://ghfast.top/https://raw.githubusercontent.com/anti-rainer/ble-panel/main/install.sh \
  | sudo bash -s -- --pass '你的口令'
```

脚本会从 [Releases](https://github.com/anti-rainer/ble-panel/releases) 下载静态 aarch64
二进制，装 `/opt/btprovd/btprovd`，写 systemd 单元、设置口令、停用旧的 C 版服务
（`bt-provision`），把 `bt-healthcheck` 指到新服务，最后启动并打印状态。**重复执行即升级。**

下载默认走 GitHub 加速域名（`ghfast.top` → `gh-proxy.com` → github.com 依次尝试），
每个候选都**用 SHA256SUMS 校验**，对不上就丢掉换下一个 —— 镜像给了错误内容也装不进来。
校验清单本身优先从 github.com 直连取。

| 参数 | 作用 |
|---|---|
| `--pass <口令>` | 写 `/etc/bt-provision/config.env`（不给且已有配置则保留；都没有则用 `410yyds`） |
| `--bin <路径>` | 装本地编译的二进制，不联网下载 |
| `--tag v0.1.0` | 装指定 release，而不是 latest |
| `--no-start` | 只安装不启动 |
| `--uninstall` | 停服务、删二进制（保留 `/etc/bt-provision` 里的配置） |

| 环境变量 | 作用 |
|---|---|
| `BT_GH_PROXY=https://xxx/` | 额外/优先用某个加速前缀 |
| `BT_NO_PROXY=1` | 只走 github.com 直连 |
| `BT_SKIP_SUM=1` | 跳过校验（不建议） |

自己交叉编译（不想用 release 的话）：

```bash
cd backend-rs
rustup target add aarch64-unknown-linux-musl
RUSTFLAGS="-C linker=rust-lld -C link-self-contained=yes" \
  cargo build --release --target aarch64-unknown-linux-musl
scp target/aarch64-unknown-linux-musl/release/btprovd root@<设备IP>:/tmp/
ssh root@<设备IP> 'bash -s' < install.sh --bin /tmp/btprovd
```

## 目录

| 路径 | 说明 |
|---|---|
| `web/` | 前端：Vite + TypeScript + Web Bluetooth + xterm.js |
| `backend-rs/` | 设备端后端：Rust、静态 aarch64-musl 单文件 `btprovd` |
| `bt-provision/` | 原 C 实现（保留作参考，已被 Rust 版取代） |
| `install.sh` | 设备端一键安装 / 升级 / 卸载 |
| `check_ble.py` | 端到端 BLE 协议自检（bleak） |
| `term_probe.py` | 终端定向自检（订阅 / resize / Ctrl-L / 多行输出） |
| `sys_probe.py` | 系统信息 / 服务列表 / 服务操作自检 |
| `usb_probe.py` / `usb_switch.py` | USB 模式读取 / 单次切换 |
| `ble_shell.py` | 通过 BLE 终端跑 shell 命令（USB 断网时的救命通道） |
| `.github/workflows/` | `release.yml` 交叉编译并发布二进制；`ci.yml` 编译检查 |

## 口令与自动登录

前端内置一个**默认口令**，连上设备后先用它自动认证 —— 不成功再让你手输，所以日常是
「点扫描 → 选设备 → 直接进控制台」两步。

| | 位置 | 说明 |
|---|---|---|
| 设备端口令 | `/etc/bt-provision/config.env` 的 `BT_PROV_PASSPHRASE` | 安装脚本写入，0600 root only |
| 前端默认尝试的口令 | `web/src/main.ts` 的 `DEFAULT_PASSPHRASE` | 默认 `410yyds`，构建时可用 `VITE_DEFAULT_PASSPHRASE` 覆盖 |

改密码不用动前端 —— 默认口令认证失败时页面会自动回落到手动输入框：

```bash
sudo sh -c 'printf "BT_PROV_PASSPHRASE=新密码\n" > /etc/bt-provision/config.env
            chmod 600 /etc/bt-provision/config.env
            systemctl restart btprovd'
```

> ⚠️ 默认口令是**明文打包进前端 JS** 的，任何人下载页面资源都能搜到。
> 它只省掉一次输入，不构成访问控制。要防人就把设备密码改掉，让网页走手动输入。

## BLE 协议

服务 UUID `c0de2000-0000-1000-8000-00805f9b34fb`，20 个特征，与原 C 版完全兼容。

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
| `…2015` sysinfo | read/notify | 系统信息 JSON（分片流） |
| `…2016` services | read/notify/write | systemd 单元 JSON（分片流）；写非 0 字节 = 要全量 |
| `…2017` service-control | write | `[action][unit]`，action: 1 start / 2 stop / 3 restart / 4 enable / 5 disable |
| `…2018` usb | read/notify | USB gadget 状态 JSON（分片流） |
| `…2019` usb-control | write | `[mode]`，1 rndis / 2 ncm / 3 both / 4 host / 5 device |

状态码：1 认证成功、2 应用中、3 已连上、4 失败、6 认证失败、7 限流锁定、8 已忘记、
9 热点启动、10 已断开、11 热点失败、12 服务操作成功、13 服务操作失败、
14 USB 切换成功、15 USB 切换失败。

### 分片传输

`sysinfo` / `services` 的 JSON 有几 KB，远超单个通知的 `MTU-3` 上限，也不指望各个
Web Bluetooth 实现都做 Read Blob。所以约定成流：

```
[flags][payload …]      flags bit0 = 1 表示最后一片
```

前端收齐后拼起来再 `JSON.parse`。默认的 `services` 只含「运行中 + 开机自启」约 38 个单元
（4.4 KB / 3 秒）；要全量就往 `services` 写一个非 0 字节，返回约 100 个单元。

`sysinfo` 返回的字段（短键，单位 kB / 秒 / 摄氏度）：

```jsonc
{
  "host": "4G-wifi", "model": "jz02v10 …", "soc": "qcom,msm8916",
  "os": "Debian GNU/Linux 13 (trixie)", "kernel": "7.4.0-rc1-…",
  "build": "#4 SMP PREEMPT …", "arch": "aarch64", "uptime": 12874,
  "cpu": { "n": 4, "part": "0xd03", "load": ["0.21","0.36","0.19"], "temp": 38 },
  "mem": { "t": 371628, "a": 148460, "f": 17684, "c": 149652, "b": 13676 },
  "swap": { "t": 185340, "f": 176192 },
  "disk": { "t": 3398672, "u": 1022340, "a": 2211432 },
  "thermal": [{ "z": "cpu0-1-thermal", "t": 38 }],
  "bt": { "addr": "02:00:05:A2:10:39" },
  "mid": "…", "net": [{ "n": "wlan0", "s": "UP", "ip": "172.16.2.53/21" }]
}
```

### 服务操作的边界

- 单元名必须匹配 `[A-Za-z0-9._@:-]+` 且以 `.service` 结尾 —— `../../etc/passwd` 这类会被拒。
- `btprovd.service` 不允许 stop/restart/disable（会当场切断 BLE 链路），要动它请用 `install.sh`。
- `bluetooth / dbus / systemd-logind` 标记为受保护单元，网页上按钮置灰。

## USB 模式

设备的 USB 口是一个 configfs gadget（`g1`，`ci_hdrc.0`），里面有 `rndis` / `ncm` /
`ffs.adb` / `acm` 四个功能。网页上可以只开某一个网络功能，或者把整个口翻成 USB 主机。

| 模式 | 效果 |
|---|---|
| RNDIS | 只有 `usb0`（192.168.68.1）。Windows 免驱；Linux/macOS 要驱动 |
| NCM | 只有 `usb1`（192.168.70.1）。Linux/macOS 原生，Windows 10+ 免驱 |
| 双模（默认） | 两个口都在，兼容性最好 |
| USB Host | 设备变成 USB 主机，可以接 U 盘/网卡；**本机再也连不上它** |

adbd 和串口控制台（`acm`）在任何网络模式下都保留。

### 模式是持久化的

选过的模式写进 `/etc/bt-provision/usb-mode`（0600），
**重启后依然保持**，不会被固件的默认 `RNDIS+NCM` 覆盖。启动日志里能看到：

```
btprovd::usb] usb: restoring saved mode 'rndis'
btprovd::usb] usb: USB network switched to RNDIS
```

### 切到 USB Host 的代价

这是唯一会把自己锁在门外的操作：

1. Host 模式下本机的 USB 网卡消失，SSH / 网页都断了 —— **只剩蓝牙**。
2. 这时候还能用 `ble_shell.py` 通过 BLE 终端敲命令，或者用网页的 USB 标签切回来。
3. 从 Host 切回网络模式，这颗 SoC 的控制器有时不肯重新绑定 UDC（`Resource busy`）。
   后端会尝试重新 probe `ci_hdrc` 平台驱动；仍失败就**自动重启设备**，
   重启后按保存的模式起来。所以「切回」可能表现为蓝牙断 60 秒左右。

想彻底稳：切 Host 之前想清楚，或者直接在设备上插 U 盘、别用它当网络口。

## 终端实现要点

BLE 终端不是「开个 socket 转发」那么简单，几个坑都踩过了：

1. **通知分片**：单个 GATT 通知最多 `MTU-3` 字节，超过会被 BlueZ 丢弃。PTY 输出按
   **180 字节**切片（与 C 版一致）。
2. **首屏提示符会丢**：`StartNotify` 返回时 BlueZ 还没真正订阅上，PTY 立刻打印的 PS1 就没了。
   后端改成**延迟 300ms 再 spawn bash**。
3. **前端必须监听 term-out**：漏掉这个监听，界面永远是黑屏。
4. **写操作要串行**：GATT 栈不接受并发写，连续打字会报
   `GATT operation already in progress`。前端用 Promise 链排队。
5. **重画提示符**：订阅后发一个 `Ctrl-L`（`0x0c`），让 readline 重画当前行。

## 自检

```bash
pip install bleak
python check_ble.py <口令>     # 全量：连接/认证/扫描/已保存/终端
python term_probe.py <口令>    # 只测终端
python sys_probe.py <口令>     # 系统信息 / 服务列表 / 启停 / 非法单元名
python usb_probe.py <口令>     # USB 状态（加 --switch 会走一遍所有模式）
python usb_switch.py 3         # 单次切到双模（1 rndis / 2 ncm / 3 both / 4 host）
python ble_shell.py -- "ip -br addr"   # 用 BLE 终端跑命令
```

两个脚本默认连 `02:00:05:A2:10:39`（读 `BT_ADDR` 环境变量可改）。
Windows 的 WinRT 栈偶发 `0x800704C7`（ERROR_CANCELLED），脚本会自动重试。

## 运行开销

| 指标 | C 版 `bt-provision` | Rust 版 `btprovd` |
|---|---|---|
| 常驻内存 (RSS) | 3.6 MB（峰值 6.6 MB） | **2.0 MB**（峰值 6.0 MB） |
| 动态库依赖 | glib / gio / gdbus | 无（静态链接，`VmLib` 8 KB） |
| 长期运行 | glibc arena 泄漏，VmSize 涨到 7 GB+ | 无泄漏源 |
| 二进制体积 | 210 KB | 2.0 MB |

## 已知限制

- 开放（无密码）Wi-Fi 无法通过 BLE 配置：`apply` 强制走 `wpa-psk` profile。
- BLE 吞吐约 1–3 KB/s，终端适合应急排障，不适合跑大输出命令。
- WCN36xx 固件偶发 `Dog bark timeout` 崩溃，会断 BLE；`bt-healthcheck` 负责恢复。
- 同时只建议一台手机连 GATT，多设备连会触发 BlueZ 的广告冲突自恢复循环。
- **系统蓝牙缓存**：设备重启 `btprovd` / `bluetooth` 后，主机（Windows 最明显）可能仍拿着
  旧的 GATT 服务表，表现为「连上了但找不到服务」。前端已内置自动断连重试（最多 3 次，
  间隔 700ms）；其他客户端遇到时，断开重连或关开一次系统蓝牙即可。
- 设备端的 USB 管理网口（`192.168.68.1` / `192.168.70.1`，root 22 端口）是原厂镜像的
  行为，本项目没动它 —— 想彻底避免 SSH，装完就可以把管理口关掉。

## License

MIT
