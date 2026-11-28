#pragma once

#include <QHash>
#include <QHostAddress>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>

#include <optional>

#include "domain/AlarmEngine.h"    // AlarmEvent
#include "domain/CommandTracker.h" // CommandOutcome
#include "protocol/MessageCodec.h" // CommandParam

class QTcpServer;
class QTcpSocket;
class QTimer;

namespace dms::control {

// 本机控制接口(docs/17):让本机程序(如语音 AI 助手)请求"下发命令 / 确认告警"。
//   - 只监听 127.0.0.1,app.ini [control] 默认关闭,每个请求都校验令牌;
//   - 一行一个 JSON(UTF-8,单行有长度上限),只接受 ping / command / ack_alarm;
//   - 不碰会话:与 MainWindow 一样只发请求信号,命令照常走会话的 ACK/超时与落库,
//     告警确认照常由引擎裁决——外部入口不绕开任何既有校验。
// 线程约定:与 DeviceManager/AlarmEngine 同住 IO 线程(无 parent 构造 → moveToThread →
// started 槽里 start()),请求与结果信号都解析为直连,所以"会话是否受理""确认是否命中"
// 能在本类 emit 的调用栈内同步得知;GUI 经 queued 发起的操作不会落进这个识别窗口
class ControlServer : public QObject
{
    Q_OBJECT

public:
    struct Settings {
        quint16 port = 9700;        // 0 = 由系统分配(测试用)
        QString token;              // Config 层保证 16–128 位 [A-Za-z0-9_-]
        int resultTimeoutMs = 5000; // 兜底:会话 ACK 超时(≤2000ms)之后仍未拿到终态
        int maxLineBytes = 4096;
        int maxClients = 4;
    };

    explicit ControlServer(Settings settings, QObject *parent = nullptr);

    QHostAddress serverAddress() const;
    quint16 serverPort() const;

public slots:
    bool start(); // 所属线程内 listen;失败记日志并返回 false,不影响采集主链路

    // DeviceManager 结果回流(直连)
    void onCommandSent(QString deviceId, quint32 seq, quint16 commandId);
    void onCommandFinished(QString deviceId, dms::domain::CommandOutcome outcome);
    void onCommandRejected(QString deviceId, quint16 commandId, QString reason);
    // AlarmEngine 事件回流(直连)
    void onAlarmEvent(dms::domain::AlarmEvent event);

signals:
    void sendCommandRequested(QString deviceId, quint16 commandId,
                              QList<dms::protocol::CommandParam> params);
    void alarmAckRequested(QString deviceId, QString code, quint16 metricId);

private:
    // 本接口发起、尚未终结的命令;每设备最多一条,与会话"每设备最多一个未决命令"一致
    struct PendingCommand {
        QPointer<QTcpSocket> client; // 客户端可能先断开:结果照常记日志,只是不再回复
        QJsonValue requestId;
        quint16 commandId = 0;
        quint32 seq = 0;             // 0 = 会话尚未受理
        QTimer *timer = nullptr;
    };
    // ack_alarm 在 emit 调用栈内观察引擎是否发出了对应的 Acknowledged 事件
    struct AckProbe {
        QString deviceId;
        QString code;
        quint16 metricId = 0;
        bool matched = false;
    };

    void onNewConnection();
    void readLines(QTcpSocket *client);
    void handleRequest(QTcpSocket *client, const QByteArray &line);
    void handleCommand(QTcpSocket *client, const QJsonValue &id, const QJsonObject &req);
    QJsonObject handleAck(const QJsonObject &req);
    void finishCommand(const QString &deviceId, const QJsonObject &response);
    void rejectLine(QTcpSocket *client, const QString &error, const QString &message);
    static void send(QTcpSocket *client, const QJsonValue &id, QJsonObject response);

    Settings settings_;
    QTcpServer *server_ = nullptr; // start() 时在所属线程创建(socket notifier 线程亲和)
    int clientCount_ = 0;
    QHash<QString, PendingCommand> pending_; // deviceId -> 未决命令
    QString submittingDevice_;               // 非空 = 正处于本类 sendCommandRequested 调用栈内
    std::optional<AckProbe> ackProbe_;
};

} // namespace dms::control
