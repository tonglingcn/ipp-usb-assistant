#pragma once

#include <QWidget>
#include <QStringList>
#include <QPair>
#include <DLabel>

class QListWidget;
class QPushButton;

DWIDGET_USE_NAMESPACE

/**
 * 高级设置页
 *
 * 提供两个互相独立的过滤维度：
 *
 * 1) 整机放行（ipp-usb quirks）
 *    写入 /etc/ipp-usb/quirks/ipp-usb-driverless-assistant.conf，按设备名称
 *    （iManufacturer + iProduct）匹配，使特定设备完全不被 ipp-usb 接管。
 *    粒度是整机的：打印与扫描一起交给原厂驱动。
 *
 * 2) 扫描排除（sane-airscan blacklist）
 *    写入 /etc/sane.d/airscan.d/ipp-usb-assistant.conf 的 [blacklist] 段，
 *    只让该设备不再通过 airscan（eSCL）提供扫描，IPP 打印完全不受影响。
 *    适用于厂商提供原生 SANE 驱动、但打印仍希望走 ipp-usb 免驱的一体机。
 *
 * 之所以需要 (2)：ipp-usb 的 quirks 命中后整台设备被放弃（ErrBlackListed），
 * 0.9.34 之前没有"只禁扫描"的键（disable-scan 自 0.9.34 起才有），
 * 无法做到"只禁扫描、保留打印"。而 sane-airscan 提供按设备的 name/model 过滤，
 * 且只作用于自动发现，与 CUPS 打印链路无关，正好可以实现这个粒度。
 *
 * 3) 解除黑名单（撤销别人的 blacklist = true）
 *    系统或厂商包会在 /usr/share/ipp-usb/quirks 里把某些机型拉黑，ipp-usb
 *    放弃该设备后不再发布 _uscan._tcp，sane-airscan 就发现不到扫描仪
 *    （免驱打印仍可能正常）。这里只读列出这些段，并可按段解除。
 *
 * 之所以需要 (3)：(1) 是"我们主动放行"，(3) 是"撤销系统自带规则"，
 * 两者方向相反，必须分开呈现，否则用户分不清哪条是自己加的。
 *
 * quirks 语义要点（详见 docs/principles.md）：
 *   - 0.9.23–0.9.28：blacklist 取"任一命中段为 true"，更具体的段写 false
 *     也压不住其他文件的 true，取消黑名单只能改/删原段；
 *   - 0.9.29+：逐键按匹配权重取胜，更具体的段可以覆盖；
 *   - HWID 段（[vvvv:pppp] / [vvvv:*]）自 0.9.31 起才被识别，更早版本会
 *     退化成型号名 glob，永不命中且无任何报错；
 *   - 段名支持 glob（* 与 ?，\ 转义），区分大小写；
 *   - 解析错误是致命的：任一被扫描的 .conf 出现段外键 / 非法值 / 段内重复键，
 *     ipp-usb 启动时 ConfLoad 失败即退出，所有设备一起失效。因此本模块
 *     写盘前自校验、原子替换，并用 ipp-usb 自身复核，失败自动回滚。
 */
class AdvancedSettings : public QWidget
{
    Q_OBJECT
public:
    explicit AdvancedSettings(QWidget *parent = nullptr);

protected:
    void showEvent(QShowEvent *event) override;

private slots:
    void load();
    void save();
    void addRule();
    void removeRule();
    void scanDevices();
    void addDeviceRule(int index);

    void refreshAirscanDevices();
    void addScanExclude();
    void removeScanExclude();
    void saveScanExcludes();
    void excludeDeviceScan(int index);

private:
    void buildUi();
    QWidget *buildIppUsbTab();      // 子标签一：ipp-usb 接管过滤（整机放行）
    QWidget *buildScanExcludeTab(); // 子标签二：扫描通道排除（airscan blacklist）
    QWidget *buildUnblockTab();     // 子标签三：解除系统自带的 quirks 黑名单

    struct Rule {
        QString deviceName;   // iManufacturer + iProduct，例如 "Pantum BM4240ADW series"
        int vid{0};           // 仅用于展示
        int pid{0};
    };

    // sane-airscan [blacklist] 支持的匹配字段。
    // Model = 硬件型号（TXT 记录的 model）；Name = DNS-SD 网络名（含 " (USB)" 后缀）。
    // 两者在 airscan-zeroconf.c 中分别由 zeroconf_device_model() /
    // zeroconf_device_name() 提供，均经 fnmatch 做 glob 匹配。
    enum class ExcludeField {
        Model,
        Name,
    };

    struct ScanExcludeRule {
        QString pattern;      // 支持 glob（由 sane-airscan 的 fnmatch 执行）
        ExcludeField field{ExcludeField::Model};
    };

    // airscan-discover 输出的一条设备记录。
    struct AirscanDevice {
        QString name;   // DNS-SD network name，含 ipp-usb 追加的 " (USB)" 后缀
        QString uri;    // 端点 URI，如 http://127.0.0.1:60000/eSCL/
        QString proto;  // eSCL 或 WSD
    };

    struct UsbDevice {
        int vid{0};
        int pid{0};
        QString manufacturer; // iManufacturer
        QString product;      // iProduct
        QString model;        // quirks 段名，必须等于 ipp-usb 的 MfgAndProduct
        // true = model 取自 ipp-usb 自身输出（check / 设备日志），可直接作为段名；
        // false = 由 USB 描述符推算，可能与 ipp-usb 实际值不符，规则会静默失配。
        bool modelFromIppUsb{false};
    };

    struct DeviceScanResult {
        QList<UsbDevice> devices;
        QString status;
        bool success{false};
    };

    static bool parseIppUsbDevice(const QString &line, UsbDevice &dev);
    // 解析 EnvChecker::lsusbImagingDevices() 的行（已按 IPP-over-USB 规则过滤）
    static bool parseEnvDeviceLine(const QString &line, UsbDevice &dev);
    static bool parseLsusbDevice(const QString &line, UsbDevice &dev);
    static bool queryDeviceName(int vid, int pid, UsbDevice &dev);
    QString formatQuirkSection(const QString &deviceName) const;
    bool isDeviceAllowed(const QString &deviceName) const;
    void refreshDeviceList();
    /// 读 ipp-usb 设备日志，生成每条规则当前是否已被 ipp-usb 采纳的说明文本。
    QString quirksVerificationText() const;
    /// 校验段名并就把要落地的风险提示用户；返回 false 表示用户取消。
    bool confirmRuleName(const QString &name, bool nameFromIppUsb);
    /// 追加一条放行规则（已存在 / 用户取消时返回 false），并刷新各列表。
    bool appendRule(const QString &name, int vid, int pid, bool nameFromIppUsb);

    // ---- 端口复用冲突检测（只读，不写任何配置）----
    // ipp-usb 接管设备时会对该设备当前配置下的**所有** USB 接口 detach 内核驱动
    // （usbio_libusb.go 的 Configure/detachKernelDriver），因此厂商驱动与 CUPS 的
    // usb 后端都拿不到设备。设备同时暴露 7/1/2（usblp）接口时最典型。
    struct PortConflict {
        int vid{0};
        int pid{0};
        QString model;              // 段名，优先取日志里的权威值
        bool modelFromIppUsb{false};
        QStringList reasons;        // 触发的信号
    };

    struct PortConflictResult {
        QList<PortConflict> conflicts;
        QString status;
    };

    void detectPortConflicts();
    void refreshConflictList();
    void addConflictRule(int index);

    // ---- 解除黑名单（改写系统自带的 quirks 段，需 root）----
    // 系统/厂商包常在 /usr/share/ipp-usb/quirks 里写 blacklist = true，
    // ipp-usb 放弃该设备后不再发布 _uscan._tcp，sane-airscan 因此发现不到扫描仪。
    struct BlacklistEntry {
        QString section;            // 段名，可能是 glob
        QString filePath;           // 来源文件
        int line{0};                // blacklist 键所在行
        QString package;            // dpkg -S 查到的属主包，空 = 非包文件
        QStringList models;         // 命中的已连接设备名（ipp-usb 的匹配键）
        QStringList devices;        // 同上，带 vid:pid，用于展示
        QList<QPair<int, int>> ids; // 命中设备的 VID:PID，用于精确触发 udev
    };

    struct BlacklistScanResult {
        QList<BlacklistEntry> entries;
        QString status;
    };

    struct UnblockResult {
        bool ok{false};
        QString message;
    };

    void refreshBlacklists();
    void refreshBlacklistList();
    void unblockBlacklist(int index);

    // ---- 扫描排除（sane-airscan）----
    static bool parseAirscanDevice(const QString &line, AirscanDevice &dev);
    static bool hasAlternativeSaneBackend();
    bool isScanExcluded(const QString &pattern, ExcludeField field) const;
    bool writeScanExcludeFile(QString *errorText) const;
    QString renderScanExcludeFile() const;
    void refreshAirscanList();
    void refreshScanExcludeList();
    void loadScanExcludes();
    void addExcludeRule(const QString &pattern, ExcludeField field);

    QList<Rule> m_rules;
    QList<UsbDevice> m_devices;
    bool m_hasScanned{false};
    bool m_scanRunning{false};

    QListWidget *m_deviceList{};
    DLabel *m_deviceStatus{};
    QPushButton *m_btnRefreshDevices{};

    QList<PortConflict> m_conflicts;
    bool m_conflictRunning{false};
    QListWidget *m_conflictList{};
    DLabel *m_conflictStatus{};
    QPushButton *m_btnDetectConflicts{};

    QList<BlacklistEntry> m_blacklists;
    bool m_blacklistScanRunning{false};
    bool m_hasScannedBlacklists{false};
    bool m_unblockRunning{false};
    QListWidget *m_blacklistList{};
    DLabel *m_blacklistStatus{};
    QPushButton *m_btnRefreshBlacklists{};

    QListWidget *m_list{};
    DLabel *m_status{};
    QPushButton *m_btnAdd{};
    QPushButton *m_btnRemove{};
    QPushButton *m_btnSave{};
    QPushButton *m_btnReload{};

    QList<ScanExcludeRule> m_scanExcludes;
    QList<AirscanDevice> m_airscanDevices;
    bool m_airscanScanRunning{false};

    QListWidget *m_airscanList{};
    DLabel *m_airscanStatus{};
    QPushButton *m_btnRefreshAirscan{};

    QListWidget *m_scanExcludeList{};
    DLabel *m_scanExcludeStatus{};
    QPushButton *m_btnAddExclude{};
    QPushButton *m_btnRemoveExclude{};
    QPushButton *m_btnSaveExclude{};
};
