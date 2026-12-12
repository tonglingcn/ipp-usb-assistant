# IPP-USB 免驱助手 (IPP-USB Driverless Assistant)

面向 deepin / UOS 的**免驱打印与扫描**原生管理工具。
核心价值：把「IPP-USB 免驱」从命令行排查变成可视化的专业操作界面。

[![Release](https://img.shields.io/github/v/release/tonglingcn/ipp-usb-assistant?label=release)](https://github.com/tonglingcn/ipp-usb-assistant/releases)
[![Build](https://github.com/tonglingcn/ipp-usb-assistant/actions/workflows/build-deb.yml/badge.svg)](https://github.com/tonglingcn/ipp-usb-assistant/actions/workflows/build-deb.yml)
[![License](https://img.shields.io/badge/license-GPL--3.0-blue)](./LICENSE)
[![Platform](https://img.shields.io/badge/platform-deepin%2025%20%7C%20UOS%2025%20%7C%20UOS%2020-brightgreen)](https://www.deepin.org/)
[![Qt](https://img.shields.io/badge/Qt-5.11%20%7C%206.x-blue)](https://www.qt.io/)

## 平台支持

一套代码同时支持 **Qt 6 / DTK 6** 与 **Qt 5 / DTK 5**，由 `CMakeLists.txt` 自动探测无需手动指定：

| 平台 | Qt / DTK | 构建方式 | 打包元数据 |
|---|---|---|---|
| **deepin 25 / UOS 25** | Qt 6 + DTK 6 | `./build.sh` | `debian/` |
| **UOS 20** | Qt 5.11 + DTK 5.6 | `./build-uos.sh` | `debian-uos/` |

版本差异全部集中在 `src/qtcompat.h` 里用编译期宏抹平，业务代码只写统一接口，
不再出现 `#if QT_VERSION` 之类的平台判断散落各处。

## 下载安装（推荐）

[Releases](https://github.com/tonglingcn/ipp-usb-assistant/releases) 提供
**deepin 25 / UOS 25**（Qt6）的预编译 deb，含 **amd64 / arm64 / loong64** 三架构：

```bash
# 以 amd64 为例，其他架构替换包名中的架构字段
sudo apt install ./ipp-usb-assistant_1.0.2_amd64.deb
```

| 文件 | 说明 |
|---|---|
| `ipp-usb-assistant_1.0.2_<arch>.deb` | 主包（约 216–239 KB） |
| `ipp-usb-assistant-dbgsym_1.0.2_<arch>.deb` | 调试符号包，普通用户无需下载 |

安装后可从启动器搜索「IPP-USB」打开。

> **UOS 20 用户**：Release 里的 deb 是 Qt6 版本，不适用于 UOS 20。
> 请用下方[从源码构建](#从源码构建)的 `./build-uos.sh` 构建 Qt5 版本。

## 功能概览

### 1. 环境检测（IPP-USB 能力）

进入应用首页即自动检测当前系统是否具备免驱能力：

- `ipp-usb` 服务是否 active、二进制是否安装
- `avahi-daemon`（mDNS，扫描/发现硬性前提）是否运行
- `cups` 打印服务是否运行
- 已连接的 USB 外设中是否存在打印 / 成像类设备（支持 IPP-USB 的候选）

侧边栏实时显示环境结论（就绪 / 部分就绪 / 不可用），未就绪时给出修复指引。

**导出诊断报告**：把完整检测报告导出为纯文本（含服务状态、已连接设备、结论），
可直接贴给支持人员；弹窗内支持一键「复制全部」。

### 2. 打印管理

- **发现设备**：`driverless` 列出支持 IPP-USB 的打印机（ipp:// URI），并合并 CUPS 已配置队列
- **添加打印机**：对发现的 driverless URI，通过 `pkexec lpadmin -p <队列> -v <URI> -m driverless -E` 建立 CUPS 队列（免厂商 PPD）；
  手动选择本地 PPD 时改用 `lpadmin -P <PPD 文件>`（`-m` 只能接受 lpinfo 列出的模型标识，不能接受文件路径）
- **队列管理**：
  - **设为默认**：写 `lpoptions -d <队列>`（用户级默认队列）
  - **暂停接单 / 恢复接单**：`cupsdisable` / `cupsenable`（队列停止接单时列表会标注「已停用」）
  - **启用队列**：队列被禁用（disabled）时一键同时恢复接单与启用
  - 列表副标题实时标注「默认 / 已停用 / 不接单」
- **打印属性**：按「纸张 / 质量 / 双面 / 布局 / 输出 / 高级」分组展示 PPD 安装选项与 CUPS 通用选项，
  改动通过 `lpadmin -p <队列> -o Name=Value` 写回队列默认选项，对所有用户生效
- **驱动微调（重点）**：针对免驱生成的 PPD 做关键修正：
  - 默认页面大小（`*DefaultPageSize`）
  - **双面长边翻页实机修正**（`*cupsBackSide: Normal` ↔ `Rotated`）
    > 在已测试的一批设备上，`DuplexNoTumble` / `DuplexTumble` 都只能得到短边双面；将 `*cupsBackSide` 改为 `Rotated` 后可通过旋转背面图像得到长边翻页效果。该选项属于针对这些机型的兼容策略，修改后会重启队列使 CUPS 重新加载 PPD。
- **打印测试页**：`lp -d <队列> -o media=a4 /usr/share/cups/data/testprint`

### 3. 扫描管理

基于 SANE + `sane-airscan` (eSCL)，发现 USB eSCL 扫描仪并扫描。

- 支持在设备列表中选择目标扫描仪（列表标题带 `[Flatbed]` / `[ADF]` 标注）
- 可调扫描参数：分辨率（75/150/300/600 DPI）、色彩模式（彩色/灰度/黑白）与**扫描源**（平板 / ADF）
  > 扫描源下拉框的取值来自发现阶段对所选设备执行的一次 `scanimage -d <设备> -A` 探测结果，
  > 只列出设备真实支持的源；设备不支持该选项时下拉框置灰并回退到设备默认。
- 扫描结果内嵌预览，可一键打开原图（保存至图片目录）
- 当前用户不在 `scanner` 组时，页面顶部给出加组命令提示

USB eSCL 扫描依赖 `ipp-usb` 与 `avahi-daemon` 的 mDNS 回环发现（通常需 15–20 秒）。

### 4. 高级设置

提供两个**互相独立**的过滤维度，用于解决「厂商自带原生驱动」与「免驱」的共存问题。
界面上以两个子标签呈现：

| 子标签 | 作用 | 生效方式 |
|---|---|---|
| **ipp-usb 整机放行** | 整台设备不被 ipp-usb 接管 | 需重新插拔设备或重启服务 |
| **扫描通道排除** | 仅不走 eSCL 扫描，保留免驱打印 | 立即生效，无需重新插拔 |

#### 4.1 ipp-usb 整机放行（接管过滤）

按设备名称把整台设备加入 ipp-usb 黑名单。

- 生效后 ipp-usb 完全不接管该设备，**打印与扫描一并交还原厂驱动**
- 需重新插拔设备或重启 ipp-usb 服务

**写入路径随 ipp-usb 版本而定**：`/etc/ipp-usb/quirks` 自 **0.9.20** 起才会被扫描，
更早版本只读 `/usr/share/ipp-usb/quirks` 与 `<exe>/ipp-usb-quirks`。
程序会用 `dpkg-query` 读取已安装版本，自动选择有效路径；
保存时若另一条路径下还留着旧版本写的规则文件，会一并删除，避免删掉的规则继续生效。

**段名必须逐字节等于 ipp-usb 的 `MfgAndProduct`**，写错不会报错，只会静默失配。因此：

1. 优先取 `/var/log/ipp-usb/<vid>-<pid>-*.log` 里的 `MfgAndProduct:`（权威值）；
   0.9.31 起日志不再打印该字段，程序会改用 `Manufacturer:` / `Product:`
   按上游同一算法推导，或取 `Loading quirks for model: "..."`
2. 拿不到日志时才按上游 `UsbDeviceInfo.FixUp()` 算法由 USB 描述符推算，并标记为「未核实」，
   添加规则前会弹出风险确认
3. 注意 `MfgAndProduct` **不等于** `iManufacturer + iProduct`：ipp-usb 的 `Manufacturer`
   字段可能为空（实机 `232b:0f8e`：`iManufacturer="Pantum"`，而 `MfgAndProduct="BM4240ADW series"`）
4. 段名里不能有方括号、换行、控制字符或反斜杠，添加时会被直接拒绝

**写盘是"校验 → 原子替换 → 复核 → 失败回滚"**：ipp-usb 加载 quirks 是全有或全无，
任一被扫描的 `.conf` 出现段外键、非法值或段内重复键，服务会直接起不来、所有设备一起失效。
因此保存前先按它的解析规则自校验，写同目录临时文件并回读比对后 `mv` 原子替换，
再用 `ipp-usb status` 复核（该模式自身出错只打印、退出码恒为 0，非 0 只能来自配置解析失败），
复核失败自动回滚到保存前的状态。

**规则语义随版本变化**：

| 版本 | 行为 |
|---|---|
| 0.9.23–0.9.28 | 叠加式：任一命中段为 `true` 即生效，更具体的段写 `blacklist = false` 压不住其他文件的 `true`，**取消放行只能删段** |
| 0.9.29+ | 逐键按匹配权重取胜，更具体的段可以覆盖宽泛的段；段内重复键是硬错误 |
| 0.9.31+ | 新增 HWID 段 `[vvvv:pppp]` / `[vvvv:*]`；其余写法会退化成型号名 glob，永不命中且不报错 |

> deepin / UOS 源里的 ipp-usb 是 **0.9.23**：写 HWID 段完全无效，取消放行只能删段。

保存后会读取设备日志，逐条说明该规则「已生效 / 尚未生效 / 日志里没有这个名称」，
用于确认段名是否写对。

**端口复用冲突诊断（只读）**：ipp-usb 接管设备时会对该设备的**全部** USB 接口
detach 内核驱动，设备若同时暴露 `7/1/2`（usblp 打印类）接口，厂商驱动与 CUPS 的
`usb` 后端就拿不到设备（`lpinfo -v` 里没有 `direct usb://`）。
`usb-max-interfaces` 只限制 IPP 连接数，解决不了这个问题；udev 侧是单实例接管全部设备，
也无法按设备排除——只能把整机加入放行名单。页内「端口复用冲突诊断」会列出这类设备
及触发原因，并支持一键加入放行名单。

#### 4.2 扫描通道排除（sane-airscan blacklist）

写入 `/etc/sane.d/airscan.d/ipp-usb-assistant.conf` 的 `[blacklist]` 段，
只摘掉该设备的 airscan（eSCL）扫描，**IPP 免驱打印完全不受影响**。

- 适用于厂商提供原生 SANE 扫描驱动、但打印仍希望走免驱的一体机
- 规则支持 glob 通配符（如 `Pantum*`），由 sane-airscan 的 `fnmatch` 执行
- **立即生效**，无需重新插拔设备或重启服务
- 放在 `airscan.d/` 下是因为 `conf_load_from_dir()` 会遍历该目录，
  既不干扰用户自己的 `airscan.conf`，又能被可靠加载

**为什么需要 4.2**：在 deepin / UOS 源里的 ipp-usb（0.9.23）上，命中 quirks 的
`blacklist` 后整台设备被放弃（`ErrBlackListed`），没有"只禁扫描"的键，
无法做到「只禁扫描、保留打印」。（`disable-scan` 自 **0.9.34** 起才有。）
而 sane-airscan 提供按设备的 `name` / `model` 过滤，且只作用于自动发现、
与 CUPS 打印链路无关，因此可实现这一粒度。

> **注意**：排除前程序会检查 `/etc/sane.d/dll.conf` **以及** `/etc/sane.d/dll.d/` 下的 drop-in 文件
> 是否还有 airscan 之外的后端（厂商驱动普遍走 drop-in，例如奔图的 `dll.d/pantum_*`）。
> 若没有，排除后该设备的扫描功能将完全不可用，此时会弹出确认提示。

## 从源码构建

### deepin 25 / UOS 25（Qt 6 + DTK 6）

```bash
sudo apt install build-essential cmake debhelper \
     qt6-base-dev qt6-tools-dev \
     libdtk6core-dev libdtk6gui-dev libdtk6widget-dev \
     libcups2-dev libsane-dev pkg-config

./build.sh                # 仅编译
./build.sh --deb          # 编译并打包 deb
./build.sh --clean        # 清理
```

### UOS 20（Qt 5.11 + DTK 5.6）

```bash
sudo apt install build-essential cmake debhelper \
     qtbase5-dev qttools5-dev \
     libdtkcore-dev libdtkgui-dev libdtkwidget-dev \
     libcups2-dev libsane-dev pkg-config

./build-uos.sh            # 仅编译
./build-uos.sh --deb      # 编译并打包 deb（使用 debian-uos/ 元数据）
./build-uos.sh --clean    # 清理
```

两个脚本都会**先单独跑完 AUTOMOC 再整体并行编译**，规避 clean 后首次构建时
`mocs_compilation.cpp.o` 抢跑导致的「moc_*.cpp 不存在」偶发失败。

编译产物均在 `build/ipp-usb-assistant`，两个脚本共用 `build/` 目录，
切换平台前请先 `--clean`。

## 权限模型

由 `src/privileges.{h,cpp}` 统一管理，按**操作需要什么权限**决策，而非按调用模块：

| 类别 | 覆盖操作 | 策略 |
|---|---|---|
| `Never` | `lpinfo`、`driverless`、`lpoptions`、`lsusb`、`airscan-discover`、`scanimage` 等只读探测 | 永不提权 |
| `Auto` | `lpadmin`、`cupsaccept`、`cupsenable`（CUPS 队列管理） | 在 `lpadmin` 组则直跑，否则自动 `pkexec` |
| `Always` | 写 `/etc/cups/ppd`、`systemctl`、`apt-get`、写 quirks 与 airscan 配置 | 必须 root |

要点：

- **所有外部命令都经由 `Privileges` 执行**，包括「以 root 身份落盘配置文件」这类需要喂 stdin 的操作
  （`Privileges::runWithInput` + `tee`），不再由各模块自行拼 `pkexec`。
- 需要 root 的操作在执行前会先检查 `Privileges::polkitAvailable()`，缺 `pkexec` 时直接给出明确提示。

- **写 PPD 即使身在 `lpadmin` 组也需 root**：`/etc/cups/ppd` 为 `root:lp 755`，组 `lp` 只有 `r-x`。
- **`ipp-usb check` 本身不需要 root**（上游 `main.go` 中 check/status 模式均免 root 检查），
  但非 root 枚举 libusb 设备需对 `/dev/bus/usb/*` 有读写权，而 udev 规则已将节点设为
  `root:lp 0664`，因此仅 `lp` 组成员可免提权。
- `Auto` 带一次**失败回退**：明明在 `lpadmin` 组却仍报权限不足时
  （例如管理员改过 CUPS 的 `SystemGroup`），自动改用 `pkexec` 重试一次。
- 启动时若检测到当前用户不在 `lpadmin` 组，环境检测页顶部会显示提示条并给出加组命令
  （`sudo usermod -aG lpadmin $USER`，需注销重登录生效）。

## Qt 版本兼容层

`src/qtcompat.h` 集中处理 Qt 5 / Qt 6 之间的 API 迁移，业务代码统一使用封装后的名字：

| 差异点 | Qt 5 | Qt 6 | 本项目统一为 |
|---|---|---|---|
| `QString::split` 空段过滤 | `QString::SkipEmptyParts`（< 5.14） | `Qt::SkipEmptyParts` | `kSkipEmptyParts` |
| `QButtonGroup` 按 id 点击 | `buttonClicked(int)`（< 5.15） | `idClicked(int)` | `IPP_USB_BUTTON_GROUP_ID_SIGNAL` |
| `QTextStream` UTF-8 | `setCodec("UTF-8")` | `setEncoding(QStringConverter::Utf8)` | `setUtf8Encoding()` |

`CMakeLists.txt` 的对应处理：

- 先 `find_package(Qt6 QUIET)`，未命中再 `REQUIRED` 要求 Qt5，DTK 大版本跟随
- **CUPS 探测带回退**：UOS 20 的 `libcups2-dev` 不提供 `cups.pc`，
  pkg-config 失败时回退到 `find_path(cups/cups.h)` + `find_library(cups)`
- **SANE 探测带回退**：优先 `sane-backends`，未命中再试 `sane`
- 翻译：Qt6 用 `qt_add_translations`，Qt5 用 `qt5_add_translation`
  并显式挂到 `ALL` 目标（否则 `.qm` 不会被生成）

## 国际化

- 全部界面文案已接入 `tr()`，翻译文件见 `translations/`
  （`make ipp-usb-assistant_lupdate` 更新、`lrelease` 生成 `.qm`）
- **应用图标**：SVG 源文件在 `resources/ipp-usb-assistant.svg`，
  多尺寸 PNG 在 `resources/icons/hicolor/`，安装后由桌面项 `Icon=ipp-usb-assistant` 引用

## 自动构建（CI）

仓库自带 `.github/workflows/build-deb.yml`，为 **deepin 25 / UOS 25**（Qt6）构建并发布，
**不依赖外部调度器或额外 PAT**，使用仓库自带的 `GITHUB_TOKEN` 发布 Release。

### 构建矩阵

| 架构 | Runner | 构建镜像 |
|---|---|---|
| amd64 | `ubuntu-24.04` | `linuxdeepin/deepin:crimson` |
| arm64 | `ubuntu-24.04-arm` | `linuxdeepin/deepin:crimson-arm64` |
| loong64 | `ubuntu-24.04` + QEMU | `linuxdeepin/deepin:crimson-loong64` |

在 deepin 官方容器内 `apt install` 依赖后 `cmake` → `make` → `dpkg-buildpackage`，
保证与目标系统库版本一致。

### 发版流程

推送形如 `v*` 的 tag 即自动构建并发布：

```bash
git tag v1.0.2
git push origin v1.0.2
```

流程：三架构并行构建 → 上传 artifact → 聚合生成 Release 并上传全部 `.deb`。
产物直接出现在 [Releases](https://github.com/tonglingcn/ipp-usb-assistant/releases)。

也可在 Actions → **build-deb** → **Run workflow** 手动触发（不带 tag 时只构建，不发 Release）。

### 构建耗时参考

| 架构 | 耗时 | 说明 |
|---|---|---|
| amd64 | 约 4 分钟 | 原生容器 |
| arm64 | 约 3 分钟 | ARM 原生 runner |
| loong64 | 约 28 分钟 | QEMU 模拟编译 Qt6，较慢但可用 |

> **UOS 20 未纳入 CI**：其 Qt5/DTK5 依赖来自 UOS 私有源，暂无公开容器镜像，
> 请用 `./build-uos.sh` 在本地构建。

## 目录结构

```
src/
  main.cpp                 应用入口 + 专业化样式
  mainwindow.{h,cpp}       四页式布局（环境/打印/扫描/高级设置）
  qtcompat.h               Qt5 / Qt6 兼容层
  privileges.{h,cpp}       统一权限层：组检测 + 按操作类型决定提权策略
  envchecker.{h,cpp}       IPP-USB 环境能力检测
  printmanager.{h,cpp}     driverless 发现 + lpadmin 添加队列 + 测试页
  ppdconfig.{h,cpp}        PPD 读取与改写（页面大小 + cupsBackSide 长边翻页）
  printerconfigdialog.{h,cpp}  驱动微调对话框
  printpropertiesdialog.{h,cpp} 打印属性对话框
  addprinterdialog.{h,cpp}  添加打印机对话框
  scannermanager.{h,cpp}   SANE/eSCL 扫描
  advancedsettings.{h,cpp} 高级设置：ipp-usb 整机放行 + 扫描通道排除
  themehelper/focusstyle/twolineitemdelegate  界面细节
debian/                    deepin 25 / UOS 25 打包元数据（Qt6）
debian-uos/                UOS 20 打包元数据（Qt5）
build.sh / build-uos.sh    双平台构建脚本
docs/principles.md         ipp-usb / sane-airscan 源码剖析
```

## 原理

详见 `docs/principles.md`（ipp-usb / sane-airscan 源码剖析）。

## 参与开发

提交前建议本地跑通：

```bash
bash build.sh                  # 编译（Qt6 平台）
dpkg-buildpackage -us -uc -b   # 验证打包
```

如要新增功能，请沿用现有约定：

- 需要提权的操作统一走 `src/privileges.{h,cpp}`，不要自行拼接 `pkexec`
- 界面文案一律使用 `tr()`，并同步更新 `translations/`
- 遇到 Qt 5 / Qt 6 的 API 差异，**加到 `src/qtcompat.h`**，
  不要在业务代码里散落 `#if QT_VERSION` 判断
- 改动涉及 IPP-USB / sane-airscan 行为时，同步更新 `docs/principles.md`

## 许可

本项目基于 **GPL-3.0** 发布，详见 [LICENSE](./LICENSE)。
