#include "ControlServer.h"

#include <QJsonDocument>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QtEndian>

#include <cmath>

#include "common/Logging.h"

namespace dms::control {

namespace {

constexpr int kApiVersion = 1;

QJsonObject errorResponse(const QString &error, const QString &message)
{
    return {{QStringLiteral("ok"), false},
            {QStringLiteral("error"), error},
            {QStringLiteral("message"), message}};
}

// 定长比较:令牌是本接口唯一的鉴权手段,避免按首个差异字节提前返回的时序差
bool tokenMatches(const QString &given, const QString &expected)
{
    const QByteArray a = given.toUtf8();
    const QByteArray b = expected.toUtf8();
    if (b.isEmpty() || a.size() != b.size())
        return false;
    unsigned char diff = 0;
    for (int i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return diff == 0;
}

// 与 devices.json id 规则一致(docs/15 §3):1–64 个 ASCII 字母/数字/_/-
bool validDeviceId(const QString &id)
{
    if (id.isEmpty() || id.size() > 64)
        return false;
    for (const QChar c : id) {
        const ushort u = c.unicode();
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z')
                        || (u >= '0' && u <= '9') || u == '_' || u == '-';
        if (!ok)
            return false;
    }
    return true;
}

bool parseCommandName(const QString &name, quint16 *commandId)
{
    static const QPair<const char *, quint16> kCommands[] = {
        {"Start", dms::protocol::CommandId::Start},
        {"Stop", dms::protocol::CommandId::Stop},
        {"Reset", dms::protocol::CommandId::Reset},
        {"SetParameter", dms::protocol::CommandId::SetParameter},
    };
    for (const auto &c : kCommands) {
        if (name.compare(QLatin1String(c.first), Qt::CaseInsensitive) == 0) {
            *commandId = c.second;
            return true;
        }
    }
    return false;
}

bool knownAlarmCode(const QString &code)
{
    using namespace dms::domain::AlarmCode;
    for (const char *known : {ThresholdHigh, ThresholdLow, DataStale, ProtocolCrc, CommLost}) {
        if (code == QLatin1String(known))
            return true;
    }
    return false;
}

// JSON 数字必须是整数且落在 [minV,maxV];1.5、"500"、缺失都拒绝
bool integralInRange(const QJsonValue &v, int minV, int maxV, int *out)
{
    if (!v.isDouble())
        return false;
    const double d = v.toDouble();
    if (d != std::floor(d) || d < minV || d > maxV)
        return false;
    *out = int(d);
    return true;
}

} // namespace

ControlServer::ControlServer(Settings settings, QObject *parent)
    : QObject(parent)
    , settings_(std::move(settings))
{
}

QHostAddress ControlServer::serverAddress() const
{
    return server_ ? server_->serverAddress() : QHostAddress();
}

quint16 ControlServer::serverPort() const
{
    return server_ ? server_->serverPort() : 0;
}

bool ControlServer::start()
{
    if (server_)
        return server_->isListening();
    server_ = new QTcpServer(this);
    connect(server_, &QTcpServer::newConnection, this, &ControlServer::onNewConnection);
    // 只绑回环:控制面不暴露到局域网,远端只能经本机代理(如 MCP 桥)间接访问
    if (!server_->listen(QHostAddress::LocalHost, settings_.port)) {
        dms::logMessage(dms::LogLevel::Error, dms::LogCategory::App, {},
                        QStringLiteral("控制接口监听 127.0.0.1:%1 失败:%2")
                            .arg(settings_.port)
                            .arg(server_->errorString()));
        return false;
    }
    dms::logMessage(dms::LogLevel::Info, dms::LogCategory::App, {},
                    QStringLiteral("控制接口已监听 127.0.0.1:%1").arg(server_->serverPort()));
    return true;
}

void ControlServer::onNewConnection()
{
    while (QTcpSocket *client = server_->nextPendingConnection()) {
        // 先挂 deleteLater 再断开:disconnectFromHost 可能同步发出 disconnected
        if (clientCount_ >= settings_.maxClients) {
            connect(client, &QTcpSocket::disconnected, client, &QObject::deleteLater);
            send(client, QJsonValue(),
                 errorResponse(QStringLiteral("too_many_clients"),
                               QStringLiteral("连接数已达上限 %1").arg(settings_.maxClients)));
            client->disconnectFromHost();
            continue;
        }
        ++clientCount_;
        connect(client, &QTcpSocket::disconnected, this, [this, client] {
            --clientCount_;
            client->deleteLater();
        });
        connect(client, &QTcpSocket::readyRead, this, [this, client] { readLines(client); });
    }
}

void ControlServer::readLines(QTcpSocket *client)
{
    // 先长度后解析(同协议层纪律):单行超限直接断开,不为恶意长行无限缓存
    while (client->canReadLine()) {
        const QByteArray line = client->readLine(qint64(settings_.maxLineBytes) + 1);
        if (!line.endsWith('\n')) {
            rejectLine(client, QStringLiteral("too_long"),
                       QStringLiteral("单行请求超过 %1 字节").arg(settings_.maxLineBytes));
            return;
        }
        const QByteArray trimmed = line.trimmed();
        if (!trimmed.isEmpty())
            handleRequest(client, trimmed);
        if (client->state() != QAbstractSocket::ConnectedState)
            return;
    }
    if (client->bytesAvailable() > settings_.maxLineBytes)
        rejectLine(client, QStringLiteral("too_long"),
                   QStringLiteral("单行请求超过 %1 字节").arg(settings_.maxLineBytes));
}

void ControlServer::rejectLine(QTcpSocket *client, const QString &error, const QString &message)
{
    dms::logMessage(dms::LogLevel::Warn, dms::LogCategory::App, {},
                    QStringLiteral("控制接口拒绝请求并断开:%1").arg(message));
    send(client, QJsonValue(), errorResponse(error, message));
    client->disconnectFromHost();
}

void ControlServer::handleRequest(QTcpSocket *client, const QByteArray &line)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        send(client, QJsonValue(),
             errorResponse(QStringLiteral("bad_request"),
                           QStringLiteral("请求必须是单行 JSON 对象")));
        return;
    }
    const QJsonObject req = doc.object();
    const QJsonValue id = req.value(QStringLiteral("id"));
    const QString op = req.value(QStringLiteral("op")).toString();

    if (!tokenMatches(req.value(QStringLiteral("token")).toString(), settings_.token)) {
        dms::logMessage(dms::LogLevel::Warn, dms::LogCategory::App, {},
                        QStringLiteral("控制接口令牌无效,op=%1").arg(op));
        send(client, id, errorResponse(QStringLiteral("unauthorized"), QStringLiteral("令牌无效")));
        return;
    }

    if (op == QLatin1String("ping")) {
        send(client, id, {{QStringLiteral("ok"), true},
                          {QStringLiteral("api_version"), kApiVersion}});
    } else if (op == QLatin1String("command")) {
        handleCommand(client, id, req); // 受理后异步回复,拒绝时同步回复
    } else if (op == QLatin1String("ack_alarm")) {
        send(client, id, handleAck(req));
    } else {
        send(client, id, errorResponse(QStringLiteral("unknown_op"),
                                       QStringLiteral("不支持的操作:%1").arg(op)));
    }
}

void ControlServer::handleCommand(QTcpSocket *client, const QJsonValue &id,
                                  const QJsonObject &req)
{
    const QString deviceId = req.value(QStringLiteral("device")).toString();
    if (!validDeviceId(deviceId)) {
        send(client, id, errorResponse(QStringLiteral("bad_request"), QStringLiteral("device 无效")));
        return;
    }
    quint16 commandId = 0;
    const QString commandName = req.value(QStringLiteral("command")).toString();
    if (!parseCommandName(commandName, &commandId)) {
        send(client, id, errorResponse(QStringLiteral("bad_request"),
                                       QStringLiteral("command 只能是 Start/Stop/Reset/SetParameter")));
        return;
    }
    QList<dms::protocol::CommandParam> params;
    if (commandId == dms::protocol::CommandId::SetParameter) {
        int periodMs = 0;
        // 范围与协议 §4.2 一致:越界在入口拒绝,不发出注定被设备拒绝的帧
        if (!integralInRange(req.value(QStringLiteral("sample_period_ms")), 100, 1000, &periodMs)) {
            send(client, id, errorResponse(QStringLiteral("bad_request"),
                                           QStringLiteral("sample_period_ms 应为 100–1000 的整数")));
            return;
        }
        dms::protocol::CommandParam param; // 编码与 MainWindow::sendSetPeriod 相同
        param.id = 1;
        param.valueType = dms::protocol::kValueTypeUint32;
        param.value = QByteArray(4, Qt::Uninitialized);
        qToBigEndian<quint32>(quint32(periodMs), param.value.data());
        params.append(param);
    }
    if (pending_.contains(deviceId)) {
        send(client, id, errorResponse(QStringLiteral("busy"),
                                       QStringLiteral("该设备上一条经本接口下发的命令尚未结束")));
        return;
    }

    PendingCommand pending;
    pending.client = client;
    pending.requestId = id;
    pending.commandId = commandId;
    pending.timer = new QTimer(this);
    pending.timer->setSingleShot(true);
    connect(pending.timer, &QTimer::timeout, this, [this, deviceId] {
        finishCommand(deviceId, errorResponse(QStringLiteral("result_timeout"),
                                              QStringLiteral("等待命令结果超时,执行结果未知")));
    });
    pending.timer->start(settings_.resultTimeoutMs);
    pending_.insert(deviceId, pending);

    dms::logMessage(dms::LogLevel::Info, dms::LogCategory::App, {deviceId, {}},
                    QStringLiteral("控制接口请求下发 %1").arg(commandName));
    // 直连下 DeviceManager 在本调用栈内回报受理(onCommandSent)或拒绝(onCommandRejected)
    submittingDevice_ = deviceId;
    emit sendCommandRequested(deviceId, commandId, params);
    submittingDevice_.clear();
}

QJsonObject ControlServer::handleAck(const QJsonObject &req)
{
    const QString deviceId = req.value(QStringLiteral("device")).toString();
    const QString code = req.value(QStringLiteral("code")).toString();
    int metricId = 0;
    if (!validDeviceId(deviceId) || !knownAlarmCode(code)
        || !integralInRange(req.value(QStringLiteral("metric_id")), 0, 4, &metricId)) {
        return errorResponse(QStringLiteral("bad_request"),
                             QStringLiteral("需要合法的 device、code 与 metric_id(0–4)"));
    }

    ackProbe_ = AckProbe{deviceId, code, quint16(metricId), false};
    emit alarmAckRequested(deviceId, code, quint16(metricId));
    const bool matched = ackProbe_->matched;
    ackProbe_.reset();

    dms::logMessage(dms::LogLevel::Info, dms::LogCategory::App, {deviceId, {}},
                    QStringLiteral("控制接口确认告警 %1/%2:%3")
                        .arg(code)
                        .arg(metricId)
                        .arg(matched ? QStringLiteral("已确认") : QStringLiteral("未命中")));
    if (!matched) {
        // 引擎对"无记录/已确认"保持幂等静默,这里把静默翻译成明确结果
        return errorResponse(QStringLiteral("not_found"),
                             QStringLiteral("没有可确认的告警(不存在或已确认)"));
    }
    return {{QStringLiteral("ok"), true}};
}

void ControlServer::onCommandSent(QString deviceId, quint32 seq, quint16 commandId)
{
    if (deviceId != submittingDevice_)
        return; // GUI 等其他来源的命令
    auto it = pending_.find(deviceId);
    if (it == pending_.end() || it->seq != 0 || it->commandId != commandId)
        return;
    it->seq = seq;
}

void ControlServer::onCommandRejected(QString deviceId, quint16 commandId, QString reason)
{
    if (deviceId != submittingDevice_)
        return;
    const auto it = pending_.constFind(deviceId);
    if (it == pending_.cend() || it->seq != 0 || it->commandId != commandId)
        return;
    finishCommand(deviceId, errorResponse(QStringLiteral("not_accepted"), reason));
}

void ControlServer::onCommandFinished(QString deviceId, dms::domain::CommandOutcome outcome)
{
    const auto it = pending_.constFind(deviceId);
    // 按 seq+commandId 精确关联,与会话的 ACK 关联同口径(LLD §4)
    if (it == pending_.cend() || it->seq == 0 || it->seq != outcome.seq
        || it->commandId != outcome.commandId)
        return;

    using dms::domain::CommandState;
    const bool succeeded = outcome.state == CommandState::Succeeded;
    QJsonObject response{{QStringLiteral("ok"), succeeded},
                         {QStringLiteral("result"), dms::domain::commandStateName(outcome.state)}};
    if (succeeded || outcome.state == CommandState::Rejected)
        response.insert(QStringLiteral("ack_status"), int(outcome.ackStatus));
    if (!outcome.detail.isEmpty())
        response.insert(QStringLiteral("detail"), outcome.detail);
    if (!succeeded)
        response.insert(QStringLiteral("error"), QStringLiteral("command_not_succeeded"));
    finishCommand(deviceId, response);
}

void ControlServer::onAlarmEvent(dms::domain::AlarmEvent event)
{
    if (!ackProbe_ || event.kind != dms::domain::AlarmEvent::Kind::Acknowledged)
        return;
    if (event.deviceId == ackProbe_->deviceId && event.code == ackProbe_->code
        && event.metricId == ackProbe_->metricId)
        ackProbe_->matched = true;
}

void ControlServer::finishCommand(const QString &deviceId, const QJsonObject &response)
{
    const auto it = pending_.find(deviceId);
    if (it == pending_.end())
        return;
    const PendingCommand pending = it.value();
    pending_.erase(it);
    if (pending.timer) {
        pending.timer->stop();
        pending.timer->deleteLater(); // 可能正处于该定时器的 timeout 回调内
    }

    const bool ok = response.value(QStringLiteral("ok")).toBool();
    const QString outcome = response.value(QStringLiteral("result")).toString(
        response.value(QStringLiteral("error")).toString());
    dms::logMessage(ok ? dms::LogLevel::Info : dms::LogLevel::Warn, dms::LogCategory::App,
                    {deviceId, {}},
                    QStringLiteral("控制接口命令结束:%1").arg(outcome));
    send(pending.client, pending.requestId, response);
}

void ControlServer::send(QTcpSocket *client, const QJsonValue &id, QJsonObject response)
{
    if (!client || client->state() != QAbstractSocket::ConnectedState)
        return;
    response.insert(QStringLiteral("id"), id);
    client->write(QJsonDocument(response).toJson(QJsonDocument::Compact) + '\n');
}

} // namespace dms::control
