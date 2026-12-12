# 外设适配原理（基于 ipp-usb / sane-airscan 源码分析）

> 本文档基于对 `ipp-usb` 与 `sane-airscan` 上游源码的拆解，用于指导「IPP-USB 免驱助手」
> 在 Deepin 25 下的开发与排障。
>
> 上游源码仓库：
> - ipp-usb：https://github.com/OpenPrinting/ipp-usb
> - sane-airscan：https://github.com/alexpevzner/sane-airscan

## 一、整体数据流

```
USB 打印机/MFP
   │  (USB 接口，IPP-over-USB 协议)
   ▼
ipp-usb 守护进程  (systemd + udev 触发，监听 localhost:60000)
   │  1) IPP 打印端点   → /ipp/print
   │  2) eSCL 扫描端点  → /eSCL/ScannerCapabilities (仅 MFP 有)
   │  3) DNS-SD 广播：
   │       _ipp._tcp / _ipps._tcp        (打印)
   │       _uscan._tcp (eSCL)            (仅扫描/MFP)
   ▼
┌──────────────┬─────────────────────┐
▼              ▼                     ▼
CUPS          avahi-daemon        sane-airscan
(driverless)  (mDNS 本地广播)       (SANE 后端)
   │              │                     │
   ▼              ▼                     ▼
IPP-USB 免驱助手      IPP-USB 免驱助手设备发现      IPP-USB 免驱助手扫描
打印模块      诊断模块              管理模块
```

## 二、ipp-usb 关键原理

### 2.1 触发机制（udev）
- 规则文件 `systemd-udev/71-ipp-usb.rules`：
  `ENV{ID_USB_INTERFACES}=="*:070104:*"` 命中即启动
  `ipp-usb.service`（070104 = USB 打印类/子类01/协议04 = IPP over USB）。
- 纯打印类（07）但非 IPP 协议（如 0701**02**）的不触发。
- **IPP-USB 免驱助手诊断要点**：设备插上后若无 `ipp-usb.service` 实例，先查 udev 是否命中、
  `systemctl status ipp-usb`、以及内核是否枚举出对应 USB 接口。

### 2.2 运行模式（`main.go`）
- `udev` 模式：被 udev 拉起，当最后一个设备断开自动退出（无设备不常驻）。
- `check` 模式：枚举设备。**命令本身不要求 root**，但非 root 枚举 libusb 设备需要对
  `/dev/bus/usb/*` 有读写权；udev 规则已把节点设为 `root:lp 0664`，因此实际只有 `lp` 组可免提权。
- `status` 模式：查看当前运行实例状态。
- **注意**：`ipp-usb` 实例数 = 当前连接的支持 IPP-USB 设备数。

### 2.3 扫描端点注册（`escl.go`）
- `EsclService()` 查询 `http://localhost:<port>/eSCL/ScannerCapabilities`。
- 解析 `scan:ColorMode` 等能力；成功则注册 `_uscan._tcp` DNS-SD 服务
  （TXT 含 `rs=eSCL`）。
- **关键结论（能力探测）**：
  - 只有**真正暴露扫描能力**的设备才会注册 `_uscan._tcp`。
  - 纯打印机 / 部分 MFP 只暴露打印 → 扫描仪列表中不会出现。
  - IPP-USB 免驱助手"扫描发现"为空时，应区分：
    - ipp-usb 未运行 / 未注册 `_uscan._tcp`（底层问题）
    - 设备本身不支持 eSCL 扫描（硬件能力问题，非软件缺陷）

### 2.4 quirks 匹配规则（放行/黑名单）

#### 段名与匹配键

- **段名必须逐字节等于 ipp-usb 的 `MfgAndProduct`**（区分大小写的精确比较），
  既不是 glob，也不等于 USB 描述符里的 `iManufacturer + iProduct`。
- `MfgAndProduct` 由上游 `UsbDeviceInfo.FixUp()` 计算：
  ```
  MfgAndProduct = ProductName
  if !strings.HasPrefix(ProductName, Manufacturer):   // 区分大小写
      MfgAndProduct = Manufacturer + " " + ProductName
  ```
  其中 `Manufacturer` 是 ipp-usb 自己解析出的字段，**可能为空**；此时 `MfgAndProduct`
  就只是 `ProductName`。实机 `232b:0f8e`：`iManufacturer="Pantum"`，
  而 ipp-usb 的 `MfgAndProduct="BM4240ADW series"`——按 `iManufacturer + iProduct`
  拼出来的段名必然失配。
- **HWID 段自 0.9.31 起才被识别**：`[vvvv:pppp]`（权重 1000）与 `[vvvv:*]`（权重 1）。
  `ParseHWIDPattern` 只认这两种形式，其余一律返回 nil，段名会退化成型号名 glob，
  **永不命中且不报错**。HWID quirks 在读取 USB 设备信息**之前**就被取出，
  因此 `MfgAndProduct` 为空时也能生效。
  > deepin / UOS 源里的 ipp-usb 是 0.9.23，写 HWID 段完全无效。

#### 可用键随版本变化

| 键 | 取值 | 起始版本 |
|---|---|---|
| `blacklist` | `true` / `false` | 全部 |
| `disable-fax` | `true` / `false` | 全部 |
| `init-reset` | `none` / `soft` / `hard` | 全部 |
| `init-delay` / `request-delay` | 纯整数毫秒（0.9.23 不认带单位的写法） | 全部 |
| `usb-max-interfaces` | ≥ 1（0 会报错） | 全部 |
| `http-*` | 任意字符串（HTTP 头覆盖） | 全部 |
| `mfg` / `model` | 覆盖 `Manufacturer` / `ProductName` | 0.9.31 |
| `disable-scan` | `true` / `false`（`device.go` 里置 `canScan = false`） | 0.9.34 |
| `usb-send-delay(-threshold)`、`zlp-send`、`zlp-recv-hack`、`init-timeout`、`init-retry-partial` | — | 0.9.34 |

- **未识别的键会被静默忽略**（两代引擎都一样），写错键名不会报错。
- 所以"ipp-usb 的 quirks 只有一个 `blacklist` 键"并不成立：早期版本就有 6 个键
  加 `http-*`，0.9.34 之后还有 `disable-scan`，本身就能做到"只禁扫描、保留打印"。
  助手在 0.9.23 上仍然只能靠 sane-airscan 的 `[blacklist]` 实现该粒度（见 3.4）。
- 本程序只写 `blacklist = true`：命中后整台设备被放弃（`ErrBlackListed`）。

#### 两代匹配引擎

- **0.9.23–0.9.28（叠加式）**：各 getter 是"任一命中段为 true 即为 true"。
  更具体的段写 `blacklist = false` **压不住**其他文件里的 `true`，
  取消黑名单只能**删段**。
- **0.9.29+（逐键加权）**：`prioritizeAndSave` 按匹配权重取胜，更具体的段可以覆盖
  宽泛的段；**同一段内重复键是硬错误**。
- master 追加了双型号匹配（`CUPSMakeAndModel` + `LegacyMakeAndModel`）。

#### 解析失败是致命的

`readFile` 出错 → `LoadQuirksSet` → `ConfLoad`（`conf.go`）→ `main.go` 的
`InitLog.Check(err)` → `logger.go` 里 `os.Exit(1)`。
任一被扫描的 `.conf` 出现**段外键 / 非法值 / 段内重复键**，ipp-usb 就起不来，
所有设备一起失效；`readDir` 只加载普通 `*.conf` 文件。

> 因此助手写盘前先自校验（段外键、非法值、段内重复键、未知键、空段名、方括号），
> 再原子替换（同目录临时文件 + 回读比对 + `mv`），写完跑 `ipp-usb status` 复核
> （status 模式自身出错只打印、退出码恒为 0，非 0 只能来自 ConfLoad 失败），
> 复核失败自动回滚到写盘前的状态。

#### 配置文件路径

搜索路径：`/etc/ipp-usb/quirks`（**0.9.20 起才扫描**）、`/usr/share/ipp-usb/quirks`、
`<exe>/ipp-usb-quirks`；更早版本写 `/etc` 会静默失效。

#### 日志格式（验证段名的唯一权威来源）

- ≤ 0.9.30：设备信息里直接给 `MfgAndProduct:`；quirks 块形如 `Device quirks:`
  + `from [段] (文件:行)` + `键 = 值`。
- ≥ 0.9.31：不再打印 `MfgAndProduct:`，改为 `Manufacturer:` / `Product:`，
  并新增 `Loading quirks for model: "..."`；quirks 块形如 `HWID quirks:` /
  `Device quirks:` + `  [段]` + `    ; (文件:行)` + `    键 = 值`，
  空块打印 `<标题>: EMPTY`。
- 所有日志行都带 `DD-MM-YYYY HH:MM:SS: ` 前缀。
- 助手同时兼容两种格式：取不到 `MfgAndProduct:` 时按同一算法由
  `Manufacturer:` / `Product:` 推导，并识别 HWID 段。
- **段名写错不会报错，只会静默失配**。助手保存规则后会读
  `/var/log/ipp-usb/<vid>-<pid>-*.log`，逐条说明"已生效 / 尚未生效 /
  日志里没有这个名称"。

#### 端口复用（厂商驱动拿不到设备）

`UsbDevHandle.Configure()` 会对该设备当前配置下的**所有** USB 接口
`detachKernelDriver()`，随后只 claim IPP 接口。设备若同时暴露 `7/1/2`
（usblp 打印类）接口，厂商驱动与 CUPS 的 `usb` 后端就都拿不到设备
（`lpinfo -v` 里不会出现 `direct usb://`）。

- `usb-max-interfaces` 只限制 IPP 连接数，**不能**解决这个问题；
- udev 规则 `71-ipp-usb.rules` 用 `ENV{SYSTEMD_WANTS}+="ipp-usb.service"`，
  单实例接管全部设备，无法按设备在 udev 侧排除；
- → 唯一可行的 quirks 手段是把整机加入放行名单（`blacklist = true`）。

助手据此提供只读的「端口复用冲突诊断」：设备日志接口表里有 `7/1/2` 且 ipp-usb
正在接管该设备时列出冲突原因，可一键加入放行名单。

## 三、sane-airscan 关键原理

### 3.1 SANE 接口（`airscan.c`）
- `sane_init` → `airscan_init` + `device_management_init`。
- `sane_get_devices(device_list, local_only)`：
  - **`local_only = SANE_TRUE` 时返回空列表**（airscan 设备本质为"非本地"
    网络发现设备，除非配置 `pretend_local`）。
  - **IPP-USB 免驱助手调用必须传 `SANE_FALSE`**，否则 USB eSCL 设备列不出来。
  - 设备列表来自 `zeroconf_device_list_get()`。

### 3.2 发现（`airscan-zeroconf.c`）
- 通过 mDNS（avahi）监听：
  - `_uscan._tcp` / `_uscans._tcp` → eSCL 协议
  - `ZEROCONF_WSD` → WSD 协议
- 设备标识形如 `airscan:eSCL:<model>@<host>`。
- **USB eSCL 实际是"本地回环网络发现"**：ipp-usb 在 `127.0.0.1` 广播
  `_uscan._tcp`，sane-airscan 的 avahi 在回环口收到 → 显示为 USB 扫描仪。
- **关键结论**：`avahi-daemon` 必须运行，否则 USB 扫描仪**无法被发现**。
  IPP-USB 免驱助手诊断项必须包含 `avahi-daemon` 状态。

### 3.3 eSCL 协议（`airscan-escl.c`）
- 走 HTTP + XML（PWG/HP eSCL 命名空间）。
- 支持 Platen（平板）、ADF（进纸器）、单/双面、彩色/灰度。
- 设备兼容性好（Brother/Canon/Epson/HP 等），但存在大量厂商
  **quirk**（如 `quirk_localhost`、retry on 404/410），说明现实设备
  对协议实现不严格 → IPP-USB 免驱助手扫描时不要假设设备完全合规。

### 3.4 配置加载与 `[blacklist]`（`airscan-conf.c`）

- `conf_load_from_dir()` 先读 `<dir>/airscan.conf`，再 `opendir` 遍历 `<dir>/airscan.d/`
  下的**全部文件**（无后缀过滤）。因此把规则放进 `airscan.d/` 既能被可靠加载，
  又不会覆盖用户自己的 `airscan.conf`。
- `[blacklist]` 段支持两个键：`model`（DNS-SD TXT 记录里的硬件型号）与
  `name`（DNS-SD 网络名），均由 sane-airscan 用 `fnmatch` 做 **glob** 匹配。
  ipp-usb 接管的设备，其网络名带 `" (USB)"` 后缀。
- blacklist 只作用于**自动发现**，与 CUPS 打印链路无关 → 可以实现
  "只禁 eSCL 扫描、保留 IPP 免驱打印"（对应 README 4.2）。
- 判断"排除后是否还有别的后端接管"必须同时看两处：
  `/etc/sane.d/dll.conf` **以及** `/etc/sane.d/dll.d/` 下的 drop-in 文件
  （厂商驱动普遍走 drop-in，如奔图的 `dll.d/pantum_*`）；只看 `dll.conf` 会误判。

## 四、对「IPP-USB 免驱助手」开发的落地指导

| 模块 | 依赖与服务 | 常见故障排查点 |
|------|-----------|---------------|
| 打印发现 | `driverless` + `CUPS` | ipp-usb 未运行 / udev 未命中 070104 |
| 打印测试页 | `lp` + CUPS 队列 | 用户未在 `lp` 组 / 队列未自动创建 |
| 扫描发现 | `sane-airscan` + `avahi-daemon` + `ipp-usb` | avahi 未运行 / 设备无 `_uscan._tcp` / 纯打印机 |
| 扫描成像 | `sane_start/read` 或 `scanimage` | 分辨率/格式不支持 / 设备忙 |
| 诊断 | `systemctl is-active` + `lsusb` | 逐项检查上述 4 个服务 |

### 必须检查的 4 个底层服务
1. `ipp-usb`        — USB→IPP/eSCL 桥接
2. `cups`           — 打印队列管理
3. `avahi-daemon`   — mDNS 发现（扫描发现的硬性前提）
4. `saned`          — SANE 网络扫描守护（本地 USB 一般不需，但网络扫描需）

### 权限
- 添加打印机队列、访问 USB 设备节点通常需 `lp` / `scanner` 组，
  或 polkit 提权。
- 建议IPP-USB 免驱助手在检测到权限不足时，明确提示用户加入用户组。

## 五、源码阅读索引
- ipp-usb: `main.go`(模式)、`pnp.go`(热插拔)、`escl.go`(扫描端点)、
  `usbio_libusb.go`(USB 传输)、`systemd-udev/71-ipp-usb.rules`(触发)
- sane-airscan: `airscan.c`(SANE API)、`airscan-zeroconf.c`(发现)、
  `airscan-escl.c`(eSCL 协议)、`airscan-device.c`(设备会话)
