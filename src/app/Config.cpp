#include "Config.h"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QSettings>

#include <cmath>
#include <optional>

namespace dms::app {
namespace {

// ---- issue 收集:所有校验路径共享,一轮凑齐全部问题再返回 ----
class Issues
{
public:
    void add(const QString &path, const QString &message)
    {
        list_.append(ConfigIssue{path, message});
    }
    bool empty() const { return list_.isEmpty(); }
    int size() const { return list_.size(); }
    const QList<ConfigIssue> &list() const { return list_; }

private:
    QList<ConfigIssue> list_;
};

// ASCII [A-Za-z0-9_-]:QChar::isLetter 对非拉丁字母也返回 true,必须按字节判
bool isValidDeviceId(const QString &id)
{
    if (id.isEmpty() || id.size() > 64)
        return false;
    for (const QChar &c : id) {
        const char l = c.toLatin1(); // 非 Latin-1 映射为 0,自然落入非法
        const bool ok = (l >= 'a' && l <= 'z') || (l >= 'A' && l <= 'Z')
                        || (l >= '0' && l <= '9') || l == '_' || l == '-';
        if (!ok)
            return false;
    }
    return true;
}

// 合法 IP 或 DNS 名(简化校验:字母数字点短横线、无 "..";完整 RFC 域名不属 MVP)
bool isValidHost(const QString &host)
{
    if (host.isEmpty() || host.size() > 253)
        return false;
    QHostAddress addr;
    if (addr.setAddress(host))
        return true;
    if (host.startsWith('.') || host.endsWith('.') || host.contains(".."))
        return false;
    for (const QChar &c : host) {
        const char l = c.toLatin1();
        const bool ok = (l >= 'a' && l <= 'z') || (l >= 'A' && l <= 'Z')
                        || (l >= '0' && l <= '9') || l == '.' || l == '-';
        if (!ok)
            return false;
    }
    return true;
}

bool isValidIpAddress(const QString &s) // UDP 字段:只接受字面 IP,不做 DNS 解析
{
    QHostAddress addr;
    return addr.setAddress(s);
}

// JSON 数值字段:必须是整数且落在 [min,max],否则记 issue
// (JSON 数字一律经 double,QJsonValue 没有独立整数类型)
bool jsonInt(const QJsonObject &o, const QString &key, double min, double max,
             const QString &path, qint64 *out, Issues *issues)
{
    const QJsonValue v = o.value(key);
    if (!v.isDouble()) {
        issues->add(path + "." + key, QStringLiteral("应为整数"));
        return false;
    }
    const double d = v.toDouble();
    if (d != std::floor(d) || d < min || d > max) {
        issues->add(path + "." + key,
                    QStringLiteral("应为 [%1, %2] 内的整数,实际 %3")
                        .arg(min).arg(max).arg(d));
        return false;
    }
    *out = qint64(d);
    return true;
}

bool jsonString(const QJsonObject &o, const QString &key, const QString &path,
                QString *out, Issues *issues)
{
    const QJsonValue v = o.value(key);
    if (!v.isString()) {
        issues->add(path + "." + key, QStringLiteral("应为字符串"));
        return false;
    }
    *out = v.toString();
    return true;
}

// 各 transport 的合法字段白名单:混用/未知字段拒绝并指明路径(docs/15 §3)
const QStringList &tcpKeys()
{
    static const QStringList keys = {QStringLiteral("id"), QStringLiteral("name"),
                                     QStringLiteral("enabled"), QStringLiteral("transport"),
                                     QStringLiteral("host"), QStringLiteral("port"),
                                     QStringLiteral("metrics"), QStringLiteral("alarm_rules")};
    return keys;
}
const QStringList &udpKeys()
{
    static const QStringList keys = {QStringLiteral("id"), QStringLiteral("name"),
                                     QStringLiteral("enabled"), QStringLiteral("transport"),
                                     QStringLiteral("bind_address"), QStringLiteral("bind_port"),
                                     QStringLiteral("peer_address"), QStringLiteral("peer_port"),
                                     QStringLiteral("metrics"), QStringLiteral("alarm_rules")};
    return keys;
}
const QStringList &serialKeys()
{
    static const QStringList keys = {QStringLiteral("id"), QStringLiteral("name"),
                                     QStringLiteral("enabled"), QStringLiteral("transport"),
                                     QStringLiteral("port_name"), QStringLiteral("baud_rate"),
                                     QStringLiteral("data_bits"), QStringLiteral("parity"),
                                     QStringLiteral("stop_bits"), QStringLiteral("flow_control"),
                                     QStringLiteral("metrics"), QStringLiteral("alarm_rules")};
    return keys;
}

// 校验 metrics:设备实际提供的指标 ID(docs/15 §3)。缺失保持默认四项;
// 有任何问题时 out 不动(仍是四项),后续规则交叉校验不会因此误报
void parseMetrics(const QJsonObject &device, const QString &path, QList<quint16> *out,
                  Issues *issues)
{
    if (!device.contains(QStringLiteral("metrics")))
        return;
    const QJsonValue v = device.value(QStringLiteral("metrics"));
    if (!v.isArray() || v.toArray().isEmpty()) {
        issues->add(path + ".metrics", QStringLiteral("应为非空数组"));
        return;
    }
    QList<quint16> metrics;
    bool ok = true;
    int index = 0;
    for (const QJsonValue &item : v.toArray()) {
        const QString itemPath = QStringLiteral("%1.metrics[%2]").arg(path).arg(index++);
        const double d = item.toDouble();
        if (!item.isDouble() || d != std::floor(d) || d < 1 || d > 4) {
            issues->add(itemPath, QStringLiteral("应为 1..4 内的整数"));
            ok = false;
        } else if (metrics.contains(quint16(d))) {
            issues->add(itemPath, QStringLiteral("指标重复"));
            ok = false;
        } else {
            metrics.append(quint16(d));
        }
    }
    if (ok)
        *out = metrics;
}

// 校验 alarm_rules(阈值语义属于 S6 AlarmEngine,这里只保证配置可用)。
// metric_id 必须在设备声明的 metrics 内:为不上报的指标写规则永远不会触发,
// 多半是 metrics 漏写或 metric_id 写错,按配置错误拒绝
void parseAlarmRules(const QJsonObject &device, const QString &path,
                     const QList<quint16> &metrics, QList<AlarmRuleConfig> *out,
                     Issues *issues)
{
    static const QStringList allowed = {QStringLiteral("metric_id"), QStringLiteral("low"),
                                        QStringLiteral("high"), QStringLiteral("hysteresis")};
    // alarm_rules 可为空(docs/15 §3):缺失视同空数组,只有"写了但类型不对"才拒绝
    if (!device.contains(QStringLiteral("alarm_rules")))
        return;
    const QJsonValue v = device.value(QStringLiteral("alarm_rules"));
    if (!v.isArray()) {
        issues->add(path + ".alarm_rules", QStringLiteral("应为数组"));
        return;
    }
    QSet<quint16> seenMetrics;
    int index = 0;
    for (const QJsonValue &item : v.toArray()) {
        const QString rulePath = QStringLiteral("%1.alarm_rules[%2]").arg(path).arg(index++);
        if (!item.isObject()) {
            issues->add(rulePath, QStringLiteral("应为对象"));
            continue;
        }
        const QJsonObject rule = item.toObject();
        for (const QString &k : rule.keys()) {
            if (!allowed.contains(k))
                issues->add(rulePath + "." + k, QStringLiteral("未知字段"));
        }

        AlarmRuleConfig cfg;
        qint64 metricId = 0;
        bool ok = jsonInt(rule, QStringLiteral("metric_id"), 1, 4, rulePath, &metricId, issues)
                  && !seenMetrics.contains(quint16(metricId));
        if (ok) {
            seenMetrics.insert(quint16(metricId));
        } else if (metricId >= 1 && metricId <= 4) {
            issues->add(rulePath + ".metric_id", QStringLiteral("同设备内重复"));
            ok = false;
        }
        if (!ok)
            continue;
        if (!metrics.contains(quint16(metricId))) {
            issues->add(rulePath + ".metric_id",
                        QStringLiteral("指标 %1 不在该设备的 metrics 声明内").arg(metricId));
            continue;
        }
        cfg.metricId = quint16(metricId);

        for (const char *name : {"low", "high", "hysteresis"}) {
            const QJsonValue fv = rule.value(QLatin1String(name));
            if (!fv.isDouble() || !std::isfinite(fv.toDouble())) {
                issues->add(rulePath + "." + name, QStringLiteral("应为有限数"));
                ok = false;
            }
        }
        if (!ok)
            continue;
        cfg.low = rule.value(QStringLiteral("low")).toDouble();
        cfg.high = rule.value(QStringLiteral("high")).toDouble();
        cfg.hysteresis = rule.value(QStringLiteral("hysteresis")).toDouble();
        if (cfg.low >= cfg.high) {
            issues->add(rulePath, QStringLiteral("low 必须小于 high"));
            continue;
        }
        if (cfg.hysteresis < 0.0 || cfg.hysteresis > (cfg.high - cfg.low) / 2) {
            issues->add(rulePath + ".hysteresis",
                        QStringLiteral("应在 [0, (high-low)/2] 内,实际 %1")
                            .arg(cfg.hysteresis));
            continue;
        }
        out->append(cfg);
    }
}

// 单台设备项校验;有 issue 时 out 的内容不可信(调用方不会收录该设备)
void parseDevice(const QJsonObject &device, const QString &path,
                 DeviceConnectionConfig *out, Issues *issues)
{
    for (const QString &k : device.keys()) {
        // transport 值未知时按三种 transport 的并集检查,
        // 让"未知字段"与"transport 非法"一起报出来
        const bool known = tcpKeys().contains(k) || udpKeys().contains(k)
                           || serialKeys().contains(k);
        if (!known)
            issues->add(path + "." + k, QStringLiteral("未知字段"));
    }

    QString id, name, transport;
    if (!jsonString(device, QStringLiteral("id"), path, &id, issues))
        return;
    if (!isValidDeviceId(id)) {
        issues->add(path + ".id",
                    QStringLiteral("应为 1-64 个 ASCII 字母/数字/下划线/短横线"));
        return;
    }
    out->id = id;

    if (!jsonString(device, QStringLiteral("name"), path, &name, issues))
        return;
    if (name.isEmpty() || name.size() > 128) {
        issues->add(path + ".name", QStringLiteral("长度应为 1-128"));
        return;
    }
    out->name = name;

    if (!device.value(QStringLiteral("enabled")).isBool()) {
        issues->add(path + ".enabled", QStringLiteral("应为布尔值"));
        return;
    }
    out->enabled = device.value(QStringLiteral("enabled")).toBool();

    if (!jsonString(device, QStringLiteral("transport"), path, &transport, issues))
        return;
    if (transport != QStringLiteral("tcp") && transport != QStringLiteral("udp")
        && transport != QStringLiteral("serial")) {
        issues->add(path + ".transport", QStringLiteral("应为 tcp/udp/serial"));
        return;
    }
    out->transport = transport;

    // 其余字段按 transport 分派;udp/serial 的深度校验保证配置可用性,
    // 会话实现与字段消费是 S7 范围(S4 只建 tcp 会话)
    if (transport == QStringLiteral("tcp")) {
        for (const QString &k : device.keys()) {
            if ((udpKeys().contains(k) && !tcpKeys().contains(k)))
                issues->add(path + "." + k, QStringLiteral("tcp 设备不允许的 udp 字段"));
            if ((serialKeys().contains(k) && !tcpKeys().contains(k)))
                issues->add(path + "." + k, QStringLiteral("tcp 设备不允许的 serial 字段"));
        }
        QString host;
        if (jsonString(device, QStringLiteral("host"), path, &host, issues)) {
            if (!isValidHost(host))
                issues->add(path + ".host", QStringLiteral("应为合法 IP 或 DNS 名"));
            else
                out->host = host;
        }
        qint64 port = 0;
        if (jsonInt(device, QStringLiteral("port"), 1, 65535, path, &port, issues))
            out->port = quint16(port);
    } else if (transport == QStringLiteral("udp")) {
        for (const QString &k : device.keys()) {
            if ((tcpKeys().contains(k) && !udpKeys().contains(k)))
                issues->add(path + "." + k, QStringLiteral("udp 设备不允许的 tcp 字段"));
            if ((serialKeys().contains(k) && !udpKeys().contains(k)))
                issues->add(path + "." + k, QStringLiteral("udp 设备不允许的 serial 字段"));
        }
        QString bind, peer;
        if (jsonString(device, QStringLiteral("bind_address"), path, &bind, issues)) {
            if (!isValidIpAddress(bind))
                issues->add(path + ".bind_address", QStringLiteral("应为合法 IP"));
            else
                out->bindAddress = bind;
        }
        if (jsonString(device, QStringLiteral("peer_address"), path, &peer, issues)) {
            if (!isValidIpAddress(peer))
                issues->add(path + ".peer_address", QStringLiteral("应为合法 IP"));
            else if (peer == QStringLiteral("0.0.0.0") || peer == QStringLiteral("::"))
                issues->add(path + ".peer_address", QStringLiteral("不允许通配地址"));
            else
                out->peerAddress = peer;
        }
        qint64 bindPort = 0, peerPort = 0;
        if (jsonInt(device, QStringLiteral("bind_port"), 1, 65535, path, &bindPort, issues))
            out->bindPort = quint16(bindPort);
        if (jsonInt(device, QStringLiteral("peer_port"), 1, 65535, path, &peerPort, issues))
            out->peerPort = quint16(peerPort);
    } else { // serial
        for (const QString &k : device.keys()) {
            if ((tcpKeys().contains(k) && !serialKeys().contains(k)))
                issues->add(path + "." + k, QStringLiteral("serial 设备不允许的 tcp 字段"));
            if ((udpKeys().contains(k) && !serialKeys().contains(k)))
                issues->add(path + "." + k, QStringLiteral("serial 设备不允许的 udp 字段"));
        }
        QString portName;
        if (jsonString(device, QStringLiteral("port_name"), path, &portName, issues)) {
            if (portName.isEmpty())
                issues->add(path + ".port_name", QStringLiteral("不允许为空"));
            else
                out->portName = portName;
        }
        static const QList<qint64> kBauds = {9600, 19200, 38400, 57600, 115200};
        qint64 baud = 0, dataBits = 0, stopBits = 0;
        if (jsonInt(device, QStringLiteral("baud_rate"), 9600, 115200, path, &baud, issues)) {
            if (!kBauds.contains(baud)) {
                issues->add(path + ".baud_rate",
                            QStringLiteral("应为 9600/19200/38400/57600/115200 之一"));
            } else {
                out->baudRate = qint32(baud);
            }
        }
        if (jsonInt(device, QStringLiteral("data_bits"), 7, 8, path, &dataBits, issues))
            out->dataBits = int(dataBits);
        if (jsonInt(device, QStringLiteral("stop_bits"), 1, 2, path, &stopBits, issues))
            out->stopBits = int(stopBits);
        for (const char *field : {"parity", "flow_control"}) {
            QString value;
            if (jsonString(device, QLatin1String(field), path, &value, issues)) {
                static const QStringList kParity = {QStringLiteral("none"),
                                                    QStringLiteral("even"), QStringLiteral("odd")};
                static const QStringList kFlow = {QStringLiteral("none"),
                                                  QStringLiteral("hardware"),
                                                  QStringLiteral("software")};
                const bool ok = field[0] == 'p' ? kParity.contains(value) : kFlow.contains(value);
                if (!ok) {
                    issues->add(path + "." + field, QStringLiteral("枚举值非法"));
                } else if (field[0] == 'p') {
                    out->parity = value;
                } else {
                    out->flowControl = value;
                }
            }
        }
    }

    parseMetrics(device, path, &out->metrics, issues);
    parseAlarmRules(device, path, out->metrics, &out->alarmRules, issues);
}

void parseDevicesJson(const QByteArray &bytes, QList<DeviceConnectionConfig> *devices,
                      Issues *issues)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        issues->add(QStringLiteral("devices.json"),
                    parseError.error == QJsonParseError::NoError
                        ? QStringLiteral("应为 JSON 对象")
                        : QStringLiteral("JSON 语法错误:%1").arg(parseError.errorString()));
        return;
    }
    const QJsonObject root = doc.object();
    for (const QString &k : root.keys()) {
        if (k != QStringLiteral("schema_version") && k != QStringLiteral("devices"))
            issues->add(QStringLiteral("devices.") + k, QStringLiteral("未知字段"));
    }

    qint64 schemaVersion = 0;
    if (!jsonInt(root, QStringLiteral("schema_version"), 1, 1, QStringLiteral("devices"),
                 &schemaVersion, issues))
        return; // 未知 schema 不猜字段含义,后续校验无意义(docs/15 §3)
    if (schemaVersion != 1) {
        issues->add(QStringLiteral("devices.schema_version"),
                    QStringLiteral("不支持的版本 %1").arg(schemaVersion));
        return;
    }

    const QJsonValue devs = root.value(QStringLiteral("devices"));
    if (!devs.isArray()) {
        issues->add(QStringLiteral("devices.devices"), QStringLiteral("应为数组"));
        return;
    }

    // 跨设备唯一性(docs/15 §3):id、tcp host/port、udp 四元组、串口名。
    // UDP 允许同 bind 不同 peer(共享 socket 按来源路由,协议 §7),
    // 但四元组整体唯一;串口仅启用设备查重——停用设备不打开串口,
    // 同名配置允许保留(等启用时再暴露冲突)
    QSet<QString> ids, tcpEndpoints, udpTuples, enabledSerialPorts;
    int index = 0;
    for (const QJsonValue &item : devs.toArray()) {
        const QString path = QStringLiteral("devices[%1]").arg(index++);
        if (!item.isObject()) {
            issues->add(path, QStringLiteral("应为对象"));
            continue;
        }
        DeviceConnectionConfig cfg;
        const int issuesBefore = issues->size();
        parseDevice(item.toObject(), path, &cfg, issues);
        if (issues->size() != issuesBefore)
            continue; // 该设备有问题:不收录,也不参与唯一性检查(半成品值会误报)
        if (!ids.contains(cfg.id)) {
            ids.insert(cfg.id);
        } else {
            issues->add(path + ".id", QStringLiteral("设备 id 重复:%1").arg(cfg.id));
            continue;
        }
        if (cfg.transport == QStringLiteral("tcp")) {
            const QString endpoint =
                cfg.host + QStringLiteral(":") + QString::number(cfg.port);
            if (!tcpEndpoints.contains(endpoint)) {
                tcpEndpoints.insert(endpoint);
            } else {
                issues->add(path, QStringLiteral("host/port 已被其他设备占用:%1").arg(endpoint));
                continue;
            }
        } else if (cfg.transport == QStringLiteral("udp")) {
            const QString tuple = cfg.bindAddress + QStringLiteral(":")
                                  + QString::number(cfg.bindPort) + QStringLiteral(",")
                                  + cfg.peerAddress + QStringLiteral(":")
                                  + QString::number(cfg.peerPort);
            if (!udpTuples.contains(tuple)) {
                udpTuples.insert(tuple);
            } else {
                issues->add(path, QStringLiteral("udp 四元组已被其他设备占用:%1").arg(tuple));
                continue;
            }
        } else if (cfg.enabled) {
            // 停用设备不占串口,启用设备不能重复占用同一串口(docs/15 §3)
            if (!enabledSerialPorts.contains(cfg.portName)) {
                enabledSerialPorts.insert(cfg.portName);
            } else {
                issues->add(path, QStringLiteral("串口已被启用的其他设备占用:%1")
                                       .arg(cfg.portName));
                continue;
            }
        }
        // 原始对象随快照保留:DB 侧 config_json 镜像用,语义与源对象一致
        cfg.rawJson = QString::fromUtf8(
            QJsonDocument(item.toObject()).toJson(QJsonDocument::Compact));
        devices->append(cfg);
    }
}

// ---- app.ini ----

// 整型键:缺失取默认;类型错/越界记 issue(INI 值都是字符串,必须带 ok 判)
qint64 iniInt(const QHash<QString, QString> &folded, const QString &key, qint64 minV,
              qint64 maxV, qint64 fallback, Issues *issues)
{
    if (!folded.contains(key.toLower()))
        return fallback;
    const QString raw = folded.value(key.toLower()).trimmed();
    bool ok = false;
    const qint64 v = raw.toLongLong(&ok);
    if (!ok) {
        issues->add(key, QStringLiteral("应为整数,实际 \"%1\"").arg(raw));
        return fallback;
    }
    if (v < minV || v > maxV) {
        issues->add(key, QStringLiteral("应在 [%1, %2] 内,实际 %3").arg(minV).arg(maxV).arg(v));
        return fallback;
    }
    return v;
}

// app.ini 全部合法键(docs/15 §4);键大小写契约在装载器内折叠实现,不依赖后端
QStringList knownIniKeys()
{
    return {
        QStringLiteral("app/schema_version"),
        QStringLiteral("connection/connect_timeout_ms"),
        QStringLiteral("connection/heartbeat_interval_ms"),
        QStringLiteral("connection/offline_timeout_ms"),
        QStringLiteral("connection/health_check_ms"),
        QStringLiteral("connection/stale_timeout_ms"),
        QStringLiteral("connection/command_timeout_ms"),
        QStringLiteral("connection/reconnect_max_ms"),
        QStringLiteral("protocol/assembly_timeout_ms"),
        QStringLiteral("protocol/max_buffer_bytes"),
        QStringLiteral("protocol/max_tx_bytes"),
        QStringLiteral("ui/refresh_interval_ms"),
        QStringLiteral("ui/curve_points"),
        QStringLiteral("database/path"),
        QStringLiteral("database/batch_samples"),
        QStringLiteral("database/flush_interval_ms"),
        QStringLiteral("database/queue_samples"),
        QStringLiteral("database/event_queue_size"),
        QStringLiteral("database/busy_timeout_ms"),
        QStringLiteral("database/shutdown_flush_ms"),
        QStringLiteral("logging/level"),
        QStringLiteral("logging/raw_frames"),
        QStringLiteral("logging/max_file_bytes"),
        QStringLiteral("logging/max_files"),
        QStringLiteral("control/enabled"),
        QStringLiteral("control/port"),
        QStringLiteral("control/token"),
    };
}

// 控制接口令牌:16–128 位 [A-Za-z0-9_-];字符集收窄到 INI 与 JSON 都无需转义的范围
bool validControlToken(const QString &token)
{
    if (token.size() < 16 || token.size() > 128)
        return false;
    for (const QChar c : token) {
        const ushort u = c.unicode();
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z')
                        || (u >= '0' && u <= '9') || u == '_' || u == '-';
        if (!ok)
            return false;
    }
    return true;
}

std::optional<dms::common::LogLevel> parseLogLevel(const QString &s)
{
    if (s == QStringLiteral("DEBUG")) return dms::common::LogLevel::Debug;
    if (s == QStringLiteral("INFO"))  return dms::common::LogLevel::Info;
    if (s == QStringLiteral("WARN"))  return dms::common::LogLevel::Warn;
    if (s == QStringLiteral("ERROR")) return dms::common::LogLevel::Error;
    return std::nullopt;
}

// database path 只允许运行根下的相对路径(docs/15 §4)
void validateDbPath(const QString &path, Issues *issues)
{
    if (path.isEmpty() || QDir::isAbsolutePath(path)) {
        issues->add(QStringLiteral("database/path"), QStringLiteral("必须是相对路径"));
        return;
    }
    const QStringList parts = path.split('/', Qt::KeepEmptyParts);
    if (parts.contains(QStringLiteral("..")) || path.contains('\\'))
        issues->add(QStringLiteral("database/path"),
                    QStringLiteral("不允许包含 .. 或反斜杠:%1").arg(path));
}

void parseAppIni(const QString &iniPath, AppConfig *app, Issues *issues)
{
    // 单字段问题先记在本地:跨字段约束只在 INI 自身字段全部合法时执行,
    // 否则拿坏值/回退值做交叉检查只会产生二次噪音
    Issues local;
    QSettings ini(iniPath, QSettings::IniFormat);

    // 键折叠自己做:QSettings INI 后端的匹配语义随 Qt 版本漂移(6.8.3 代为
    // 大小写折叠,6.4.2 按文件原样匹配)。契约要的是"键不区分大小写",
    // 白名单校验与取值必须同源——都走这张折叠表,行为与 Qt 版本/平台无关
    QHash<QString, QString> folded;
    for (const QString &key : ini.allKeys())
        folded.insert(key.toLower(), ini.value(key).toString());

    QSet<QString> knownSet;
    for (const QString &k : knownIniKeys())
        knownSet.insert(k.toLower());
    for (const QString &key : ini.allKeys()) {
        if (!knownSet.contains(key.toLower()))
            local.add(key, QStringLiteral("未知配置键"));
    }

    // [app]
    if (!folded.contains(QStringLiteral("app/schema_version"))) {
        local.add(QStringLiteral("app/schema_version"), QStringLiteral("缺失必填键"));
    } else {
        const QString raw = folded.value(QStringLiteral("app/schema_version")).trimmed();
        bool ok = false;
        const qint64 schemaVersion = raw.toLongLong(&ok);
        if (!ok || schemaVersion != 1)
            local.add(QStringLiteral("app/schema_version"),
                      QStringLiteral("必须为 1,实际 \"%1\"").arg(raw));
    }

    // [connection] / [protocol] → SessionConfig + TcpTransportConfig
    app->transport.connectTimeoutMs = int(iniInt(
        folded, QStringLiteral("connection/connect_timeout_ms"), 100, 3000,
        app->transport.connectTimeoutMs, &local));
    app->heartbeatIntervalMs = int(iniInt(
        folded, QStringLiteral("connection/heartbeat_interval_ms"), 100, 1000,
        app->heartbeatIntervalMs, &local));
    app->session.offlineTimeoutMs = int(iniInt(
        folded, QStringLiteral("connection/offline_timeout_ms"), 300, 4500,
        app->session.offlineTimeoutMs, &local));
    app->session.pollIntervalMs = int(iniInt(
        folded, QStringLiteral("connection/health_check_ms"), 10, 100,
        app->session.pollIntervalMs, &local));
    app->session.metricTimeoutMs = int(iniInt(
        folded, QStringLiteral("connection/stale_timeout_ms"), 1000, 4500,
        app->session.metricTimeoutMs, &local));
    app->session.commandAckTimeoutMs = int(iniInt(
        folded, QStringLiteral("connection/command_timeout_ms"), 100, 2000,
        app->session.commandAckTimeoutMs, &local));
    app->session.reconnectMaxMs = int(iniInt(
        folded, QStringLiteral("connection/reconnect_max_ms"), 1000, 10000,
        app->session.reconnectMaxMs, &local));
    app->session.frameAssemblyTimeoutMs = int(iniInt(
        folded, QStringLiteral("protocol/assembly_timeout_ms"), 100, 2000,
        app->session.frameAssemblyTimeoutMs, &local));
    app->session.decoderMaxBufferBytes = int(iniInt(
        folded, QStringLiteral("protocol/max_buffer_bytes"), 4118, 1048576,
        app->session.decoderMaxBufferBytes, &local));
    app->transport.maxTxBytes = int(iniInt(
        folded, QStringLiteral("protocol/max_tx_bytes"), 4118, 1048576,
        app->transport.maxTxBytes, &local));

    // [ui]
    app->refreshIntervalMs = int(iniInt(
        folded, QStringLiteral("ui/refresh_interval_ms"), 100, 200,
        app->refreshIntervalMs, &local));
    app->curvePoints = int(iniInt(
        folded, QStringLiteral("ui/curve_points"), 10, 6000, app->curvePoints, &local));

    // [database](S5 消费,现在只校验与存储)
    if (folded.contains(QStringLiteral("database/path"))) {
        const QString raw = folded.value(QStringLiteral("database/path"));
        app->db.path = raw;
        validateDbPath(raw, &local);
    }
    app->db.batchSamples = int(iniInt(
        folded, QStringLiteral("database/batch_samples"), 1, 5000, app->db.batchSamples, &local));
    app->db.flushIntervalMs = int(iniInt(
        folded, QStringLiteral("database/flush_interval_ms"), 100, 5000,
        app->db.flushIntervalMs, &local));
    app->db.queueSamples = int(iniInt(
        folded, QStringLiteral("database/queue_samples"), 1, 500000,
        app->db.queueSamples, &local));
    app->db.eventQueueSize = int(iniInt(
        folded, QStringLiteral("database/event_queue_size"), 10, 10000,
        app->db.eventQueueSize, &local));
    app->db.busyTimeoutMs = int(iniInt(
        folded, QStringLiteral("database/busy_timeout_ms"), 100, 1000,
        app->db.busyTimeoutMs, &local));
    app->db.shutdownFlushMs = int(iniInt(
        folded, QStringLiteral("database/shutdown_flush_ms"), 1000, 10000,
        app->db.shutdownFlushMs, &local));

    // [logging]
    if (folded.contains(QStringLiteral("logging/level"))) {
        const QString raw = folded.value(QStringLiteral("logging/level")).trimmed();
        const auto level = parseLogLevel(raw);
        if (level)
            app->logging.level = *level;
        else
            local.add(QStringLiteral("logging/level"),
                      QStringLiteral("应为 DEBUG/INFO/WARN/ERROR,实际 \"%1\"").arg(raw));
    }
    if (folded.contains(QStringLiteral("logging/raw_frames"))) {
        const QString raw = folded.value(QStringLiteral("logging/raw_frames")).trimmed();
        if (raw == QStringLiteral("true"))
            app->logging.rawFrames = true;
        else if (raw == QStringLiteral("false"))
            app->logging.rawFrames = false;
        else
            local.add(QStringLiteral("logging/raw_frames"),
                      QStringLiteral("应为 true/false,实际 \"%1\"").arg(raw));
    }
    app->logging.maxFileBytes = iniInt(
        folded, QStringLiteral("logging/max_file_bytes"), 1024 * 1024, 100 * 1024 * 1024,
        app->logging.maxFileBytes, &local);
    app->logging.maxFiles = int(iniInt(
        folded, QStringLiteral("logging/max_files"), 1, 20, app->logging.maxFiles, &local));

    // [control](docs/17):端口限非特权段;令牌只在启用时强制,模板可留空保持关闭
    if (folded.contains(QStringLiteral("control/enabled"))) {
        const QString raw = folded.value(QStringLiteral("control/enabled")).trimmed();
        if (raw == QStringLiteral("true"))
            app->control.enabled = true;
        else if (raw == QStringLiteral("false"))
            app->control.enabled = false;
        else
            local.add(QStringLiteral("control/enabled"),
                      QStringLiteral("应为 true/false,实际 \"%1\"").arg(raw));
    }
    app->control.port = int(iniInt(
        folded, QStringLiteral("control/port"), 1024, 65535, app->control.port, &local));
    app->control.token = folded.value(QStringLiteral("control/token")).trimmed();
    if (app->control.enabled && !validControlToken(app->control.token))
        local.add(QStringLiteral("control/token"),
                  QStringLiteral("启用控制接口时必须配置 16–128 位令牌,只能含字母、数字、_ 和 -"));

    if (local.empty()) {
        const int hb = app->heartbeatIntervalMs;
        if (app->session.offlineTimeoutMs < 3 * hb)
            local.add(QStringLiteral("connection/offline_timeout_ms"),
                      QStringLiteral("应不小于 3×heartbeat_interval_ms(%1)").arg(3 * hb));
        if (app->session.offlineTimeoutMs + app->session.pollIntervalMs > 4600)
            local.add(QStringLiteral("connection/health_check_ms"),
                      QStringLiteral("offline_timeout_ms+health_check_ms 应不超过 4600"));
        if (app->session.metricTimeoutMs > app->session.offlineTimeoutMs)
            local.add(QStringLiteral("connection/stale_timeout_ms"),
                      QStringLiteral("应不大于 offline_timeout_ms"));
        if (app->db.queueSamples < app->db.batchSamples)
            local.add(QStringLiteral("database/queue_samples"),
                      QStringLiteral("应不小于 batch_samples(%1)").arg(app->db.batchSamples));
    }

    for (const ConfigIssue &issue : local.list())
        issues->add(issue.path, issue.message);
}

// 首启初始化:任一配置缺失时从模板目录补齐,已存在的不覆盖(docs/15 §1)
bool copyFromTemplate(const QString &templateDir, const QString &configDir, Issues *issues)
{
    bool copied = false;
    for (const char *name : {"devices.json", "app.ini"}) {
        const QString target = configDir + QLatin1Char('/') + QLatin1String(name);
        if (QFile::exists(target))
            continue;
        const QString source = templateDir + QLatin1Char('/') + QLatin1String(name);
        if (!QFile::exists(source)) {
            issues->add(QStringLiteral("config/") + QLatin1String(name),
                        QStringLiteral("运行目录与模板均缺少该文件"));
            continue;
        }
        if (!QFile::copy(source, target)) {
            issues->add(QStringLiteral("config/") + QLatin1String(name),
                        QStringLiteral("从模板复制失败"));
        } else {
            copied = true;
        }
    }
    return copied;
}

QByteArray readFileOrIssue(const QString &path, const QString &displayPath, Issues *issues)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        issues->add(displayPath, QStringLiteral("无法读取:%1").arg(file.errorString()));
        return {};
    }
    return file.readAll();
}

} // namespace

LoadedConfig loadConfiguration(const QString &runRoot, const QString &templateDir)
{
    LoadedConfig result;
    Issues issues;

    const QString configDir = runRoot + QStringLiteral("/config");
    const QString devicesPath = configDir + QStringLiteral("/devices.json");
    const QString iniPath = configDir + QStringLiteral("/app.ini");

    if (!QFile::exists(devicesPath) || !QFile::exists(iniPath)) {
        QDir().mkpath(configDir);
        result.firstRunInitialized = copyFromTemplate(templateDir, configDir, &issues);
    }

    if (QFile::exists(devicesPath)) {
        parseDevicesJson(readFileOrIssue(devicesPath, QStringLiteral("devices.json"), &issues),
                         &result.devices, &issues);
    }

    if (QFile::exists(iniPath)) {
        parseAppIni(iniPath, &result.app, &issues);
    }

    result.ok = issues.empty();
    result.issues = issues.list();
    return result;
}

} // namespace dms::app
