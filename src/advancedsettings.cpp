#include "advancedsettings.h"
#include "privileges.h"
#include "envchecker.h"

#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPushButton>
#include <QInputDialog>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QMap>
#include <QSet>
#include <QTextStream>
#include <QRegularExpression>
#include <QRegularExpressionMatch>
#include <QLabel>
#include <QTabWidget>
#include <QFrame>
#include <QFrame>
#include <QShowEvent>
#include <QFutureWatcher>
#include <QtConcurrent>
#include <QScrollArea>
#include <QEvent>
#include <QThread>
#include <QTimer>

#include <algorithm>

#include <DMessageBox>

namespace {

// ipp-usb 0.9.20 起才会扫描 /etc/ipp-usb/quirks；更早版本只读
// /usr/share/ipp-usb/quirks 与 <exe>/ipp-usb-quirks，写 /etc 会静默失效。
constexpr char kQuirkPathEtc[] = "/etc/ipp-usb/quirks/ipp-usb-driverless-assistant.conf";
constexpr char kQuirkPathUsr[] = "/usr/share/ipp-usb/quirks/ipp-usb-driverless-assistant.conf";

// ipp-usb 的设备日志目录。日志里的 MfgAndProduct 与 Device quirks 段是
// 唯一能确认"段名是否写对、规则是否被采纳"的权威来源。
constexpr char kIppUsbLogDir[] = "/var/log/ipp-usb";

// sane-airscan 配置路径。conf_load_from_dir() 会先读 <dir>/airscan.conf，
// 再 opendir 遍历 <dir>/airscan.d/ 下的全部文件（无后缀过滤），
// 因此放在 airscan.d/ 下既会被加载，又不会覆盖用户自己的 airscan.conf。
constexpr char kAirscanPath[] = "/etc/sane.d/airscan.d/ipp-usb-assistant.conf";

// 去掉 INI 值两侧的空白与成对引号：  "Xerox*"  ->  Xerox*
QString dequote(const QString &raw)
{
    QString v = raw.trimmed();
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"')
                          || (v.front() == '\'' && v.back() == '\'')))
        v = v.mid(1, v.size() - 2);
    return v.trimmed();
}

// 按 airscan 的配置格式加引号。含引号会破坏 INI 解析，直接拒绝。
QString quoteIniValue(const QString &value)
{
    return QStringLiteral("\"%1\"").arg(value);
}

QString readFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    return QString::fromUtf8(f.readAll());
}

QString extractLsusbString(const QString &block, const QString &key)
{
    QRegularExpression re(key + R"(\s+\d+\s+(.*))");
    auto m = re.match(block);
    if (!m.hasMatch())
        return QString();
    QString v = m.captured(1).trimmed();
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
        v = v.mid(1, v.size() - 2);
    return v.trimmed();
}

// 复刻 ipp-usb 的 UsbDeviceInfo.FixUp() 算法：
//   MfgAndProduct = ProductName
//   if !strings.HasPrefix(ProductName, Manufacturer):
//       MfgAndProduct = Manufacturer + " " + ProductName
// 这是 ipp-usb 用于匹配 quirks 段名的真实键，必须与之一致，
// 否则写出的放行规则段名无法命中，blacklist 永不生效。
//
// 注意：上游用的是 strings.HasPrefix，**区分大小写**，此处必须一致。
// 另注意：ipp-usb 的 Manufacturer 字段并不等于 USB 的 iManufacturer
// （实机 232b:0f8e：iManufacturer="Pantum"，而 ipp-usb 的 Manufacturer 为空，
//  MfgAndProduct="BM4240ADW series"），所以本函数只能作为最后兜底，
// 优先使用 mfgAndProductFromLog() / ipp-usb check 给出的权威值。
QString computeMfgAndProduct(const QString &manufacturer, const QString &product)
{
    const QString mfg = manufacturer.trimmed();
    const QString prod = product.trimmed();
    if (prod.startsWith(mfg))
        return prod;
    if (!mfg.isEmpty() && !prod.isEmpty())
        return mfg + " " + prod;
    return prod.isEmpty() ? mfg : prod;
}

// 解析用户输入的 VID:PID。支持 "232b:5f20"、"232b 5f20"、"232b/5f20"、
// "232b-5f20"、"232b,5f20" 以及纯 "5f20"（仅 PID）形式。
// 整个输入必须就是 VID:PID 形态：早先的实现是"从任意文本里抽十六进制片段"，
// 会把设备名误判成 VID:PID（如 "Pantum M6600NW series" 被抽成 a:6600），
// 导致手动输入设备名的路径永远走不通。
bool parseVidPid(const QString &raw, int &vid, int &pid)
{
    vid = -1;
    pid = -1;
    const QString s = raw.trimmed();
    if (s.isEmpty())
        return false;

    static const QRegularExpression pairRe(
        QStringLiteral(R"(^([0-9a-fA-F]{1,4})\s*[:/,\-]\s*([0-9a-fA-F]{1,4})$)"));
    static const QRegularExpression pairSpaceRe(
        QStringLiteral(R"(^([0-9a-fA-F]{4})\s+([0-9a-fA-F]{4})$)"));
    static const QRegularExpression pidOnlyRe(QStringLiteral(R"(^([0-9a-fA-F]{4})$)"));

    auto m = pairRe.match(s);
    if (!m.hasMatch())
        m = pairSpaceRe.match(s);
    if (m.hasMatch()) {
        bool okV = false, okP = false;
        vid = m.captured(1).toInt(&okV, 16);
        pid = m.captured(2).toInt(&okP, 16);
        return okV && okP;
    }

    m = pidOnlyRe.match(s);
    if (m.hasMatch()) {
        bool okP = false;
        pid = m.captured(1).toInt(&okP, 16);
        return okP;
    }
    return false;
}

QString ippUsbPackageVersion()
{
    QString out;
    const int code = Privileges::run(QStringLiteral("dpkg-query"),
                                     {QStringLiteral("-W"),
                                      QStringLiteral("-f=${Version}"),
                                      QStringLiteral("ipp-usb")},
                                     Privileges::Elevation::Never, &out, nullptr, 5000);
    return code == 0 ? out.trimmed() : QString();
}

// /etc/ipp-usb/quirks 自 0.9.20 起才被扫描。探测不到版本时维持既有行为（写 /etc），
// 因为拿不到版本时更可能是包管理器不可用，而不是老版本 ipp-usb。
bool supportsEtcQuirksDir()
{
    const QString version = ippUsbPackageVersion();
    if (version.isEmpty())
        return true;

    static const QRegularExpression re(QStringLiteral(R"(^(\d+)\.(\d+)\.(\d+))"));
    const auto m = re.match(version);
    if (!m.hasMatch())
        return true;

    const int major = m.captured(1).toInt();
    const int minor = m.captured(2).toInt();
    const int patch = m.captured(3).toInt();
    if (major != 0)
        return major > 0;
    if (minor != 9)
        return minor > 9;
    return patch >= 20;
}

QString activeQuirksPath()
{
    return QLatin1String(supportsEtcQuirksDir() ? kQuirkPathEtc : kQuirkPathUsr);
}

QString inactiveQuirksPath()
{
    return QLatin1String(supportsEtcQuirksDir() ? kQuirkPathUsr : kQuirkPathEtc);
}

// 读原始字节（不做 Text 模式的换行转换），用于写盘后的回读校验。
QByteArray readFileBytes(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QByteArray();
    return f.readAll();
}

// ---------------------------------------------------------------------------
// ipp-usb 设备日志解析
//
// 日志格式随版本变化，必须同时兼容两种：
//   ≤0.9.30  设备信息里直接给 `MfgAndProduct:`；quirks 块形如
//            `Device quirks:` + `from [段] (文件:行)` + `键 = 值`
//   ≥0.9.31  不再打印 MfgAndProduct，改为 `Manufacturer:` / `Product:`，
//            并新增 `Loading quirks for model: "..."`；quirks 块形如
//            `HWID quirks:` / `Device quirks:` + `  [段]` + `    ; (文件:行)`
//            + `    键 = 值`，空块打印 `<标题>: EMPTY`
// 两代的匹配键算法一致：Product 若不以 Manufacturer 开头，则加厂商前缀。
// 日志每行都带 `DD-MM-YYYY HH:MM:SS: ` 时间戳前缀，解析前先剥掉。
// ---------------------------------------------------------------------------

struct QuirkLogEntry {
    QString section;   // 命中的段名（可能是 HWID 形式）
    QString origin;    // 文件:行
    QString value;
};

struct UsbInterfaceRow {
    int config{0};
    int number{0};
    int alt{0};
    int cls{0};
    int subClass{0};
    int proto{0};
    bool ipp{false};   // 日志里以 * 标记的 IPP-over-USB 接口
};

struct QuirkLogSession {
    QString ident;
    QString model;         // MfgAndProduct（≤0.9.30）
    QString loadingModel;  // ≥0.9.31 的权威匹配键
    QString manufacturer;
    QString product;
    bool hasDeviceQuirks{false};
    QMap<QString, QuirkLogEntry> quirks;   // 同名键后出现覆盖先出现
    QList<UsbInterfaceRow> interfaces;

    QString matchKey() const
    {
        if (!loadingModel.isEmpty())
            return loadingModel;
        if (!model.isEmpty())
            return model;
        return computeMfgAndProduct(manufacturer, product);
    }
};

QString stripLogTimestamp(const QString &line)
{
    static const QRegularExpression re(
        QStringLiteral(R"(^\d{2}-\d{2}-\d{4}\s+\d{2}:\d{2}:\d{2}:\s*)"));
    const auto m = re.match(line);
    return m.hasMatch() ? line.mid(m.capturedLength()) : line;
}

QList<QuirkLogSession> parseQuirkLog(const QString &text)
{
    static const QRegularExpression reSessionOld(
        QStringLiteral(R"(^\+?\s*(?:PNP\s+)?Bus\s+\d+\s+Device\s+\d+:\s*added\b)"));
    static const QRegularExpression reSessionNew(
        QStringLiteral(R"(^Found new device\.\s*VID:PID\s*=)"));
    static const QRegularExpression reIdent(QStringLiteral(R"(^Ident:\s*(.*)$)"));
    static const QRegularExpression reMfgAndProduct(QStringLiteral(R"(^MfgAndProduct:\s*(.*)$)"));
    static const QRegularExpression reLoadingModel(
        QStringLiteral(R"(^Loading quirks for model:\s*\"(.*)\"\s*$)"));
    static const QRegularExpression reMfg(QStringLiteral(R"(^Manufacturer:\s*(.*)$)"));
    static const QRegularExpression reProduct(QStringLiteral(R"(^Product:\s*(.*)$)"));
    static const QRegularExpression reBlockTitle(
        QStringLiteral(R"(^(HWID quirks|Device quirks):\s*(EMPTY)?\s*$)"));
    static const QRegularExpression reFromOld(
        QStringLiteral(R"(^from \[(.*)\]\s*\((.*)\)\s*$)"));
    static const QRegularExpression reSectionNew(QStringLiteral(R"(^\[(.*)\]\s*$)"));
    static const QRegularExpression reOriginNew(QStringLiteral(R"(^;\s*\((.*)\)\s*$)"));
    static const QRegularExpression reKeyValue(
        QStringLiteral(R"(^([A-Za-z][A-Za-z0-9\-]*)\s*=\s*(.*)$)"));
    static const QRegularExpression reIfaceRow(
        QStringLiteral(R"(^(\*)?\s*(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s*$)"));

    QList<QuirkLogSession> sessions;
    QuirkLogSession cur;
    bool inQuirks = false;
    bool inIfaces = false;
    QString section;
    QString origin;

    auto flush = [&]() {
        if (!cur.ident.isEmpty() || !cur.quirks.isEmpty() || !cur.interfaces.isEmpty()
            || !cur.matchKey().isEmpty()) {
            sessions.append(cur);
        }
        cur = QuirkLogSession();
        inQuirks = false;
        inIfaces = false;
        section.clear();
        origin.clear();
    };

    for (const QString &raw : text.split('\n')) {
        const QString line = stripLogTimestamp(raw).trimmed();
        if (line.isEmpty()) {   // 空行结束 quirks 块与接口表
            inQuirks = false;
            inIfaces = false;
            continue;
        }

        if (reSessionOld.match(line).hasMatch() || reSessionNew.match(line).hasMatch()) {
            flush();
            continue;
        }

        auto m = reBlockTitle.match(line);
        if (m.hasMatch()) {
            const bool isDevice = m.captured(1) == QLatin1String("Device quirks");
            if (isDevice && cur.hasDeviceQuirks)
                flush();   // 同一文件里的下一次会话
            if (isDevice)
                cur.hasDeviceQuirks = true;
            inQuirks = true;
            inIfaces = false;
            section.clear();
            origin.clear();
            continue;
        }

        if (line == QLatin1String("USB interfaces:")) {
            inIfaces = true;
            inQuirks = false;
            continue;
        }

        if (inIfaces) {
            m = reIfaceRow.match(line);
            if (m.hasMatch()) {
                UsbInterfaceRow row;
                row.ipp = !m.captured(1).isEmpty();
                row.config = m.captured(2).toInt();
                row.number = m.captured(3).toInt();
                row.alt = m.captured(4).toInt();
                row.cls = m.captured(5).toInt();
                row.subClass = m.captured(6).toInt();
                row.proto = m.captured(7).toInt();
                cur.interfaces.append(row);
            }
            continue;   // 表头行不匹配，直接跳过
        }

        m = reIdent.match(line);
        if (m.hasMatch()) {
            cur.ident = m.captured(1).trimmed();
            continue;
        }

        m = reMfgAndProduct.match(line);
        if (m.hasMatch()) {
            cur.model = m.captured(1).trimmed();
            continue;
        }

        m = reLoadingModel.match(line);
        if (m.hasMatch()) {
            cur.loadingModel = m.captured(1);
            continue;
        }

        m = reMfg.match(line);
        if (m.hasMatch()) {
            cur.manufacturer = m.captured(1).trimmed();
            continue;
        }

        m = reProduct.match(line);
        if (m.hasMatch()) {
            cur.product = m.captured(1).trimmed();
            continue;
        }

        if (!inQuirks)
            continue;

        m = reFromOld.match(line);
        if (m.hasMatch()) {
            section = m.captured(1).trimmed();
            origin = m.captured(2).trimmed();
            continue;
        }

        m = reSectionNew.match(line);
        if (m.hasMatch()) {
            section = m.captured(1).trimmed();
            origin.clear();
            continue;
        }

        m = reOriginNew.match(line);
        if (m.hasMatch()) {
            origin = m.captured(1).trimmed();
            continue;
        }

        m = reKeyValue.match(line);
        if (m.hasMatch()) {
            QuirkLogEntry e;
            e.section = section;
            e.origin = origin;
            e.value = m.captured(2).trimmed();
            cur.quirks.insert(m.captured(1).toLower(), e);
        }
    }
    flush();
    return sessions;
}

// 设备日志：当前 .log 与轮转出来的 .log.N.gz 都要读——会话头（Ident /
// MfgAndProduct / quirks / USB interfaces）可能已经被轮转走，只看 .log 会一无所获。
// 按修改时间从旧到新返回，靠后的会话覆盖旧值。
QStringList deviceLogFiles(int vid, int pid)
{
    QDir dir{QLatin1String(kIppUsbLogDir)};
    const QString prefix = QStringLiteral("%1-%2-")
                               .arg(vid, 4, 16, QLatin1Char('0'))
                               .arg(pid, 4, 16, QLatin1Char('0'));
    QStringList names = dir.entryList({prefix + QStringLiteral("*.log"),
                                       prefix + QStringLiteral("*.log.*.gz")},
                                      QDir::Files, QDir::Time);
    std::reverse(names.begin(), names.end());
    return names;
}

QString readLogFile(const QString &path)
{
    if (!path.endsWith(QLatin1String(".gz")))
        return readFile(path);

    QString out;
    if (Privileges::run(QStringLiteral("zcat"), {QStringLiteral("--"), path},
                        Privileges::Elevation::Never, &out, nullptr, 15000) != 0)
        return QString();
    return out;
}

// 从 ipp-usb 设备日志里取该设备的匹配键（段名的权威值），
// 优先于任何由 USB 描述符推算的结果。
QString mfgAndProductFromLog(int vid, int pid)
{
    const QDir dir{QLatin1String(kIppUsbLogDir)};
    QString result;
    for (const QString &name : deviceLogFiles(vid, pid)) {
        const QString text = readLogFile(dir.filePath(name));
        if (text.isEmpty())
            continue;
        for (const QuirkLogSession &s : parseQuirkLog(text)) {
            const QString key = s.matchKey();
            if (!key.isEmpty())
                result = key;   // 同一文件内靠后的会话更新
        }
    }
    return result;
}

// 该设备最近一次被识别时的 USB 接口表，用于判断是否暴露 7/1/2（usblp）接口。
QList<UsbInterfaceRow> interfacesFromLog(int vid, int pid)
{
    const QDir dir{QLatin1String(kIppUsbLogDir)};
    QList<UsbInterfaceRow> result;
    for (const QString &name : deviceLogFiles(vid, pid)) {
        const QString text = readLogFile(dir.filePath(name));
        if (text.isEmpty())
            continue;
        for (const QuirkLogSession &s : parseQuirkLog(text)) {
            if (!s.interfaces.isEmpty())
                result = s.interfaces;
        }
    }
    return result;
}

struct QuirkLogState {
    bool blacklisted{false};
    bool noQuirks{false};   // 该设备最近一次会话没有命中任何 quirks 段
    bool fromHwid{false};   // 命中的是 HWID 段
    QString section;
    QString origin;

    QString source() const
    {
        if (section.isEmpty())
            return origin;
        if (origin.isEmpty())
            return QStringLiteral("[%1]").arg(section);
        return QStringLiteral("[%1] (%2)").arg(section, origin);
    }
};

bool isHwidSectionName(const QString &section)
{
    static const QRegularExpression re(
        QStringLiteral(R"(^[0-9a-fA-F]{4}:(?:[0-9a-fA-F]{4}|\*)$)"));
    return re.match(section).hasMatch();
}

// 解析全部设备日志，得到每台设备最近一次被 ipp-usb 识别时实际采纳的 blacklist 值。
QMap<QString, QuirkLogState> quirkStatesFromLogs()
{
    QMap<QString, QuirkLogState> states;

    const QDir dir{QLatin1String(kIppUsbLogDir)};
    QStringList files = dir.entryList({QStringLiteral("*.log"),
                                       QStringLiteral("*.log.*.gz")},
                                      QDir::Files, QDir::Time);
    std::reverse(files.begin(), files.end());   // 最旧在前，靠后的会话覆盖旧值
    for (const QString &name : files) {
        const QString text = readLogFile(dir.filePath(name));
        if (text.isEmpty())
            continue;
        for (const QuirkLogSession &s : parseQuirkLog(text)) {
            const QString key = s.matchKey();
            if (key.isEmpty())
                continue;

            QuirkLogState state;
            const auto it = s.quirks.constFind(QStringLiteral("blacklist"));
            if (it == s.quirks.constEnd()) {
                state.noQuirks = true;
            } else {
                state.blacklisted =
                    it->value.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0;
                state.section = it->section;
                state.origin = it->origin;
                state.fromHwid = isHwidSectionName(it->section);
            }
            states.insert(key, state);   // 靠后的会话覆盖旧值
        }
    }
    return states;
}

// ---------------------------------------------------------------------------
// quirks 文件写盘前的自校验
//
// ipp-usb 的 quirks 加载是"全有或全无"：任一被扫描的 .conf 出现段外键、
// 非法值（0.9.29+ 还包括段内重复键），readFile 就会返回错误，
// LoadQuirksSet → ConfLoad → main.go 的 InitLog.Check 直接 os.Exit(1)，
// 结果是 ipp-usb 服务起不来、所有设备一起失效。
// 未知键会被静默忽略，但本程序只生成已知键，出现未知键即视为生成逻辑有误。
// ---------------------------------------------------------------------------
bool validateQuirksText(const QString &text, QString *error)
{
    auto fail = [error](const QString &msg) {
        if (error)
            *error = msg;
        return false;
    };

    static const QStringList boolKeys{QStringLiteral("blacklist"),
                                      QStringLiteral("disable-fax")};
    static const QStringList enumKeys{QStringLiteral("init-reset")};
    static const QStringList durationKeys{QStringLiteral("init-delay"),
                                          QStringLiteral("request-delay")};
    static const QStringList uintKeys{QStringLiteral("usb-max-interfaces")};

    QString section;
    QSet<QString> keysInSection;
    const QStringList lines = text.split('\n');

    for (int i = 0; i < lines.size(); ++i) {
        const int lineNo = i + 1;
        const QString line = lines.at(i).trimmed();
        if (line.isEmpty() || line.startsWith('#') || line.startsWith(';'))
            continue;

        if (line.startsWith('[')) {
            if (!line.endsWith(']'))
                return fail(QObject::tr("第 %1 行：段名不完整（缺少右方括号）。").arg(lineNo));
            section = line.mid(1, line.size() - 2).trimmed();
            if (section.isEmpty())
                return fail(QObject::tr("第 %1 行：段名为空。").arg(lineNo));
            if (section.contains('[') || section.contains(']'))
                return fail(QObject::tr("第 %1 行：段名不能包含方括号。").arg(lineNo));
            keysInSection.clear();
            continue;
        }

        const int eq = line.indexOf('=');
        if (eq <= 0)
            return fail(QObject::tr("第 %1 行：无法解析为“键 = 值”。").arg(lineNo));
        const QString key = line.left(eq).trimmed();
        const QString value = line.mid(eq + 1).trimmed();

        if (section.isEmpty())
            return fail(QObject::tr("第 %1 行：键 %2 出现在任何段之外，ipp-usb 会因此加载失败。")
                            .arg(lineNo)
                            .arg(key));
        if (keysInSection.contains(key))
            return fail(QObject::tr("第 %1 行：段 [%2] 内重复定义键 %3。")
                            .arg(lineNo)
                            .arg(section, key));
        keysInSection.insert(key);

        if (key.startsWith(QLatin1String("http-")))
            continue;   // HTTP 头覆盖，值任意

        if (boolKeys.contains(key)) {
            if (value != QLatin1String("true") && value != QLatin1String("false"))
                return fail(QObject::tr("第 %1 行：%2 必须是 true 或 false。").arg(lineNo).arg(key));
        } else if (enumKeys.contains(key)) {
            if (value != QLatin1String("none") && value != QLatin1String("soft")
                && value != QLatin1String("hard"))
                return fail(QObject::tr("第 %1 行：%2 必须是 none、soft 或 hard。")
                                .arg(lineNo)
                                .arg(key));
        } else if (durationKeys.contains(key) || uintKeys.contains(key)) {
            bool ok = false;
            const uint v = value.toUInt(&ok);
            if (!ok)
                return fail(QObject::tr("第 %1 行：%2 必须是纯数字（0.9.23 只认整数毫秒）。")
                                .arg(lineNo)
                                .arg(key));
            if (uintKeys.contains(key) && v < 1)
                return fail(QObject::tr("第 %1 行：%2 必须 ≥ 1。").arg(lineNo).arg(key));
        } else {
            return fail(QObject::tr("第 %1 行：未知键 %2。").arg(lineNo).arg(key));
        }
    }
    return true;
}

// 以 root 身份原子替换配置文件：先写同目录临时文件并回读校验，再用 mv 原子替换。
// 任何一步失败都不会动到正式文件，因此无需额外的备份文件。
bool writeFileAtomic(const QString &path, const QByteArray &data, QString *errorText)
{
    auto fail = [errorText](const QString &msg) {
        if (errorText)
            *errorText = msg;
        return false;
    };

    if (!Privileges::polkitAvailable())
        return fail(QObject::tr("未找到 pkexec，无法以 root 身份写入 %1。").arg(path));

    const QString dir = QFileInfo(path).absolutePath();
    const QString tmp = path + QStringLiteral(".tmp");
    QString err;

    if (Privileges::run(QStringLiteral("mkdir"), {QStringLiteral("-p"), dir},
                        Privileges::Elevation::Always, nullptr, &err, 10000) != 0)
        return fail(QObject::tr("无法创建 %1 目录：%2").arg(dir, err.trimmed()));

    auto dropTmp = [&tmp]() {
        Privileges::run(QStringLiteral("rm"), {QStringLiteral("-f"), tmp},
                        Privileges::Elevation::Always, nullptr, nullptr, 10000);
    };

    if (Privileges::runWithInput(QStringLiteral("tee"), {tmp},
                                 Privileges::Elevation::Always, data,
                                 nullptr, &err, 30000) != 0) {
        dropTmp();
        return fail(QObject::tr("写入临时文件失败：%1").arg(err.trimmed()));
    }

    if (readFileBytes(tmp) != data) {
        dropTmp();
        return fail(QObject::tr("写入 %1 后回读内容不一致，已放弃本次保存。").arg(tmp));
    }

    if (Privileges::run(QStringLiteral("mv"), {QStringLiteral("-f"), tmp, path},
                        Privileges::Elevation::Always, nullptr, &err, 10000) != 0) {
        dropTmp();
        return fail(QObject::tr("替换 %1 失败：%2").arg(path, err.trimmed()));
    }
    return true;
}

enum class IppUsbConfigCheck { Ok, Broken, Unknown };

// 用 ipp-usb 自身复核刚写下的配置：任何模式启动时都先 ConfLoad()，
// 解析失败即 os.Exit(1)；status 模式自身出错只打印不退出（退出码恒为 0），
// 因此非 0 退出码只可能来自配置解析失败。
IppUsbConfigCheck checkIppUsbConfig(QString *detail)
{
    QString out, err;
    const int code = Privileges::run(QStringLiteral("ipp-usb"), {QStringLiteral("status")},
                                     Privileges::Elevation::Never, &out, &err, 15000);
    if (code == 0)
        return IppUsbConfigCheck::Ok;
    if (code < 0)   // 进程都没起来（未安装等），无法复核
        return IppUsbConfigCheck::Unknown;
    if (detail)
        *detail = (err.trimmed().isEmpty() ? out : err).trimmed();
    return IppUsbConfigCheck::Broken;
}

// ---------------------------------------------------------------------------
// 解除黑名单：扫描别人的 quirks 文件
//
// ipp-usb 的 readDir 只加载目录下的**普通** *.conf 文件（Go 的 os.FileInfo
// 来自 Lstat，符号链接的 IsRegular() 为 false，同样不会被加载），
// 因此这里按同一规则枚举，备份文件（*.bak）与临时文件天然不会被读到。
// ---------------------------------------------------------------------------
QStringList quirkConfFiles()
{
    QStringList files;
    for (const QString &dirPath : {QStringLiteral("/usr/share/ipp-usb/quirks"),
                                   QStringLiteral("/etc/ipp-usb/quirks")}) {
        QDir dir(dirPath);
        const QStringList names =
            dir.entryList({QStringLiteral("*.conf")}, QDir::Files, QDir::Name);
        for (const QString &name : names) {
            const QString path = dir.filePath(name);
            if (QFileInfo(path).isSymLink())
                continue;
            files << path;
        }
    }
    return files;
}

struct QuirkConfSection {
    QString name;
    int headerLine{0};
    int blacklistLine{0};      // 0 = 该段没有 blacklist 键
    bool blacklistTrue{false};
};

QList<QuirkConfSection> parseQuirkConfSections(const QString &text)
{
    static const QRegularExpression reSection(QStringLiteral(R"(^\[([^\]]*)\]\s*$)"));

    QList<QuirkConfSection> sections;
    const QStringList lines = text.split('\n');
    for (int i = 0; i < lines.size(); ++i) {
        const QString line = lines.at(i).trimmed();
        if (line.isEmpty() || line.startsWith('#') || line.startsWith(';'))
            continue;

        const auto m = reSection.match(line);
        if (m.hasMatch()) {
            QuirkConfSection sec;
            sec.name = m.captured(1).trimmed();
            sec.headerLine = i + 1;
            sections.append(sec);
            continue;
        }

        const int eq = line.indexOf('=');
        if (eq <= 0 || sections.isEmpty())
            continue;
        const QString key = line.left(eq).trimmed();
        if (key.compare(QStringLiteral("blacklist"), Qt::CaseInsensitive) != 0)
            continue;

        QuirkConfSection &sec = sections.last();
        sec.blacklistLine = i + 1;
        sec.blacklistTrue =
            line.mid(eq + 1).trimmed().compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0;
    }
    return sections;
}

// ipp-usb 用 Go 的 path.Match 把段名与设备名做 glob 匹配：* 与 ? 不跨越 '/'，
// 区分大小写，支持 [..] 字符类与 \ 转义。这里复刻同一语义。
bool quirkSectionMatches(const QString &section, const QString &deviceName)
{
    QString rx;
    rx.reserve(section.size() * 2 + 8);
    int i = 0;
    while (i < section.size()) {
        const QChar c = section.at(i);
        if (c == QLatin1Char('*')) {
            rx += QLatin1String("[^/]*");
            ++i;
        } else if (c == QLatin1Char('?')) {
            rx += QLatin1String("[^/]");
            ++i;
        } else if (c == QLatin1Char('\\')) {
            if (i + 1 < section.size()) {
                rx += QRegularExpression::escape(QString(section.at(i + 1)));
                i += 2;
            } else {
                rx += QRegularExpression::escape(QString(c));
                ++i;
            }
        } else if (c == QLatin1Char('[')) {
            int j = i + 1;
            if (j < section.size() && (section.at(j) == QLatin1Char('!')
                                       || section.at(j) == QLatin1Char('^')))
                ++j;
            if (j < section.size() && section.at(j) == QLatin1Char(']'))
                ++j;
            while (j < section.size() && section.at(j) != QLatin1Char(']'))
                ++j;
            if (j >= section.size()) {   // 未闭合，按字面量处理
                rx += QRegularExpression::escape(QString(c));
                ++i;
                continue;
            }
            QString cls = section.mid(i + 1, j - i - 1);
            if (cls.startsWith(QLatin1Char('!')))
                cls = QLatin1Char('^') + cls.mid(1);
            cls.replace(QLatin1String("\\"), QLatin1String("\\\\"));
            rx += QLatin1Char('[') + cls + QLatin1Char(']');
            i = j + 1;
        } else {
            rx += QRegularExpression::escape(QString(c));
            ++i;
        }
    }

    const QRegularExpression re(QStringLiteral("\\A%1\\z").arg(rx));
    return re.match(deviceName).hasMatch();
}

// 把指定段内的 blacklist = true 改成 false，其余内容逐字节保持不变。
// 段内若已存在多个 blacklist 键则拒绝：0.9.29+ 把段内重复键视为致命错误，
// 改完会让 ipp-usb 起不来。
bool disableBlacklistInSection(const QString &text, const QString &section,
                               QString *outText, QString *error)
{
    static const QRegularExpression reSection(QStringLiteral(R"(^\s*\[([^\]]*)\]\s*$)"));
    static const QRegularExpression reBlacklist(
        QStringLiteral(R"(^(\s*blacklist\s*=\s*)true(\s*)$)"),
        QRegularExpression::CaseInsensitiveOption);

    QStringList lines = text.split('\n');
    QString cur;
    int blacklistKeys = 0;
    bool changed = false;

    for (int i = 0; i < lines.size(); ++i) {
        const auto m = reSection.match(lines.at(i));
        if (m.hasMatch()) {
            cur = m.captured(1).trimmed();
            continue;
        }
        if (cur != section)
            continue;

        const QString trimmed = lines.at(i).trimmed();
        if (trimmed.isEmpty() || trimmed.startsWith('#') || trimmed.startsWith(';'))
            continue;
        const int eq = trimmed.indexOf('=');
        if (eq <= 0)
            continue;
        if (trimmed.left(eq).trimmed().compare(QStringLiteral("blacklist"),
                                               Qt::CaseInsensitive) != 0)
            continue;

        ++blacklistKeys;
        const auto b = reBlacklist.match(lines.at(i));
        if (b.hasMatch()) {
            lines[i] = b.captured(1) + QStringLiteral("false") + b.captured(2);
            changed = true;
        }
    }

    if (blacklistKeys > 1) {
        if (error) {
            *error = QObject::tr("段 [%1] 内有多个 blacklist 键，ipp-usb 0.9.29+ 会因此"
                                 "加载失败，请手动整理该段后再解除。").arg(section);
        }
        return false;
    }
    if (!changed) {
        if (error)
            *error = QObject::tr("段 [%1] 内没有 blacklist = true，无需改动。").arg(section);
        return false;
    }

    if (outText)
        *outText = lines.join('\n');
    return true;
}

// 第三方 quirks 文件只做结构校验：它们的键与取值随 ipp-usb 版本变化
// （0.9.23 不认 disable-scan，0.9.31+ 才有 mfg/model，init-delay 各版本取值格式也不同），
// 按本程序自己那套严格规则去校验会把合法文件误判成坏文件。
// 这里只拦会导致 ipp-usb 启动即退出的结构问题：段名不完整、段外键、无法解析的行。
bool validateQuirkStructure(const QString &text, QString *error)
{
    auto fail = [error](const QString &msg) {
        if (error)
            *error = msg;
        return false;
    };

    bool inSection = false;
    const QStringList lines = text.split('\n');
    for (int i = 0; i < lines.size(); ++i) {
        const int lineNo = i + 1;
        const QString line = lines.at(i).trimmed();
        if (line.isEmpty() || line.startsWith('#') || line.startsWith(';'))
            continue;

        if (line.startsWith('[')) {
            if (!line.endsWith(']'))
                return fail(QObject::tr("第 %1 行：段名不完整（缺少右方括号）。").arg(lineNo));
            if (line.mid(1, line.size() - 2).trimmed().isEmpty())
                return fail(QObject::tr("第 %1 行：段名为空。").arg(lineNo));
            inSection = true;
            continue;
        }

        const int eq = line.indexOf('=');
        if (eq <= 0 || line.left(eq).trimmed().isEmpty())
            return fail(QObject::tr("第 %1 行：无法解析为“键 = 值”。").arg(lineNo));
        if (!inSection)
            return fail(QObject::tr("第 %1 行：键出现在任何段之外，ipp-usb 会因此加载失败。")
                            .arg(lineNo));
    }
    return true;
}

// 在 /sys 里按 VID:PID 找 USB 设备节点名（如 "1-2"），用于精确触发 udev。
// 接口节点（1-2:1.0）不含 idVendor/idProduct，天然被跳过。
QString usbSysName(int vid, int pid)
{
    const QDir dir(QStringLiteral("/sys/bus/usb/devices"));
    const QString wantV = QString::number(vid, 16).rightJustified(4, QLatin1Char('0'));
    const QString wantP = QString::number(pid, 16).rightJustified(4, QLatin1Char('0'));

    const QStringList names = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &name : names) {
        const QString base = dir.filePath(name);
        const QString v = readFile(base + QStringLiteral("/idVendor")).trimmed();
        const QString p = readFile(base + QStringLiteral("/idProduct")).trimmed();
        if (v.compare(wantV, Qt::CaseInsensitive) == 0
            && p.compare(wantP, Qt::CaseInsensitive) == 0)
            return name;
    }
    return QString();
}

// 文件属于哪个软件包（dpkg -S），空 = 不属于任何包（用户自建文件）。
QString packageOwner(const QString &path)
{
    QString out;
    QStringList candidates{path};
    const QString canonical = QFileInfo(path).canonicalFilePath();
    if (!canonical.isEmpty() && canonical != path)
        candidates << canonical;

    for (const QString &candidate : candidates) {
        out.clear();
        if (Privileges::run(QStringLiteral("dpkg-query"), {QStringLiteral("-S"), candidate},
                            Privileges::Elevation::Never, &out, nullptr, 10000) != 0)
            continue;
        const QString first = out.split('\n').value(0);
        const int colon = first.indexOf(':');
        if (colon > 0)
            return first.left(colon).trimmed();
    }
    return QString();
}

// 厂商驱动痕迹（只读探测），作为端口复用冲突的佐证。
bool vendorDriverInstalled(QString *hint)
{
    QString out;
    if (Privileges::run(QStringLiteral("dpkg-query"),
                        {QStringLiteral("-W"), QStringLiteral("-f=${Package}\\n")},
                        Privileges::Elevation::Never, &out, nullptr, 15000) == 0
        && out.contains(QStringLiteral("pantum"), Qt::CaseInsensitive)) {
        if (hint)
            *hint = QObject::tr("已安装 pantum 相关软件包");
        return true;
    }

    const QDir dllDir(QStringLiteral("/etc/sane.d/dll.d"));
    for (const QString &name : dllDir.entryList(QDir::Files)) {
        if (name.contains(QStringLiteral("pantum"), Qt::CaseInsensitive)) {
            if (hint)
                *hint = QObject::tr("存在 %1").arg(dllDir.filePath(name));
            return true;
        }
    }

    const QDir ppdDir(QStringLiteral("/etc/cups/ppd"));
    for (const QString &name : ppdDir.entryList(QDir::Files)) {
        if (name.contains(QStringLiteral("pantum"), Qt::CaseInsensitive)) {
            if (hint)
                *hint = QObject::tr("存在厂商 PPD %1").arg(ppdDir.filePath(name));
            return true;
        }
    }
    return false;
}

// dll.conf / dll.d 里除 airscan 之外是否还有启用中的后端。
bool hasNonAirscanBackend(const QString &text)
{
    for (const QString &raw : text.split('\n')) {
        QString line = raw.trimmed();
        const int hash = line.indexOf('#');
        if (hash >= 0)
            line = line.left(hash).trimmed();
        if (line.isEmpty())
            continue;
        if (line.compare(QStringLiteral("airscan"), Qt::CaseInsensitive) == 0)
            continue;
        return true;
    }
    return false;
}

bool dirHasNonAirscanBackend(const QString &dirPath)
{
    QDir dir(dirPath);
    const QStringList files = dir.entryList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString &name : files) {
        if (hasNonAirscanBackend(readFile(dir.filePath(name))))
            return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// 列表行高自适应
//
// setItemWidget 的行里若有自动换行文本，item 的 sizeHint 必须按视口宽度算，
// 否则内容会被裁掉，甚至和下方的按钮行叠在一起；窗口宽度变化时还要重算。
// 列表自身高度也按内容收敛，页面整体交给外层滚动区。
// ---------------------------------------------------------------------------
void layoutListRows(QListWidget *list, int minHeight, int maxHeight)
{
    const int width = list->viewport()->width();
    int total = list->frameWidth() * 2 + 2;
    for (int i = 0; i < list->count(); ++i) {
        QListWidgetItem *item = list->item(i);
        QWidget *row = list->itemWidget(item);
        if (!row) {
            total += list->sizeHintForRow(i);
            continue;
        }
        const int h = row->hasHeightForWidth() ? row->heightForWidth(width)
                                               : row->sizeHint().height();
        item->setSizeHint(QSize(0, h));
        total += h;
    }
    list->setFixedHeight(qBound(minHeight, total, maxHeight));
}

// 行刚塞进列表时视口还没有最终宽度，此时算出的行高偏大、列表被撑出一片空白；
// 等本轮布局走完再算一次。
void relayoutListLater(QListWidget *list, int minHeight, int maxHeight)
{
    QTimer::singleShot(0, list, [list, minHeight, maxHeight]() {
        layoutListRows(list, minHeight, maxHeight);
    });
}

// 没有内容时直接隐藏，页面上不留一个空框。
void syncListVisibility(QListWidget *list)
{
    list->setVisible(list->count() > 0);
}

class RowHeightKeeper : public QObject
{
public:
    RowHeightKeeper(QListWidget *list, int minHeight, int maxHeight)
        : QObject(list), m_list(list), m_min(minHeight), m_max(maxHeight)
    {
        list->viewport()->installEventFilter(this);
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::Resize)
            layoutListRows(m_list, m_min, m_max);
        return QObject::eventFilter(watched, event);
    }

private:
    QListWidget *m_list;
    int m_min;
    int m_max;
};

// 页面内容超出窗口时滚动，而不是把底部内容直接裁掉。
QWidget *wrapInScrollArea(QWidget *page)
{
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setWidget(page);
    return scroll;
}

} // namespace

AdvancedSettings::AdvancedSettings(QWidget *parent)
    : QWidget(parent)
{
    // load() 末尾会一并加载扫描排除规则，此处无需重复调用。
    buildUi();
    load();
}

void AdvancedSettings::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    if (!m_hasScanned)
        scanDevices();
    if (!m_hasScannedBlacklists)
        refreshBlacklists();
}

void AdvancedSettings::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(24, 20, 24, 20);
    layout->setSpacing(14);

    auto *title = new DLabel(tr("高级设置"));
    title->setObjectName("pageTitle");
    auto *desc = new DLabel(tr(
        "当厂商提供原生驱动时，可用下面两种方式调整设备由谁接管。"
        "两者<span style='font-weight:600;'>互相独立</span>，可按设备分别设置。"));
    desc->setObjectName("pageSubtitle");
    desc->setWordWrap(true);
    desc->setTextFormat(Qt::RichText);

    layout->addWidget(title);
    layout->addWidget(desc);

    // 两个维度拆成子标签：原先上下堆叠导致单页塞进 2 个标题、2 张列表、
    // 2 组按钮与 2 段提示，滚动条很长且重点不明。拆开后每页只做一件事。
    auto *tabs = new QTabWidget;
    tabs->setObjectName("advancedTabs");
    tabs->setDocumentMode(true);   // 去掉边框留白，与 DTK 内容区更贴合
    tabs->addTab(buildIppUsbTab(), tr("ipp-usb 整机放行"));
    tabs->addTab(buildScanExcludeTab(), tr("扫描通道排除"));
    tabs->addTab(buildUnblockTab(), tr("解除黑名单"));
    layout->addWidget(tabs, 1);
}

QWidget *AdvancedSettings::buildIppUsbTab()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 16, 0, 0);
    layout->setSpacing(12);

    auto *desc = new DLabel(tr(
        "放行后 ipp-usb <span style='font-weight:600;'>不再接管该设备</span>，"
        "打印与扫描都交还原厂驱动。"));
    desc->setObjectName("pageSubtitle");
    desc->setWordWrap(true);
    desc->setTextFormat(Qt::RichText);
    layout->addWidget(desc);

    // ---- 候选设备 ----
    // 列表已按 IPP-over-USB 规则过滤（≥2 个 7/1/4 接口），
    // 所以标题要明确是"候选"，而非笼统的"已连接设备"。
    auto *deviceHead = new QHBoxLayout;
    deviceHead->setSpacing(8);
    auto *deviceTitle = new DLabel(tr("IPP-over-USB 候选设备"));
    deviceTitle->setObjectName("sectionTitle");
    deviceHead->addWidget(deviceTitle);
    deviceHead->addStretch();
    m_btnRefreshDevices = new QPushButton(tr("刷新"));
    deviceHead->addWidget(m_btnRefreshDevices);
    layout->addLayout(deviceHead);

    m_deviceStatus = new DLabel(tr("正在扫描已连接设备…"));
    m_deviceStatus->setObjectName("deviceStatusLabel");
    layout->addWidget(m_deviceStatus);

    m_deviceList = new QListWidget;
    m_deviceList->setObjectName("deviceList");
    m_deviceList->setSelectionMode(QAbstractItemView::NoSelection);
    m_deviceList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    layout->addWidget(m_deviceList);
    m_deviceList->setVisible(false);
    new RowHeightKeeper(m_deviceList, 0, 240);

    auto *deviceHint = new DLabel(tr(
        "段名取自 ipp-usb 自身输出；标注“段名待核实”的设备由 USB 描述符推算，规则可能不命中。"));
    deviceHint->setObjectName("deviceHintLabel");
    deviceHint->setWordWrap(true);
    layout->addWidget(deviceHint);

    // ---- 放行规则 ----
    auto *ruleHead = new QHBoxLayout;
    ruleHead->setSpacing(8);
    auto *ruleTitle = new DLabel(tr("放行规则"));
    ruleTitle->setObjectName("sectionTitle");
    ruleHead->addWidget(ruleTitle);
    ruleHead->addStretch();
    m_btnAdd = new QPushButton(tr("手动添加"));
    m_btnRemove = new QPushButton(tr("删除选中"));
    m_btnReload = new QPushButton(tr("重新加载"));
    m_btnSave = new QPushButton(tr("保存并应用"));
    ruleHead->addWidget(m_btnAdd);
    ruleHead->addWidget(m_btnRemove);
    ruleHead->addWidget(m_btnReload);
    ruleHead->addWidget(m_btnSave);
    layout->addLayout(ruleHead);

    m_status = new DLabel(tr("状态：等待加载配置…"));
    m_status->setObjectName("statusLabel");
    layout->addWidget(m_status);

    m_list = new QListWidget;
    m_list->setObjectName("ruleList");
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    layout->addWidget(m_list);
    m_list->setVisible(false);
    new RowHeightKeeper(m_list, 0, 240);

    auto *hint = new DLabel(tr("保存需管理员权限；生效需重新插拔设备或重启 ipp-usb 服务。"));
    hint->setObjectName("hintLabel");
    hint->setWordWrap(true);
    layout->addWidget(hint);

    // ---- 端口复用冲突诊断（只读）----
    auto *conflictHead = new QHBoxLayout;
    conflictHead->setSpacing(8);
    auto *conflictTitle = new DLabel(tr("端口复用冲突诊断"));
    conflictTitle->setObjectName("sectionTitle");
    conflictHead->addWidget(conflictTitle);
    conflictHead->addStretch();
    m_btnDetectConflicts = new QPushButton(tr("检测"));
    conflictHead->addWidget(m_btnDetectConflicts);
    layout->addLayout(conflictHead);

    m_conflictStatus = new DLabel(tr("尚未检测，点击右侧按钮开始"));
    m_conflictStatus->setObjectName("deviceStatusLabel");
    layout->addWidget(m_conflictStatus);

    m_conflictList = new QListWidget;
    m_conflictList->setObjectName("conflictList");
    m_conflictList->setSelectionMode(QAbstractItemView::NoSelection);
    m_conflictList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    layout->addWidget(m_conflictList);
    m_conflictList->setVisible(false);
    new RowHeightKeeper(m_conflictList, 0, 320);

    auto *conflictHint = new DLabel(tr(
        "只读诊断。ipp-usb 接管设备时会 detach 全部 USB 接口的内核驱动，设备若同时暴露 usblp 打印接口，"
        "厂商驱动与 CUPS 的 usb 后端就拿不到设备，只能把整机放行。"));
    conflictHint->setObjectName("hintLabel");
    conflictHint->setWordWrap(true);
    layout->addWidget(conflictHint);

    layout->addStretch();

    connect(m_btnAdd, &QPushButton::clicked, this, &AdvancedSettings::addRule);
    connect(m_btnRemove, &QPushButton::clicked, this, &AdvancedSettings::removeRule);
    connect(m_btnSave, &QPushButton::clicked, this, &AdvancedSettings::save);
    connect(m_btnReload, &QPushButton::clicked, this, &AdvancedSettings::load);
    connect(m_btnRefreshDevices, &QPushButton::clicked, this, &AdvancedSettings::scanDevices);
    connect(m_btnDetectConflicts, &QPushButton::clicked,
            this, &AdvancedSettings::detectPortConflicts);

    return wrapInScrollArea(page);
}

QWidget *AdvancedSettings::buildScanExcludeTab()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 16, 0, 0);
    layout->setSpacing(12);

    auto *desc = new DLabel(tr(
        "只摘掉该设备的 eSCL 扫描，<span style='font-weight:600;'>IPP 免驱打印不受影响</span>。"
        "适用于厂商提供原生 SANE 扫描驱动、但打印仍希望走免驱的一体机。"));
    desc->setObjectName("pageSubtitle");
    desc->setWordWrap(true);
    desc->setTextFormat(Qt::RichText);
    layout->addWidget(desc);

    auto *why = new DLabel(tr(
        "说明：ipp-usb 官方黑名单是整机级，会同时禁用打印与扫描。"
        "此处改用 sane-airscan 的 [blacklist]，仅排除 eSCL 扫描发现，不影响 CUPS 打印。"));
    why->setObjectName("deviceHintLabel");
    why->setWordWrap(true);
    layout->addWidget(why);

    // ---- airscan 设备 ----
    auto *airscanTitle = new DLabel(tr("当前扫描设备"));
    airscanTitle->setObjectName("sectionTitle");
    layout->addWidget(airscanTitle);

    m_airscanStatus = new DLabel(tr("尚未检测，点击下方按钮开始"));
    m_airscanStatus->setObjectName("deviceStatusLabel");
    layout->addWidget(m_airscanStatus);

    m_airscanList = new QListWidget;
    m_airscanList->setObjectName("airscanDeviceList");
    m_airscanList->setSelectionMode(QAbstractItemView::NoSelection);
    m_airscanList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    layout->addWidget(m_airscanList);
    new RowHeightKeeper(m_airscanList, 48, 240);

    auto *airscanBtnRow = new QHBoxLayout;
    airscanBtnRow->setSpacing(12);
    m_btnRefreshAirscan = new QPushButton(tr("检测"));
    airscanBtnRow->addWidget(m_btnRefreshAirscan);
    airscanBtnRow->addStretch();
    layout->addLayout(airscanBtnRow);

    // ---- 排除规则 ----
    auto *excludeTitle = new DLabel(tr("排除规则"));
    excludeTitle->setObjectName("sectionTitle");
    layout->addWidget(excludeTitle);

    m_scanExcludeStatus = new DLabel(tr("状态：等待加载配置…"));
    m_scanExcludeStatus->setObjectName("statusLabel");
    layout->addWidget(m_scanExcludeStatus);

    m_scanExcludeList = new QListWidget;
    m_scanExcludeList->setObjectName("scanExcludeList");
    m_scanExcludeList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_scanExcludeList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    layout->addWidget(m_scanExcludeList);
    new RowHeightKeeper(m_scanExcludeList, 48, 240);

    auto *excludeBtnRow = new QHBoxLayout;
    excludeBtnRow->setSpacing(12);
    // 列表框与按钮行之间留出一点间距，避免视觉拥挤/重叠
    excludeBtnRow->setContentsMargins(0, 6, 0, 0);
    m_btnAddExclude = new QPushButton(tr("手动添加"));
    m_btnRemoveExclude = new QPushButton(tr("删除选中"));
    m_btnSaveExclude = new QPushButton(tr("保存并应用"));
    excludeBtnRow->addWidget(m_btnAddExclude);
    excludeBtnRow->addWidget(m_btnRemoveExclude);
    excludeBtnRow->addStretch();
    excludeBtnRow->addWidget(m_btnSaveExclude);
    layout->addLayout(excludeBtnRow);

    auto *excludeHint = new DLabel(tr(
        "支持通配符，例如 Pantum* 可一次排除同系列机型。保存后立即生效，"
        "无需重新插拔设备，打印队列不受影响。"));
    excludeHint->setObjectName("hintLabel");
    excludeHint->setWordWrap(true);
    layout->addWidget(excludeHint);

    layout->addStretch();

    connect(m_btnRefreshAirscan, &QPushButton::clicked, this, &AdvancedSettings::refreshAirscanDevices);
    connect(m_btnAddExclude, &QPushButton::clicked, this, &AdvancedSettings::addScanExclude);
    connect(m_btnRemoveExclude, &QPushButton::clicked, this, &AdvancedSettings::removeScanExclude);
    connect(m_btnSaveExclude, &QPushButton::clicked, this, &AdvancedSettings::saveScanExcludes);

    return wrapInScrollArea(page);
}

QWidget *AdvancedSettings::buildUnblockTab()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 16, 0, 0);
    layout->setSpacing(12);

    auto *desc = new DLabel(tr(
        "机型被设为 <span style='font-weight:600;'>blacklist = true</span> 时，ipp-usb 会放弃它，"
        "于是免驱打印正常、扫描却发现不到设备。这里可按段解除。"));
    desc->setObjectName("pageSubtitle");
    desc->setWordWrap(true);
    desc->setTextFormat(Qt::RichText);
    layout->addWidget(desc);

    auto *head = new QHBoxLayout;
    head->setSpacing(8);
    auto *title = new DLabel(tr("quirks 中的黑名单规则"));
    title->setObjectName("sectionTitle");
    head->addWidget(title);
    head->addStretch();
    m_btnRefreshBlacklists = new QPushButton(tr("重新检查"));
    head->addWidget(m_btnRefreshBlacklists);
    layout->addLayout(head);

    m_blacklistStatus = new DLabel(tr("尚未检查，点击右侧按钮开始"));
    m_blacklistStatus->setObjectName("deviceStatusLabel");
    layout->addWidget(m_blacklistStatus);

    m_blacklistList = new QListWidget;
    m_blacklistList->setObjectName("blacklistList");
    m_blacklistList->setSelectionMode(QAbstractItemView::NoSelection);
    m_blacklistList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    layout->addWidget(m_blacklistList);
    m_blacklistList->setVisible(false);
    new RowHeightKeeper(m_blacklistList, 0, 360);

    auto *hint = new DLabel(tr(
        "只改被点中那一段的 blacklist 值，原文件先备份为“文件名.ipp-usb-assistant.bak”；"
        "属于软件包的文件升级后会被还原。解除后 ipp-usb 接管该设备，厂商驱动与 CUPS 的 usb 后端将失效。"));
    hint->setObjectName("hintLabel");
    hint->setWordWrap(true);
    layout->addWidget(hint);

    layout->addStretch();

    connect(m_btnRefreshBlacklists, &QPushButton::clicked,
            this, &AdvancedSettings::refreshBlacklists);

    return wrapInScrollArea(page);
}

bool AdvancedSettings::parseIppUsbDevice(const QString &line, UsbDevice &dev)
{
    // ipp-usb check 输出示例：
    // 1.   Bus 001 Device 004  232b:0f8e  "BM4240ADW series"
    static const QRegularExpression re(
        R"(^\s*\d+\.\s+Bus\s+\d+\s+Device\s+\d+\s+([0-9a-fA-F]{4}):([0-9a-fA-F]{4})\s+(.*)$)");
    auto m = re.match(line.trimmed());
    if (!m.hasMatch())
        return false;

    bool vok = false, pok = false;
    dev.vid = m.captured(1).toInt(&vok, 16);
    dev.pid = m.captured(2).toInt(&pok, 16);
    dev.model = m.captured(3).trimmed();
    // 去掉 ipp-usb check 输出两端可能存在的引号
    if (dev.model.size() >= 2 && dev.model.front() == '"' && dev.model.back() == '"')
        dev.model = dev.model.mid(1, dev.model.size() - 2);

    if (!vok || !pok || dev.model.isEmpty())
        return false;

    // check 输出的 Model 列就是 ipp-usb 的 MfgAndProduct，直接作为段名。
    // 早先这里会用 lsusb 的 iManufacturer/iProduct 重算并覆盖它，那是错的：
    // ipp-usb 的 Manufacturer 字段与 USB iManufacturer 并不等价（实机 232b:0f8e
    // 的 iManufacturer 是 "Pantum"，而 ipp-usb 的 Manufacturer 为空，
    // MfgAndProduct 为 "BM4240ADW series"），重算会写出永远命中不了的段名。
    dev.modelFromIppUsb = true;
    return true;
}

// 解析 EnvChecker::lsusbImagingDevices() 的输出行，形如：
//   Bus 001 Device 008  232b:5f20  Pantum Ltd. M6600NW series
// 这里拿到的设备已通过 IPP-over-USB 严格判定，无需再过滤。
bool AdvancedSettings::parseEnvDeviceLine(const QString &line, UsbDevice &dev)
{
    static const QRegularExpression re(
        R"(^\s*Bus\s+\d+\s+Device\s+\d+\s+([0-9a-fA-F]{4}):([0-9a-fA-F]{4})\s*(.*)$)");
    auto m = re.match(line.trimmed());
    if (!m.hasMatch())
        return false;

    bool vok = false, pok = false;
    const int vid = m.captured(1).toInt(&vok, 16);
    const int pid = m.captured(2).toInt(&pok, 16);
    if (!vok || !pok)
        return false;

    // 仍走 queryDeviceName 取准确的 iManufacturer / iProduct，
    // 放行规则的段名必须是 ipp-usb 的 MfgAndProduct，不能拿拼接串凑合。
    if (queryDeviceName(vid, pid, dev))
        return true;

    // 兜底：单设备 lsusb -v 可能权限不足，此时退化用行内描述，
    // 至少让用户看到设备并可选择放行，而不是整个列表变空。
    dev.vid = vid;
    dev.pid = pid;
    dev.manufacturer.clear();
    dev.product = m.captured(3).trimmed();
    dev.model = dev.product;
    return !dev.model.isEmpty();
}

bool AdvancedSettings::parseLsusbDevice(const QString &line, UsbDevice &dev)
{
    // lsusb 输出示例：Bus 001 Device 004: ID 232b:0f8e Brother Industries, Ltd
    static const QRegularExpression re(
        R"(^.*ID\s+([0-9a-fA-F]{4}):([0-9a-fA-F]{4})\s+(.*)$)");
    auto m = re.match(line.trimmed());
    if (!m.hasMatch())
        return false;

    bool vok = false, pok = false;
    dev.vid = m.captured(1).toInt(&vok, 16);
    dev.pid = m.captured(2).toInt(&pok, 16);
    if (!vok || !pok)
        return false;

    return queryDeviceName(dev.vid, dev.pid, dev);
}

bool AdvancedSettings::queryDeviceName(int vid, int pid, UsbDevice &dev)
{
    QStringList args;
    args << "-d" << QStringLiteral("%1:%2")
                .arg(vid, 4, 16, QLatin1Char('0'))
                .arg(pid, 4, 16, QLatin1Char('0'))
         << "-v";
    QString out;
    const int code = Privileges::run(QStringLiteral("lsusb"), args,
                                     Privileges::Elevation::Never, &out, nullptr, 15000);
    if (code != 0 || out.isEmpty())
        return false;

    dev.vid = vid;
    dev.pid = pid;
    dev.manufacturer = extractLsusbString(out, "iManufacturer");
    dev.product = extractLsusbString(out, "iProduct");

    // 段名优先取 ipp-usb 自己日志里的 MfgAndProduct（权威值）；
    // 只有设备从未被 ipp-usb 识别过、没有日志时才退回推算，并标记为未核实。
    const QString authoritative = mfgAndProductFromLog(vid, pid);
    if (!authoritative.isEmpty()) {
        dev.model = authoritative;
        dev.modelFromIppUsb = true;
        return true;
    }

    if (!dev.manufacturer.isEmpty() && !dev.product.isEmpty()) {
        dev.model = computeMfgAndProduct(dev.manufacturer, dev.product);
    } else if (!dev.product.isEmpty()) {
        dev.model = dev.product;
    } else if (!dev.manufacturer.isEmpty()) {
        dev.model = dev.manufacturer;
    } else {
        // 回退到 lsusb 简短短描述
        QRegularExpression re(QStringLiteral(R"(ID\s+%1:%2\s+(.*)$)")
                                  .arg(QString::number(vid, 16).rightJustified(4, '0'))
                                  .arg(QString::number(pid, 16).rightJustified(4, '0')));
        auto m = re.match(out);
        dev.model = m.hasMatch() ? m.captured(1).trimmed() : QStringLiteral("USB %1:%2").arg(vid, 0, 16).arg(pid, 0, 16);
    }
    return true;
}

QString AdvancedSettings::formatQuirkSection(const QString &deviceName) const
{
    return QStringLiteral("[%1]\n  blacklist = true\n").arg(deviceName);
}

bool AdvancedSettings::isDeviceAllowed(const QString &deviceName) const
{
    // ipp-usb 对段名做逐字节匹配（区分大小写），去重也必须按同一语义，
    // 否则会把两条对 ipp-usb 而言完全不同的规则当成同一条。
    for (const Rule &r : m_rules) {
        if (r.deviceName == deviceName)
            return true;
    }
    return false;
}

// 段名落地前的校验与风险提示。
// 段名写错不会报错，只会静默失配，因此这里把能提前发现的问题都问清楚。
bool AdvancedSettings::confirmRuleName(const QString &name, bool nameFromIppUsb)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        DMessageBox::warning(this, tr("IPP-USB 免驱助手"), tr("设备名称不能为空。"));
        return false;
    }
    if (trimmed.contains('[') || trimmed.contains(']')) {
        DMessageBox::warning(this, tr("IPP-USB 免驱助手"),
                             tr("设备名称不能包含方括号，否则会破坏 quirks 文件的段结构。"));
        return false;
    }
    // 换行会直接注入新的段或键，让 ipp-usb 解析失败（服务起不来）；
    // 反斜杠是 glob 转义符，会改变匹配语义。
    for (const QChar &c : trimmed) {
        if (c == QLatin1Char('\\') || c.category() == QChar::Other_Control) {
            DMessageBox::warning(this, tr("IPP-USB 免驱助手"),
                                 tr("设备名称不能包含换行、控制字符或反斜杠，"
                                    "否则会破坏 quirks 文件或改变匹配语义。"));
            return false;
        }
    }

    QStringList warnings;
    if (trimmed.contains('*') || trimmed.contains('?')) {
        warnings << tr("段名含通配符，会连带命中同族全部机型；"
                       "且通配段优先级低于精确段，可能被其他 quirks 文件里的精确段覆盖而失效。");
    }
    if (!nameFromIppUsb) {
        bool matched = false;
        for (const UsbDevice &dev : m_devices) {
            if (dev.model == trimmed) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            warnings << tr("该名称与已连接设备的 MfgAndProduct 不一致，"
                           "规则极可能无法命中（ipp-usb 对段名做逐字节匹配，写错不会报错）。"
                           "建议先让 ipp-usb 识别一次设备，再从候选列表里放行。");
        }
    }

    if (warnings.isEmpty())
        return true;

    const int rc = DMessageBox::warning(
        this, tr("IPP-USB 免驱助手"),
        tr("放行规则「%1」存在风险：\n\n%2\n\n是否仍要添加？")
            .arg(trimmed, warnings.join(QStringLiteral("\n\n"))),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    return rc == QMessageBox::Yes;
}

// 读 ipp-usb 设备日志，说明每条规则当前是否已被采纳。
// 规则要重新插拔设备或重启 ipp-usb 后才会生效，所以这里反映的是
// 设备最近一次被识别时的状态，用于确认"段名到底有没有写对"。
QString AdvancedSettings::quirksVerificationText() const
{
    if (m_rules.isEmpty())
        return QString();

    const QMap<QString, QuirkLogState> states = quirkStatesFromLogs();
    QStringList lines;
    for (const Rule &r : m_rules) {
        const auto it = states.constFind(r.deviceName);
        if (it == states.constEnd()) {
            lines << tr("「%1」：ipp-usb 日志里没有这个名称——设备可能未连接，"
                        "也可能段名与 ipp-usb 实际的匹配键不一致（那样规则不会生效）。")
                         .arg(r.deviceName);
            continue;
        }
        if (it->noQuirks) {
            lines << tr("「%1」：ipp-usb 日志显示该设备没有命中任何 quirks 段——"
                        "规则尚未生效（需重新插拔设备或重启 ipp-usb），或段名与实际匹配键不一致。")
                         .arg(r.deviceName);
            continue;
        }
        if (it->blacklisted) {
            lines << tr("「%1」：已生效（blacklist = true，命中 %2%3）。")
                         .arg(r.deviceName, it->source(),
                              it->fromHwid ? tr("，按 HWID 匹配") : QString());
        } else {
            lines << tr("「%1」：尚未生效（当前 blacklist = false，来自 %2），"
                        "重新插拔设备或重启 ipp-usb 后才会更新。")
                         .arg(r.deviceName, it->source());
        }
    }
    return lines.join('\n');
}

void AdvancedSettings::scanDevices()
{
    if (m_scanRunning)
        return;

    m_scanRunning = true;
    m_btnRefreshDevices->setEnabled(false);
    m_deviceStatus->setText(tr("正在扫描已连接设备…"));
    m_devices.clear();
    refreshDeviceList();

    auto *watcher = new QFutureWatcher<DeviceScanResult>(this);
    connect(watcher, &QFutureWatcher<DeviceScanResult>::finished,
            this, [this, watcher]() {
        const DeviceScanResult result = watcher->result();
        m_scanRunning = false;
        watcher->deleteLater();
        m_devices = result.devices;
        m_deviceStatus->setText(result.status);
        if (result.success) {
            m_hasScanned = true;
            refreshDeviceList();
        } else {
            // 保留具体失败原因，不让空列表占位文案覆盖它。
            m_deviceList->clear();
        }
        m_btnRefreshDevices->setEnabled(true);
    });

    // 两个数据源，自动择优，用户无需理解区别：
    //  1) ipp-usb check —— 上游权威判定（真 libusb 枚举），但枚举 USB 需要
    //     对 /dev/bus/usb/* 的读写权；udev 规则已把节点设为 root:lp 0664，
    //     故仅 lp 组成员可免提权。此处**不主动提权**，避免无谓弹窗。
    //  2) lsusb -v —— 我们的复刻判定（≥2 个 7/1/4 接口 + IN/OUT），免密码。
    // 优先用 1，失败或无权限时静默回退到 2。
    watcher->setFuture(QtConcurrent::run([]() {
        DeviceScanResult result;
        int code = 0;
        QString out;

        // 1) 优先权威路径：仅在不需提权时尝试，成功即用
        if (Privileges::inGroup(QStringLiteral("lp"))) {
            code = Privileges::run(QStringLiteral("ipp-usb"),
                                   {QStringLiteral("check")},
                                   Privileges::Elevation::Never, &out, nullptr, 60000);
            if (code == 0 && !out.isEmpty()
                && !out.contains(QStringLiteral("requires root privileges"), Qt::CaseInsensitive)) {
                for (const QString &line : out.split('\n')) {
                    UsbDevice dev;
                    if (parseIppUsbDevice(line, dev))
                        result.devices.append(dev);
                }
                result.status = AdvancedSettings::tr("状态：检测到 %1 个 IPP-over-USB 设备")
                                    .arg(result.devices.size());
                result.success = true;
                return result;
            }
        }

        // 2) 回退：lsusb -v 严格判定。仅列真正的 IPP-over-USB 候选设备，
        //    Hub、键鼠等无关设备不会出现——放行它们毫无意义。
        for (const QString &line : EnvChecker::lsusbImagingDevices()) {
            UsbDevice dev;
            if (parseEnvDeviceLine(line, dev))
                result.devices.append(dev);
        }
        result.status = AdvancedSettings::tr("状态：检测到 %1 个 IPP-over-USB 候选设备")
                            .arg(result.devices.size());
        result.success = true;
        return result;
    }));
}

void AdvancedSettings::refreshDeviceList()
{
    m_deviceList->clear();
    for (int i = 0; i < m_devices.size(); ++i) {
        const UsbDevice &dev = m_devices[i];
        auto *item = new QListWidgetItem;
        item->setData(Qt::UserRole, i);

        auto *row = new QWidget;
        auto *rowLayout = new QHBoxLayout(row);
        // 单行内容无需太高的留白，紧凑显示更协调
        rowLayout->setContentsMargins(12, 4, 12, 4);
        rowLayout->setSpacing(12);

        QString text = QStringLiteral("<b>%1</b>&nbsp;&nbsp;<span style='color:#666;'>%2:%3</span>")
            .arg(dev.model.toHtmlEscaped())
            .arg(QString::number(dev.vid, 16).rightJustified(4, '0'))
            .arg(QString::number(dev.pid, 16).rightJustified(4, '0'));
        if (!dev.modelFromIppUsb) {
            text += QStringLiteral("&nbsp;&nbsp;<span style='color:#c2790b;'>%1</span>")
                        .arg(tr("段名待核实"));
        }
        auto *label = new QLabel(text);
        label->setTextFormat(Qt::RichText);
        rowLayout->addWidget(label, 1);

        bool allowed = isDeviceAllowed(dev.model);
        auto *btn = new QPushButton(allowed ? tr("已放行") : tr("放行"));
        btn->setEnabled(!allowed);
        if (!allowed) {
            connect(btn, &QPushButton::clicked, this, [this, i]() { addDeviceRule(i); });
        }
        rowLayout->addWidget(btn);

        m_deviceList->addItem(item);
        m_deviceList->setItemWidget(item, row);
    }
    layoutListRows(m_deviceList, 0, 240);
    relayoutListLater(m_deviceList, 0, 240);
    syncListVisibility(m_deviceList);

    if (m_devices.isEmpty()) {
        m_deviceStatus->setText(tr("状态：未检测到 USB 打印/扫描设备"));
    }
}

void AdvancedSettings::load()
{
    m_list->clear();
    m_rules.clear();

    const QString path = activeQuirksPath();
    QString text = readFile(path);
    QString migratedFrom;
    if (text.isEmpty()) {
        // 另一条路径下可能留有旧版本写出的规则，一并读入，保存时统一写到当前路径。
        const QString other = inactiveQuirksPath();
        text = readFile(other);
        if (!text.isEmpty())
            migratedFrom = other;
    }

    if (text.isEmpty()) {
        m_status->setText(tr("状态：未加载到放行规则，保存后将写入 %1。").arg(path));
    } else {
        // 解析 quirks 文件中的 [Section] 段名
        static const QRegularExpression re(R"(^\[([^\]]+)\]\s*$)");
        for (const QString &raw : text.split('\n')) {
            QString line = raw.trimmed();
            auto m = re.match(line);
            if (!m.hasMatch())
                continue;
            Rule r;
            r.deviceName = m.captured(1).trimmed();
            if (!r.deviceName.isEmpty()) {
                m_rules.append(r);
                auto *item = new QListWidgetItem(r.deviceName);
                item->setSizeHint(QSize(0, 34));
                m_list->addItem(item);
            }
        }
        if (migratedFrom.isEmpty()) {
            m_status->setText(tr("状态：已从 %1 加载 %2 条放行规则").arg(path).arg(m_rules.size()));
        } else {
            m_status->setText(tr("状态：已从 %1 加载 %2 条放行规则，保存后将改写到 %3。")
                                  .arg(migratedFrom).arg(m_rules.size()).arg(path));
        }
    }

    layoutListRows(m_list, 0, 240);
    syncListVisibility(m_list);
    refreshDeviceList();
    loadScanExcludes();
}

void AdvancedSettings::save()
{
    QStringList out;
    out << tr("# IPP-USB 免驱助手 - 放行规则");
    out << tr("# 被列出的设备不会被 ipp-usb 接管，原厂 SANE/扫描软件可直接通过 USB 访问。");
    out << QString();

    for (const Rule &r : m_rules)
        out << formatQuirkSection(r.deviceName);

    const QString text = out.join('\n');
    const QByteArray data = text.toUtf8();
    const QString path = activeQuirksPath();

    // 列表为空时保存等于清空文件；磁盘上还有规则就先确认，避免误点把规则抹掉。
    if (m_rules.isEmpty()) {
        static const QRegularExpression reSection(QStringLiteral(R"(^\s*\[[^\]]+\]\s*$)"));
        int onDisk = 0;
        const QString current = QString::fromUtf8(readFileBytes(path));
        for (const QString &line : current.split('\n'))
            if (reSection.match(line).hasMatch())
                ++onDisk;
        if (onDisk > 0) {
            const int rc = DMessageBox::warning(
                this, tr("IPP-USB 免驱助手"),
                tr("当前列表为空，保存会清空 %1 中已有的 %2 条规则。").arg(path).arg(onDisk),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (rc != QMessageBox::Yes)
                return;
        }
    }

    // 写盘前按 ipp-usb 的解析规则自校验：坏文件会让 ipp-usb 启动即退出，
    // 所有设备一起失效，因此宁可不写。
    QString err;
    if (!validateQuirksText(text, &err)) {
        DMessageBox::warning(this, tr("IPP-USB 免驱助手"),
                             tr("生成的规则文件未通过校验，已放弃保存：\n\n%1").arg(err));
        return;
    }

    const QByteArray original = readFileBytes(path);

    if (!writeFileAtomic(path, data, &err)) {
        DMessageBox::warning(this, tr("IPP-USB 免驱助手"),
                             tr("保存失败：%1").arg(err));
        return;
    }

    // 用 ipp-usb 自身复核：解析失败时它会直接退出，必须立刻回滚。
    QString detail;
    const IppUsbConfigCheck check = checkIppUsbConfig(&detail);
    if (check == IppUsbConfigCheck::Broken) {
        QString rollbackErr;
        bool restored = true;
        if (original.isEmpty()) {
            restored = Privileges::run(QStringLiteral("rm"), {QStringLiteral("-f"), path},
                                       Privileges::Elevation::Always, nullptr,
                                       &rollbackErr, 10000) == 0;
        } else {
            restored = writeFileAtomic(path, original, &rollbackErr);
        }
        DMessageBox::warning(
            this, tr("IPP-USB 免驱助手"),
            tr("ipp-usb 无法解析新写入的配置，已放弃本次保存。\n\n%1\n\n%2")
                .arg(detail, restored ? tr("已自动回滚到保存前的状态。")
                                      : tr("自动回滚失败：%1").arg(rollbackErr.trimmed())));
        return;
    }

    // 另一条路径下若还留着本程序旧版本写的规则，必须清掉：
    // 否则用户在这里删掉的规则仍会被那份文件继续放行。
    QString staleNote;
    const QString stale = inactiveQuirksPath();
    if (!readFile(stale).isEmpty()) {
        if (Privileges::run(QStringLiteral("rm"), {QStringLiteral("-f"), stale},
                            Privileges::Elevation::Always, nullptr, &err, 10000) != 0) {
            staleNote = tr("\n\n注意：旧配置文件 %1 未能删除，其中的规则仍然生效。")
                            .arg(stale);
        }
    }

    m_status->setText(tr("状态：已保存 %1 条放行规则到 %2").arg(m_rules.size()).arg(path));

    const QString verify = quirksVerificationText();
    const QString checkNote = (check == IppUsbConfigCheck::Unknown)
                                  ? tr("\n\n（未能用 ipp-usb 复核配置，请确认服务仍能正常启动。）")
                                  : QString();
    DMessageBox::information(
        this, tr("IPP-USB 免驱助手"),
        tr("配置已保存到 %1。请重新插拔设备或重启 ipp-usb 服务使规则生效。%2%3%4")
            .arg(path, verify.isEmpty() ? QString() : QStringLiteral("\n\n") + verify,
                 staleNote, checkNote));
}

void AdvancedSettings::addRule()
{
    bool ok = false;
    QString text = QInputDialog::getText(this, tr("手动添加放行设备"),
                                         tr("粘贴 lsusb 显示的“VID:PID”（例如 232b:5f20），程序将自动查询设备名称并生成放行规则；\n"
                                            "也可直接输入 ipp-usb 使用的设备名称（须与 MfgAndProduct 逐字节一致，例如 Pantum M6600NW series）。"),
                                         QLineEdit::Normal, QString(), &ok);
    if (!ok || text.trimmed().isEmpty())
        return;

    QString input = text.trimmed();
    int vid = -1, pid = -1;

    QString name;
    bool nameFromIppUsb = false;
    // 优先按 VID:PID 解析，自动查设备名称并生成正确规则名
    if (parseVidPid(input, vid, pid) && vid >= 0) {
        UsbDevice dev;
        if (queryDeviceName(vid, pid, dev) && !dev.model.isEmpty()) {
            name = dev.model;
            nameFromIppUsb = dev.modelFromIppUsb;
        } else {
            DMessageBox::warning(this, tr("IPP-USB 免驱助手"),
                                 tr("未能通过 VID:PID 查询到设备名称（设备是否已连接？）。\n"
                                    "请改用设备名称手动添加。"));
            return;
        }
    } else {
        // 非 VID:PID 输入，按纯设备名称处理
        name = input;
        vid = -1;
        pid = -1;
    }

    appendRule(name, vid, pid, nameFromIppUsb);
}

bool AdvancedSettings::appendRule(const QString &name, int vid, int pid, bool nameFromIppUsb)
{
    if (isDeviceAllowed(name)) {
        DMessageBox::information(this, tr("IPP-USB 免驱助手"),
                                 tr("该设备已存在于放行列表中。"));
        return false;
    }

    if (!confirmRuleName(name, nameFromIppUsb))
        return false;

    Rule r;
    r.deviceName = name;
    r.vid = vid;
    r.pid = pid;
    m_rules.append(r);
    auto *item = new QListWidgetItem(name);
    item->setSizeHint(QSize(0, 34));
    m_list->addItem(item);
    layoutListRows(m_list, 0, 240);
    syncListVisibility(m_list);
    m_status->setText(tr("状态：已添加 %1 条放行规则（尚未保存）").arg(m_rules.size()));
    refreshDeviceList();
    refreshConflictList();
    return true;
}

void AdvancedSettings::removeRule()
{
    int row = m_list->currentRow();
    if (row < 0 || row >= m_rules.size()) {
        DMessageBox::information(this, tr("IPP-USB 免驱助手"), tr("请先选择要删除的放行规则。"));
        return;
    }
    m_rules.removeAt(row);
    delete m_list->takeItem(row);
    layoutListRows(m_list, 0, 240);
    syncListVisibility(m_list);
    m_status->setText(tr("状态：已移除 1 条规则，当前共 %1 条（尚未保存）").arg(m_rules.size()));
    refreshDeviceList();
    refreshConflictList();
}

void AdvancedSettings::addDeviceRule(int index)
{
    if (index < 0 || index >= m_devices.size())
        return;
    const UsbDevice &dev = m_devices[index];
    appendRule(dev.model, dev.vid, dev.pid, dev.modelFromIppUsb);
}

// ---------------------------------------------------------------------------
// 端口复用冲突诊断（只读，不写任何配置）
//
// ipp-usb 接管设备时会对该设备当前配置下的**所有** USB 接口 detach 内核驱动
// （usbio_libusb.go 的 Configure/detachKernelDriver），随后只 claim IPP 接口。
// 设备若同时暴露 7/1/2（usblp 打印类）接口，厂商驱动与 CUPS 的 usb 后端就再也
// 拿不到设备；usb-max-interfaces 只限制 IPP 连接数，并不能解决该问题，
// quirks 里唯一可行的手段就是把整机加入放行名单。
// ---------------------------------------------------------------------------
void AdvancedSettings::detectPortConflicts()
{
    if (m_conflictRunning)
        return;

    m_conflictRunning = true;
    m_btnDetectConflicts->setEnabled(false);
    m_conflictStatus->setText(tr("正在检测端口复用冲突…"));

    auto *watcher = new QFutureWatcher<PortConflictResult>(this);
    connect(watcher, &QFutureWatcher<PortConflictResult>::finished,
            this, [this, watcher]() {
        const PortConflictResult result = watcher->result();
        m_conflictRunning = false;
        watcher->deleteLater();
        m_conflicts = result.conflicts;
        m_conflictStatus->setText(result.status);
        refreshConflictList();
        m_btnDetectConflicts->setEnabled(true);
    });

    watcher->setFuture(QtConcurrent::run([]() {
        PortConflictResult result;

        QList<UsbDevice> devices;
        QString out;
        if (Privileges::inGroup(QStringLiteral("lp"))
            && Privileges::run(QStringLiteral("ipp-usb"), {QStringLiteral("check")},
                               Privileges::Elevation::Never, &out, nullptr, 60000) == 0
            && !out.isEmpty()
            && !out.contains(QStringLiteral("requires root privileges"), Qt::CaseInsensitive)) {
            for (const QString &line : out.split('\n')) {
                UsbDevice dev;
                if (parseIppUsbDevice(line, dev))
                    devices.append(dev);
            }
        } else {
            for (const QString &line : EnvChecker::lsusbImagingDevices()) {
                UsbDevice dev;
                if (parseEnvDeviceLine(line, dev))
                    devices.append(dev);
            }
        }

        if (devices.isEmpty()) {
            result.status =
                AdvancedSettings::tr("状态：未检测到 IPP-over-USB 设备，无需诊断");
            return result;
        }

        // ipp-usb 当前实际接管的设备：status 输出里带 vid:pid
        QString statusOut;
        const bool statusOk =
            Privileges::run(QStringLiteral("ipp-usb"), {QStringLiteral("status")},
                            Privileges::Elevation::Never, &statusOut, nullptr, 15000) == 0;

        // 被 ipp-usb 接管后，CUPS 的 usb 后端看不到任何设备（lpinfo -v 里没有 direct usb://）
        QString lpinfoOut;
        const bool lpinfoOk =
            Privileges::run(QStringLiteral("lpinfo"), {QStringLiteral("-v")},
                            Privileges::Elevation::Never, &lpinfoOut, nullptr, 15000) == 0;
        const bool cupsUsbMissing =
            lpinfoOk && !lpinfoOut.contains(QStringLiteral("direct usb://"));

        QString vendorHint;
        const bool hasVendor = vendorDriverInstalled(&vendorHint);

        int withInterfaceTable = 0;
        for (const UsbDevice &dev : devices) {
            const QList<UsbInterfaceRow> ifaces = interfacesFromLog(dev.vid, dev.pid);
            if (!ifaces.isEmpty())
                ++withInterfaceTable;

            bool hasUsblp = false;
            for (const UsbInterfaceRow &row : ifaces) {
                if (row.cls == 7 && row.subClass == 1 && row.proto == 2) {
                    hasUsblp = true;
                    break;
                }
            }
            if (!hasUsblp)
                continue;

            const QString ident =
                QStringLiteral("%1:%2")
                    .arg(QString::number(dev.vid, 16).rightJustified(4, '0'))
                    .arg(QString::number(dev.pid, 16).rightJustified(4, '0'));
            const bool managed = statusOk ? statusOut.contains(ident)
                                          : !deviceLogFiles(dev.vid, dev.pid).isEmpty();
            if (!managed)
                continue;   // 没被接管就谈不上冲突

            PortConflict c;
            c.vid = dev.vid;
            c.pid = dev.pid;
            const QString authoritative = mfgAndProductFromLog(dev.vid, dev.pid);
            if (!authoritative.isEmpty()) {
                c.model = authoritative;
                c.modelFromIppUsb = true;
            } else {
                c.model = dev.model;
                c.modelFromIppUsb = dev.modelFromIppUsb;
            }

            c.reasons << AdvancedSettings::tr(
                "设备暴露 7/1/2（usblp 打印类）接口，ipp-usb 接管时会对全部接口 detach 内核驱动");
            c.reasons << AdvancedSettings::tr("ipp-usb 当前正在接管该设备");
            if (cupsUsbMissing) {
                c.reasons << AdvancedSettings::tr(
                    "CUPS 的 usb 后端已看不到设备（lpinfo -v 无 direct usb://）");
            }
            if (hasVendor)
                c.reasons << AdvancedSettings::tr("检测到厂商驱动痕迹：%1").arg(vendorHint);

            result.conflicts.append(c);
        }

        if (!result.conflicts.isEmpty()) {
            result.status = AdvancedSettings::tr("状态：发现 %1 台设备存在端口复用冲突")
                                .arg(result.conflicts.size());
        } else if (withInterfaceTable == 0) {
            // 没有接口表就无从判断，不能给出"未发现冲突"这种误导性结论。
            result.status = AdvancedSettings::tr(
                "状态：未读到 ipp-usb 设备日志里的 USB 接口表，无法判断端口复用冲突"
                "（请确认设备已被 ipp-usb 识别过，且 %1 可读）")
                                .arg(QLatin1String(kIppUsbLogDir));
        } else {
            result.status = AdvancedSettings::tr("状态：已检查 %1 台设备，未发现端口复用冲突")
                                .arg(devices.size());
        }
        return result;
    }));
}

void AdvancedSettings::refreshConflictList()
{
    m_conflictList->clear();
    for (int i = 0; i < m_conflicts.size(); ++i) {
        const PortConflict &c = m_conflicts.at(i);
        auto *item = new QListWidgetItem;
        item->setData(Qt::UserRole, i);

        auto *row = new QWidget;
        auto *rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(12, 4, 12, 4);
        rowLayout->setSpacing(12);

        QString text = QStringLiteral("<b>%1</b>&nbsp;&nbsp;<span style='color:#666;'>%2:%3</span>")
                           .arg(c.model.toHtmlEscaped())
                           .arg(QString::number(c.vid, 16).rightJustified(4, '0'))
                           .arg(QString::number(c.pid, 16).rightJustified(4, '0'));
        if (!c.modelFromIppUsb) {
            text += QStringLiteral("&nbsp;&nbsp;<span style='color:#c2790b;'>%1</span>")
                        .arg(tr("段名待核实"));
        }
        for (const QString &reason : c.reasons) {
            text += QStringLiteral("<br><span style='color:#666;'>· %1</span>")
                        .arg(reason.toHtmlEscaped());
        }

        auto *label = new QLabel(text);
        label->setTextFormat(Qt::RichText);
        label->setWordWrap(true);
        rowLayout->addWidget(label, 1);

        const bool allowed = isDeviceAllowed(c.model);
        auto *btn = new QPushButton(allowed ? tr("已放行") : tr("加入放行名单"));
        btn->setEnabled(!allowed);
        if (!allowed)
            connect(btn, &QPushButton::clicked, this, [this, i]() { addConflictRule(i); });
        rowLayout->addWidget(btn);

        m_conflictList->addItem(item);
        m_conflictList->setItemWidget(item, row);
    }
    layoutListRows(m_conflictList, 0, 320);
    relayoutListLater(m_conflictList, 0, 320);
    syncListVisibility(m_conflictList);
}

void AdvancedSettings::addConflictRule(int index)
{
    if (index < 0 || index >= m_conflicts.size())
        return;
    const PortConflict c = m_conflicts.at(index);
    appendRule(c.model, c.vid, c.pid, c.modelFromIppUsb);
}

// ---------------------------------------------------------------------------
// 解除黑名单
//
// 目标：让被 quirks 拉黑的设备重新被 ipp-usb 接管，从而重新发布
// _uscan._tcp，sane-airscan 才能发现扫描仪。
//
// 只改"被点中那一段"里的 blacklist 值，而不是像 sed 那样全文替换：
// 全文替换会把同文件里其他机型的黑名单一起改掉，且无法回滚定位。
// 改完立刻用 ipp-usb 自身复核，解析失败就整份回滚。
// ---------------------------------------------------------------------------
void AdvancedSettings::refreshBlacklists()
{
    if (m_blacklistScanRunning)
        return;

    m_blacklistScanRunning = true;
    m_btnRefreshBlacklists->setEnabled(false);
    m_blacklistStatus->setText(tr("正在检查 quirks 黑名单…"));

    auto *watcher = new QFutureWatcher<BlacklistScanResult>(this);
    connect(watcher, &QFutureWatcher<BlacklistScanResult>::finished,
            this, [this, watcher]() {
        const BlacklistScanResult result = watcher->result();
        m_blacklistScanRunning = false;
        m_hasScannedBlacklists = true;
        watcher->deleteLater();
        m_blacklists = result.entries;
        m_blacklistStatus->setText(result.status);
        refreshBlacklistList();
        m_btnRefreshBlacklists->setEnabled(true);
    });

    watcher->setFuture(QtConcurrent::run([]() {
        BlacklistScanResult result;

        // 已连接设备：被拉黑的设备不会被 ipp-usb 接管，所以不能只看 status，
        // 必须重新枚举 USB（check 需 lp 组权限，否则退回 lsusb 严格判定）。
        QList<UsbDevice> devices;
        QString out;
        if (Privileges::inGroup(QStringLiteral("lp"))
            && Privileges::run(QStringLiteral("ipp-usb"), {QStringLiteral("check")},
                               Privileges::Elevation::Never, &out, nullptr, 60000) == 0
            && !out.isEmpty()
            && !out.contains(QStringLiteral("requires root privileges"), Qt::CaseInsensitive)) {
            for (const QString &line : out.split('\n')) {
                UsbDevice dev;
                if (parseIppUsbDevice(line, dev))
                    devices.append(dev);
            }
        } else {
            for (const QString &line : EnvChecker::lsusbImagingDevices()) {
                UsbDevice dev;
                if (parseEnvDeviceLine(line, dev))
                    devices.append(dev);
            }
        }

        // 段名匹配用的设备名必须是 ipp-usb 的匹配键，日志里的值最权威。
        for (UsbDevice &dev : devices) {
            const QString authoritative = mfgAndProductFromLog(dev.vid, dev.pid);
            if (!authoritative.isEmpty()) {
                dev.model = authoritative;
                dev.modelFromIppUsb = true;
            }
        }

        QStringList unreadable;
        for (const QString &path : quirkConfFiles()) {
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
                unreadable << path;
                continue;
            }
            const QString text = QString::fromUtf8(f.readAll());
            f.close();

            const QString owner = packageOwner(path);
            for (const QuirkConfSection &sec : parseQuirkConfSections(text)) {
                if (!sec.blacklistTrue)
                    continue;

                BlacklistEntry entry;
                entry.section = sec.name;
                entry.filePath = path;
                entry.line = sec.blacklistLine;
                entry.package = owner;
                for (const UsbDevice &dev : devices) {
                    if (!quirkSectionMatches(sec.name, dev.model))
                        continue;
                    entry.models << dev.model;
                    entry.devices << AdvancedSettings::tr("%1 (%2:%3)")
                                         .arg(dev.model,
                                              QString::number(dev.vid, 16).rightJustified(4, QLatin1Char('0')),
                                              QString::number(dev.pid, 16).rightJustified(4, QLatin1Char('0')));
                    entry.ids.append(qMakePair(dev.vid, dev.pid));
                }
                result.entries.append(entry);
            }
        }

        int hitting = 0;
        for (const BlacklistEntry &entry : result.entries) {
            if (!entry.devices.isEmpty())
                ++hitting;
        }

        if (result.entries.isEmpty()) {
            result.status = AdvancedSettings::tr("状态：未发现 blacklist = true 的 quirks 规则");
        } else {
            result.status = AdvancedSettings::tr("状态：发现 %1 条 blacklist = true 规则，其中 %2 条命中已连接设备")
                                .arg(result.entries.size())
                                .arg(hitting);
        }
        if (!unreadable.isEmpty()) {
            result.status += AdvancedSettings::tr("；另有 %1 个文件无法读取（如 %2）")
                                 .arg(unreadable.size())
                                 .arg(unreadable.first());
        }
        return result;
    }));
}

void AdvancedSettings::refreshBlacklistList()
{
    m_blacklistList->clear();
    for (int i = 0; i < m_blacklists.size(); ++i) {
        const BlacklistEntry &entry = m_blacklists.at(i);
        auto *item = new QListWidgetItem;
        item->setData(Qt::UserRole, i);

        auto *row = new QWidget;
        auto *rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(12, 4, 12, 4);
        rowLayout->setSpacing(12);

        QString text = QStringLiteral("<b>[%1]</b>&nbsp;&nbsp;<span style='color:#666;'>%2:%3</span>")
                           .arg(entry.section.toHtmlEscaped(),
                                entry.filePath.toHtmlEscaped())
                           .arg(entry.line);
        if (!entry.package.isEmpty()) {
            text += QStringLiteral("&nbsp;&nbsp;<span style='color:#c2790b;'>%1</span>")
                        .arg(tr("软件包 %1").arg(entry.package.toHtmlEscaped()));
        }
        if (entry.devices.isEmpty()) {
            text += QStringLiteral("<br><span style='color:#666;'>%1</span>")
                        .arg(tr("未命中任何已连接设备"));
        } else {
            text += QStringLiteral("<br><span style='color:#666;'>%1 %2</span>")
                        .arg(tr("命中已连接设备："),
                             entry.devices.join(tr("、")).toHtmlEscaped());
        }

        auto *label = new QLabel(text);
        label->setTextFormat(Qt::RichText);
        label->setWordWrap(true);
        rowLayout->addWidget(label, 1);

        auto *btn = new QPushButton(tr("解除"));
        btn->setEnabled(!m_unblockRunning);
        connect(btn, &QPushButton::clicked, this, [this, i]() { unblockBlacklist(i); });
        rowLayout->addWidget(btn);

        m_blacklistList->addItem(item);
        m_blacklistList->setItemWidget(item, row);
    }
    layoutListRows(m_blacklistList, 0, 360);
    relayoutListLater(m_blacklistList, 0, 360);
    syncListVisibility(m_blacklistList);
}

void AdvancedSettings::unblockBlacklist(int index)
{
    if (m_unblockRunning || index < 0 || index >= m_blacklists.size())
        return;

    const BlacklistEntry entry = m_blacklists.at(index);
    const QString backup = entry.filePath + QStringLiteral(".ipp-usb-assistant.bak");

    QStringList notes;
    notes << tr("将把 %1 第 %2 行 [%3] 段的 blacklist 由 true 改为 false。")
                 .arg(entry.filePath)
                 .arg(entry.line)
                 .arg(entry.section);
    notes << tr("原文件会先备份为 %1（已存在则保留最早的备份）。").arg(backup);
    if (entry.section.contains('*') || entry.section.contains('?')) {
        notes << tr("段名含通配符，改动会影响所有匹配它的机型，不只是当前设备。");
    }
    if (!entry.package.isEmpty())
        notes << tr("该文件属于软件包 %1，升级该软件包后改动会被还原。").arg(entry.package);
    notes << tr("解除后 ipp-usb 会接管该设备：厂商驱动与 CUPS 的 usb 后端将无法再访问它，"
                "若设备同时暴露 usblp 打印接口，可能出现端口复用冲突。");
    notes << tr("若该设备还被其他 quirks 段拉黑，需要逐条解除。");

    const int rc = DMessageBox::warning(
        this, tr("IPP-USB 免驱助手"),
        tr("确认解除这条黑名单规则？\n\n%1").arg(notes.join(QStringLiteral("\n\n"))),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (rc != QMessageBox::Yes)
        return;

    m_unblockRunning = true;
    refreshBlacklistList();   // 解除期间置灰所有按钮
    m_blacklistStatus->setText(tr("正在解除并重新触发设备，请稍候…"));

    auto *watcher = new QFutureWatcher<UnblockResult>(this);
    connect(watcher, &QFutureWatcher<UnblockResult>::finished, this, [this, watcher, entry]() {
        const UnblockResult result = watcher->result();
        m_unblockRunning = false;
        watcher->deleteLater();

        // 改到本程序自己的规则文件时，界面里的放行列表已经过期，必须重新读回。
        if (result.ok
            && (entry.filePath == activeQuirksPath() || entry.filePath == inactiveQuirksPath())) {
            load();
        }
        refreshBlacklists();

        if (result.ok) {
            DMessageBox::information(this, tr("IPP-USB 免驱助手"), result.message);
        } else {
            DMessageBox::warning(this, tr("IPP-USB 免驱助手"), result.message);
        }
    });

    watcher->setFuture(QtConcurrent::run([entry]() {
        UnblockResult result;
        const QString path = entry.filePath;

        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) {
            result.message = AdvancedSettings::tr("无法读取 %1：%2").arg(path, f.errorString());
            return result;
        }
        const QByteArray original = f.readAll();
        f.close();

        QString newText;
        QString err;
        if (!disableBlacklistInSection(QString::fromUtf8(original), entry.section, &newText, &err)) {
            result.message = AdvancedSettings::tr("未改动 %1：%2").arg(path, err);
            return result;
        }
        if (!validateQuirkStructure(newText, &err)) {
            result.message = AdvancedSettings::tr(
                "改动后的文件未通过结构校验，已放弃：\n\n%1").arg(err);
            return result;
        }

        const QString backup = path + QStringLiteral(".ipp-usb-assistant.bak");
        if (!QFileInfo::exists(backup)) {
            QString berr;
            if (Privileges::run(QStringLiteral("cp"),
                                {QStringLiteral("-a"), QStringLiteral("--"), path, backup},
                                Privileges::Elevation::Always, nullptr, &berr, 15000) != 0) {
                result.message = AdvancedSettings::tr("备份 %1 失败，已放弃本次操作：%2")
                                     .arg(backup, berr.trimmed());
                return result;
            }
        }

        if (!writeFileAtomic(path, newText.toUtf8(), &err)) {
            result.message = AdvancedSettings::tr("写入 %1 失败：%2").arg(path, err);
            return result;
        }

        // 用 ipp-usb 自身复核：解析失败它会直接退出，必须立刻整份回滚。
        QString detail;
        if (checkIppUsbConfig(&detail) == IppUsbConfigCheck::Broken) {
            QString rollbackErr;
            const bool restored = writeFileAtomic(path, original, &rollbackErr);
            result.message = AdvancedSettings::tr("ipp-usb 无法解析改动后的 %1，已放弃本次操作。\n\n%2\n\n%3")
                                 .arg(path, detail,
                                      restored ? AdvancedSettings::tr("已自动回滚到改动前的内容。")
                                               : AdvancedSettings::tr("自动回滚失败：%1")
                                                     .arg(rollbackErr.trimmed()));
            return result;
        }

        // 清掉 systemd 的失败/限流状态，再让 ipp-usb 重新识别设备。
        Privileges::run(QStringLiteral("systemctl"),
                        {QStringLiteral("reset-failed"), QStringLiteral("ipp-usb.service")},
                        Privileges::Elevation::Always, nullptr, nullptr, 15000);

        QStringList sysnames;
        for (const QPair<int, int> &id : entry.ids) {
            const QString name = usbSysName(id.first, id.second);
            if (!name.isEmpty() && !sysnames.contains(name))
                sysnames << name;
        }

        const bool active = EnvChecker::unitStatus(QStringLiteral("ipp-usb.service"))
                            == QLatin1String("active");
        QString triggerNote;
        if (active && !sysnames.isEmpty()) {
            for (const QString &name : sysnames) {
                Privileges::run(QStringLiteral("udevadm"),
                                {QStringLiteral("trigger"), QStringLiteral("--action=add"),
                                 QStringLiteral("--subsystem-match=usb"),
                                 QStringLiteral("--sysname-match=") + name},
                                Privileges::Elevation::Always, nullptr, nullptr, 15000);
            }
            triggerNote = AdvancedSettings::tr("已对 %1 重新触发 udev add 事件。")
                              .arg(sysnames.join(QStringLiteral(", ")));
        } else {
            Privileges::run(QStringLiteral("systemctl"),
                            {QStringLiteral("restart"), QStringLiteral("ipp-usb.service")},
                            Privileges::Elevation::Always, nullptr, nullptr, 30000);
            triggerNote = AdvancedSettings::tr("已重启 ipp-usb 服务。");
        }

        QThread::msleep(5000);   // 等 ipp-usb 重新识别设备并写日志

        QStringList lines;
        lines << AdvancedSettings::tr("已把 %1 中 [%2] 段的 blacklist 改为 false。")
                     .arg(path, entry.section);
        lines << triggerNote;

        const QMap<QString, QuirkLogState> states = quirkStatesFromLogs();
        for (const QString &model : entry.models) {
            const auto it = states.constFind(model);
            if (it == states.constEnd()) {
                lines << AdvancedSettings::tr("「%1」：ipp-usb 日志里还没有它的记录，无法确认是否已解除。")
                             .arg(model);
            } else if (it->noQuirks) {
                lines << AdvancedSettings::tr("「%1」：日志显示未命中任何 quirks 段，已不再被拉黑。")
                             .arg(model);
            } else if (it->blacklisted) {
                lines << AdvancedSettings::tr("「%1」：仍被拉黑（blacklist = true，来自 %2），请继续解除其余规则。")
                             .arg(model, it->source());
            } else {
                lines << AdvancedSettings::tr("「%1」：已解除（blacklist = false，来自 %2）。")
                             .arg(model, it->source());
            }
        }

        QString statusOut;
        if (Privileges::run(QStringLiteral("ipp-usb"), {QStringLiteral("status")},
                            Privileges::Elevation::Never, &statusOut, nullptr, 15000) == 0) {
            for (const QPair<int, int> &id : entry.ids) {
                const QString ident =
                    QStringLiteral("%1:%2")
                        .arg(QString::number(id.first, 16).rightJustified(4, QLatin1Char('0')),
                             QString::number(id.second, 16).rightJustified(4, QLatin1Char('0')));
                lines << (statusOut.contains(ident)
                              ? AdvancedSettings::tr("ipp-usb 已接管 %1。").arg(ident)
                              : AdvancedSettings::tr("ipp-usb 尚未接管 %1。").arg(ident));
            }
        }

        QString airOut;
        if (Privileges::run(QStringLiteral("airscan-discover"), {},
                            Privileges::Elevation::Never, &airOut, nullptr, 30000) != 0
            || airOut.trimmed().isEmpty()) {
            lines << AdvancedSettings::tr(
                "airscan-discover 仍未发现扫描设备（请确认 sane-airscan 已安装且 avahi-daemon 正在运行）。");
        } else {
            lines << AdvancedSettings::tr("airscan-discover 输出：\n%1").arg(airOut.trimmed());
        }

        result.ok = true;
        result.message = lines.join(QStringLiteral("\n\n"));
        return result;
    }));
}

// ---------------------------------------------------------------------------
// 扫描排除（sane-airscan）
// ---------------------------------------------------------------------------

// airscan-discover 输出形如：
//   [devices]
//     Pantum M6600NW series (USB) = http://127.0.0.1:60000/eSCL/, eSCL
// 其中左侧就是 sane-airscan 用于 [blacklist] name 匹配的 DNS-SD network name
// （zeroconf_devinfo_lookup(dev->name)->name），可直接写入配置文件。
bool AdvancedSettings::parseAirscanDevice(const QString &line, AirscanDevice &dev)
{
    const QString s = line.trimmed();
    if (s.isEmpty() || s.startsWith('[') || s.startsWith('#'))
        return false;

    // 名称可含空格与逗号（如 "... series (USB)"），故左侧用非贪婪；
    // URI 与协议名均不含空白，用 \S+ 精确界定。
    static const QRegularExpression re(R"(^(.+?)\s+=\s+(\S+?)\s*,\s*(\S+)\s*$)");
    auto m = re.match(s);
    if (!m.hasMatch())
        return false;

    dev.name = dequote(m.captured(1).trimmed());
    dev.uri = m.captured(2).trimmed();
    dev.proto = m.captured(3).trimmed();
    // airscan-discover 对本地回环可能输出 IPv6 字面量 [::1]，
    // 与扫描管理页保持一致，显示为 localhost 更易读。
    if (dev.uri.contains(QLatin1String("[::1]")))
        dev.uri.replace(QLatin1String("[::1]"), QLatin1String("localhost"));
    return !dev.name.isEmpty();
}

// 排除 airscan 后必须有别的 SANE 后端接管，否则该设备扫描功能直接消失。
// 后端来源有两处：dll.conf 本体，以及 dll.d/ 下的 drop-in 文件
// （厂商驱动普遍走 drop-in，例如奔图装的是 /etc/sane.d/dll.d/pantum_*）。
// 只看 dll.conf 会把这批设备误判成"没有其他后端"。
bool AdvancedSettings::hasAlternativeSaneBackend()
{
    return hasNonAirscanBackend(readFile(QStringLiteral("/etc/sane.d/dll.conf")))
           || dirHasNonAirscanBackend(QStringLiteral("/etc/sane.d/dll.d"));
}

bool AdvancedSettings::isScanExcluded(const QString &pattern, ExcludeField field) const
{
    for (const ScanExcludeRule &r : m_scanExcludes) {
        if (r.field == field && r.pattern.compare(pattern, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}

void AdvancedSettings::addExcludeRule(const QString &pattern, ExcludeField field)
{
    // sane-airscan 的 INI 解析器把 " 当作字符串起止（PRS_STRING），
    // 把 \ 当作转义引导（PRS_STRING_BSLASH，支持 \n \t \xNN 等），
    // 二者出现在设备名里都会破坏配置语义，直接拒绝。
    if (pattern.contains('"') || pattern.contains('\\')) {
        DMessageBox::warning(this, tr("IPP-USB 免驱助手"),
                             tr("设备名称不能包含双引号或反斜杠，否则会破坏配置文件格式。"));
        return;
    }
    if (isScanExcluded(pattern, field)) {
        DMessageBox::information(this, tr("IPP-USB 免驱助手"),
                                 tr("该规则已存在于扫描排除列表中。"));
        return;
    }

    m_scanExcludes.append({pattern, field});
    refreshScanExcludeList();
    m_scanExcludeStatus->setText(tr("状态：已添加规则，当前共 %1 条（尚未保存）")
                                     .arg(m_scanExcludes.size()));
}

void AdvancedSettings::loadScanExcludes()
{
    m_scanExcludes.clear();

    const QString text = readFile(QLatin1String(kAirscanPath));
    if (text.isEmpty()) {
        m_scanExcludeStatus->setText(tr("状态：暂无扫描排除规则，保存后自动创建配置文件。"));
    } else {
        bool inBlacklist = false;
        for (const QString &raw : text.split('\n')) {
            QString line = raw.trimmed();
            if (line.isEmpty() || line.startsWith('#') || line.startsWith(';'))
                continue;

            if (line.startsWith('[')) {
                inBlacklist = line.compare(QStringLiteral("[blacklist]"), Qt::CaseInsensitive) == 0;
                continue;
            }
            if (!inBlacklist)
                continue;

            const int eq = line.indexOf('=');
            if (eq < 0)
                continue;
            const QString key = line.left(eq).trimmed().toLower();
            const QString value = dequote(line.mid(eq + 1).trimmed());
            if (value.isEmpty())
                continue;

            if (key == QLatin1String("model"))
                m_scanExcludes.append({value, ExcludeField::Model});
            else if (key == QLatin1String("name"))
                m_scanExcludes.append({value, ExcludeField::Name});
        }
        m_scanExcludeStatus->setText(tr("状态：已加载 %1 条扫描排除规则").arg(m_scanExcludes.size()));
    }

    refreshScanExcludeList();
}

void AdvancedSettings::refreshScanExcludeList()
{
    m_scanExcludeList->clear();
    for (const ScanExcludeRule &r : m_scanExcludes) {
        const QString tag = (r.field == ExcludeField::Model) ? tr("型号") : tr("网络名");
        m_scanExcludeList->addItem(QStringLiteral("%1    [%2]").arg(r.pattern, tag));
    }
    layoutListRows(m_scanExcludeList, 48, 240);
}

void AdvancedSettings::refreshAirscanList()
{
    m_airscanList->clear();
    for (int i = 0; i < m_airscanDevices.size(); ++i) {
        const AirscanDevice &dev = m_airscanDevices[i];
        auto *item = new QListWidgetItem;
        item->setData(Qt::UserRole, i);

        auto *row = new QWidget;
        auto *rowLayout = new QHBoxLayout(row);
        // 扫描设备也是单行内容，行高压紧更协调
        rowLayout->setContentsMargins(12, 4, 12, 4);
        rowLayout->setSpacing(12);

        const QString text = QStringLiteral("<b>%1</b>&nbsp;&nbsp;"
                                            "<span style='color:#666;'>%2 · %3</span>")
                                 .arg(dev.name.toHtmlEscaped())
                                 .arg(dev.proto.toHtmlEscaped())
                                 .arg(dev.uri.toHtmlEscaped());
        auto *label = new QLabel(text);
        label->setTextFormat(Qt::RichText);
        rowLayout->addWidget(label, 1);

        // 已按网络名排除时置灰；型号维度单独判断，两者互不覆盖。
        const bool excluded = isScanExcluded(dev.name, ExcludeField::Name);
        auto *btn = new QPushButton(excluded ? tr("已排除") : tr("排除扫描"));
        btn->setEnabled(!excluded);
        if (!excluded) {
            connect(btn, &QPushButton::clicked, this, [this, i]() { excludeDeviceScan(i); });
        }
        rowLayout->addWidget(btn);

        m_airscanList->addItem(item);
        m_airscanList->setItemWidget(item, row);
    }
    layoutListRows(m_airscanList, 48, 240);
    relayoutListLater(m_airscanList, 48, 240);
}

void AdvancedSettings::refreshAirscanDevices()
{
    if (m_airscanScanRunning)
        return;

    m_airscanScanRunning = true;
    m_btnRefreshAirscan->setEnabled(false);
    m_airscanStatus->setText(tr("正在通过 airscan-discover 检测扫描设备…"));
    m_airscanDevices.clear();
    refreshAirscanList();

    auto *watcher = new QFutureWatcher<QPair<QList<AirscanDevice>, QString>>(this);
    connect(watcher, &QFutureWatcher<QPair<QList<AirscanDevice>, QString>>::finished,
            this, [this, watcher]() {
        const auto result = watcher->result();
        m_airscanScanRunning = false;
        watcher->deleteLater();
        m_airscanDevices = result.first;
        m_airscanStatus->setText(result.second);
        refreshAirscanList();
        m_btnRefreshAirscan->setEnabled(true);
    });
    watcher->setFuture(QtConcurrent::run([]() {
        QList<AirscanDevice> devs;
        QString status;

        // airscan-discover 不需要 root，输出即权威的 DNS-SD network name。
        QString out;
        const int code = Privileges::run(QStringLiteral("airscan-discover"), {},
                                         Privileges::Elevation::Never, &out, nullptr, 30000);
        if (code != 0 || out.isEmpty()) {
            status = AdvancedSettings::tr(
                "未检测到 airscan 设备。请确认已安装 sane-airscan，且 avahi-daemon 正在运行。");
            return qMakePair(devs, status);
        }

        QString lastName;
        for (const QString &line : out.split('\n')) {
            AirscanDevice dev;
            if (!parseAirscanDevice(line, dev))
                continue;
            // 同一设备的多个端点（eSCL/WSD）会输出多行同名记录，只保留第一条。
            if (dev.name == lastName)
                continue;
            lastName = dev.name;
            devs.append(dev);
        }
        status = AdvancedSettings::tr("检测到 %1 个 airscan 扫描设备").arg(devs.size());
        return qMakePair(devs, status);
    }));
}

void AdvancedSettings::excludeDeviceScan(int index)
{
    if (index < 0 || index >= m_airscanDevices.size())
        return;

    const AirscanDevice &dev = m_airscanDevices[index];

    // 排除后若无其他后端接管，用户将彻底失去扫描能力，先确认再落地。
    if (!hasAlternativeSaneBackend()) {
        const int rc = DMessageBox::warning(
            this, tr("IPP-USB 免驱助手"),
            tr("未检测到其他已启用的 SANE 后端（/etc/sane.d/dll.conf 与 dll.d/ 中仅有 airscan）。\n\n"
               "排除该设备后，若厂商驱动未正确安装，扫描功能将完全不可用。\n"
               "是否仍要继续？"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (rc != QMessageBox::Yes)
            return;
    }

    addExcludeRule(dev.name, ExcludeField::Name);
    refreshAirscanList();
}

void AdvancedSettings::addScanExclude()
{
    bool ok = false;
    QString text = QInputDialog::getText(
        this, tr("手动添加扫描排除规则"),
        tr("输入设备型号或 DNS-SD 网络名，支持通配符（例如 Pantum*）。\n"
           "型号形如“Pantum M6600NW series”，网络名形如“Pantum M6600NW series (USB)”。"),
        QLineEdit::Normal, QString(), &ok);
    if (!ok || text.trimmed().isEmpty())
        return;

    const QString pattern = text.trimmed();
    // ipp-usb 接管的设备网络名都带 " (USB)" 后缀，据此自动选择匹配字段。
    const ExcludeField field = pattern.contains(QStringLiteral(" (USB)"))
                                   ? ExcludeField::Name
                                   : ExcludeField::Model;
    addExcludeRule(pattern, field);
}

void AdvancedSettings::removeScanExclude()
{
    const int row = m_scanExcludeList->currentRow();
    if (row < 0 || row >= m_scanExcludes.size()) {
        DMessageBox::information(this, tr("IPP-USB 免驱助手"), tr("请先选择要删除的排除规则。"));
        return;
    }
    m_scanExcludes.removeAt(row);
    refreshScanExcludeList();
    refreshAirscanList();
    m_scanExcludeStatus->setText(tr("状态：已移除 1 条规则，当前共 %1 条（尚未保存）")
                                     .arg(m_scanExcludes.size()));
}

QString AdvancedSettings::renderScanExcludeFile() const
{
    QStringList out;
    out << tr("# IPP-USB 免驱助手 - 扫描排除规则");
    out << tr("# 本文件由 ipp-usb 免驱助手自动生成，手工修改可能被覆盖。");
    out << QStringLiteral("#");
    out << tr("# 被列出的设备不再通过 sane-airscan（eSCL）提供扫描，");
    out << tr("# 但 IPP 免驱打印不受影响：CUPS 打印链路不经过 sane-airscan。");
    out << tr("# 适用于厂商提供原生 SANE 扫描驱动、打印仍走免驱的一体机。");
    out << QStringLiteral("#");
    out << tr("# model = 硬件型号（DNS-SD TXT 记录）；name = DNS-SD 网络名，");
    out << tr("#         ipp-usb 接管的设备网络名带 \" (USB)\" 后缀。");
    out << tr("# 两个字段均由 sane-airscan 用 fnmatch 做 glob 匹配。");
    out << QString();
    out << QStringLiteral("[blacklist]");

    for (const ScanExcludeRule &r : m_scanExcludes) {
        const QString key = (r.field == ExcludeField::Model)
                                ? QStringLiteral("model")
                                : QStringLiteral("name");
        out << QStringLiteral("%1 = %2").arg(key, quoteIniValue(r.pattern));
    }
    out << QString();
    return out.join('\n');
}

bool AdvancedSettings::writeScanExcludeFile(QString *errorText) const
{
    return writeFileAtomic(QLatin1String(kAirscanPath),
                           renderScanExcludeFile().toUtf8(), errorText);
}

void AdvancedSettings::saveScanExcludes()
{
    // 规则为空时删除配置文件，避免残留一个空的 [blacklist] 段。
    if (m_scanExcludes.isEmpty()) {
        const QString text = readFile(QLatin1String(kAirscanPath));
        if (text.isEmpty()) {
            m_scanExcludeStatus->setText(tr("状态：没有需要保存的规则。"));
            return;
        }
        QString rmErr;
        if (Privileges::run(QStringLiteral("rm"),
                            {QStringLiteral("-f"), QLatin1String(kAirscanPath)},
                            Privileges::Elevation::Always, nullptr, &rmErr, 10000) != 0) {
            DMessageBox::warning(this, tr("IPP-USB 免驱助手"),
                                 tr("删除配置文件失败：%1").arg(rmErr.trimmed()));
            return;
        }
        m_scanExcludeStatus->setText(tr("状态：已清空扫描排除规则"));
        DMessageBox::information(this, tr("IPP-USB 免驱助手"),
                                 tr("已删除扫描排除配置，所有设备恢复通过 airscan 扫描。"));
        refreshAirscanList();
        return;
    }

    QString err;
    if (!writeScanExcludeFile(&err)) {
        DMessageBox::warning(this, tr("IPP-USB 免驱助手"), err);
        return;
    }

    m_scanExcludeStatus->setText(tr("状态：已保存 %1 条扫描排除规则").arg(m_scanExcludes.size()));
    DMessageBox::information(
        this, tr("IPP-USB 免驱助手"),
        tr("配置已保存到 %1。\n\n规则立即生效，无需重新插拔设备或重启服务；"
           "打印功能不受影响。")
            .arg(QLatin1String(kAirscanPath)));
    refreshAirscanList();
}
