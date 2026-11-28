#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpSocket>
#include <QtEndian>
#include <QtTest>

#include <memory>
#include <tuple>

#include "control/ControlServer.h"

// 本机控制接口测试(docs/17):鉴权、输入校验、命令受理/终态关联、告警确认、
// 资源上限。FakeBackend 替代 DeviceManager/AlarmEngine,与 IO 线程装配同构:
// 同线程直连,受理/拒绝/确认事件在请求信号的调用栈内同步回流
using dms::control::ControlServer;
using dms::domain::AlarmEvent;
using dms::domain::CommandOutcome;
using dms::domain::CommandState;
using dms::protocol::CommandParam;

namespace {

const QString kToken = QStringLiteral("unit-test-token-0123456789");

class FakeBackend : public QObject
{
    Q_OBJECT

public:
    bool acceptCommands = true;
    bool ackHits = true;
    quint32 nextSeq = 7;
    QList<std::tuple<QString, quint16, QList<CommandParam>>> commands;
    QList<std::tuple<QString, QString, quint16>> acks;

    // 模拟会话终态(ACK/超时/取消)异步到达
    void finish(const QString &deviceId, quint32 seq, quint16 commandId, CommandState state,
                quint16 ackStatus = 0)
    {
        CommandOutcome outcome;
        outcome.seq = seq;
        outcome.commandId = commandId;
        outcome.state = state;
        outcome.ackStatus = ackStatus;
        emit commandFinished(deviceId, outcome);
    }

public slots:
    void sendCommand(QString deviceId, quint16 commandId, QList<CommandParam> params)
    {
        commands.append({deviceId, commandId, params});
        if (!acceptCommands) {
            emit commandRejected(deviceId, commandId, QStringLiteral("会话不受理"));
            return;
        }
        emit commandSent(deviceId, nextSeq, commandId);
    }

    void acknowledge(QString deviceId, QString code, quint16 metricId)
    {
        acks.append({deviceId, code, metricId});
        if (!ackHits)
            return; // 引擎对无记录/已确认静默
        AlarmEvent event;
        event.kind = AlarmEvent::Kind::Acknowledged;
        event.deviceId = deviceId;
        event.code = code;
        event.metricId = metricId;
        emit alarmEvent(event);
    }

signals:
    void commandSent(QString deviceId, quint32 seq, quint16 commandId);
    void commandFinished(QString deviceId, dms::domain::CommandOutcome outcome);
    void commandRejected(QString deviceId, quint16 commandId, QString reason);
    void alarmEvent(dms::domain::AlarmEvent event);
};

// 服务端与客户端同线程:等待期间必须处理事件,不能用 waitForReadyRead 阻塞
QJsonObject readResponse(QTcpSocket &socket, int timeoutMs = 2000)
{
    QElapsedTimer timer;
    timer.start();
    while (!socket.canReadLine() && timer.elapsed() < timeoutMs)
        QTest::qWait(5);
    if (!socket.canReadLine())
        return {};
    return QJsonDocument::fromJson(socket.readLine()).object();
}

void writeLine(QTcpSocket &socket, const QByteArray &line)
{
    socket.write(line + '\n');
    socket.flush();
}

void writeRequest(QTcpSocket &socket, QJsonObject request, bool withToken = true)
{
    if (withToken && !request.contains(QStringLiteral("token")))
        request.insert(QStringLiteral("token"), kToken);
    writeLine(socket, QJsonDocument(request).toJson(QJsonDocument::Compact));
}

QJsonObject roundTrip(QTcpSocket &socket, const QJsonObject &request, bool withToken = true)
{
    writeRequest(socket, request, withToken);
    return readResponse(socket);
}

QString errorOf(const QJsonObject &response)
{
    return response.value(QStringLiteral("error")).toString();
}

QJsonObject commandRequest(const QString &device, const QString &command, int id = 1)
{
    return {{QStringLiteral("id"), id},
            {QStringLiteral("op"), QStringLiteral("command")},
            {QStringLiteral("device"), device},
            {QStringLiteral("command"), command}};
}

} // namespace

class TestControlServer : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void listensOnLoopbackOnly();
    void pingRequiresToken();
    void rejectsMalformedRequests();
    void commandSucceeded();
    void setParameterEncodesPeriod();
    void setParameterOutOfRangeNotSent();
    void commandRejectedBySession();
    void commandNotSucceededReported();
    void busyWhileCommandPending();
    void resultTimeoutReleasesDevice();
    void ignoresOtherSources();
    void ackAlarmMatchedAndNotFound();
    void ackAlarmValidatesInput();
    void oversizedLineDisconnects();
    void clientLimitEnforced();

private:
    std::unique_ptr<FakeBackend> backend_;
    std::unique_ptr<ControlServer> server_;
    std::unique_ptr<QTcpSocket> client_;
};

void TestControlServer::init()
{
    ControlServer::Settings settings;
    settings.port = 0; // 系统分配,避免与本机已运行的 DMS 冲突
    settings.token = kToken;
    settings.resultTimeoutMs = 300;
    settings.maxLineBytes = 512;
    settings.maxClients = 2;

    backend_ = std::make_unique<FakeBackend>();
    server_ = std::make_unique<ControlServer>(settings);
    connect(server_.get(), &ControlServer::sendCommandRequested, backend_.get(),
            &FakeBackend::sendCommand);
    connect(server_.get(), &ControlServer::alarmAckRequested, backend_.get(),
            &FakeBackend::acknowledge);
    connect(backend_.get(), &FakeBackend::commandSent, server_.get(),
            &ControlServer::onCommandSent);
    connect(backend_.get(), &FakeBackend::commandFinished, server_.get(),
            &ControlServer::onCommandFinished);
    connect(backend_.get(), &FakeBackend::commandRejected, server_.get(),
            &ControlServer::onCommandRejected);
    connect(backend_.get(), &FakeBackend::alarmEvent, server_.get(),
            &ControlServer::onAlarmEvent);
    QVERIFY(server_->start());

    client_ = std::make_unique<QTcpSocket>();
    client_->connectToHost(QHostAddress::LocalHost, server_->serverPort());
    QTRY_COMPARE(client_->state(), QAbstractSocket::ConnectedState);
}

void TestControlServer::cleanup()
{
    client_.reset();
    server_.reset();
    backend_.reset();
}

void TestControlServer::listensOnLoopbackOnly()
{
    QCOMPARE(server_->serverAddress(), QHostAddress(QHostAddress::LocalHost));
    QVERIFY(server_->serverPort() != 0);
}

void TestControlServer::pingRequiresToken()
{
    const QJsonObject ping{{QStringLiteral("id"), 42}, {QStringLiteral("op"), QStringLiteral("ping")}};

    QJsonObject r = roundTrip(*client_, ping, false);
    QCOMPARE(errorOf(r), QStringLiteral("unauthorized"));
    QCOMPARE(r.value(QStringLiteral("id")).toInt(), 42);

    QJsonObject wrong = ping;
    wrong.insert(QStringLiteral("token"), QStringLiteral("unit-test-token-0123456780"));
    r = roundTrip(*client_, wrong, false);
    QCOMPARE(errorOf(r), QStringLiteral("unauthorized"));

    r = roundTrip(*client_, ping);
    QVERIFY(r.value(QStringLiteral("ok")).toBool());
    QCOMPARE(r.value(QStringLiteral("api_version")).toInt(), 1);
    QCOMPARE(r.value(QStringLiteral("id")).toInt(), 42);
}

void TestControlServer::rejectsMalformedRequests()
{
    writeLine(*client_, "not json");
    QCOMPARE(errorOf(readResponse(*client_)), QStringLiteral("bad_request"));
    writeLine(*client_, "[1,2,3]");
    QCOMPARE(errorOf(readResponse(*client_)), QStringLiteral("bad_request"));

    QJsonObject r = roundTrip(*client_, {{QStringLiteral("op"), QStringLiteral("format_disk")}});
    QCOMPARE(errorOf(r), QStringLiteral("unknown_op"));

    r = roundTrip(*client_, commandRequest(QStringLiteral("d1"), QStringLiteral("Explode")));
    QCOMPARE(errorOf(r), QStringLiteral("bad_request"));
    r = roundTrip(*client_, commandRequest(QStringLiteral("../d1"), QStringLiteral("Stop")));
    QCOMPARE(errorOf(r), QStringLiteral("bad_request"));

    QVERIFY(backend_->commands.isEmpty()); // 非法请求一律不触达后端
}

void TestControlServer::commandSucceeded()
{
    writeRequest(*client_, commandRequest(QStringLiteral("d1"), QStringLiteral("Stop"), 5));
    QTRY_COMPARE(backend_->commands.size(), 1);
    QCOMPARE(std::get<0>(backend_->commands[0]), QStringLiteral("d1"));
    QCOMPARE(std::get<1>(backend_->commands[0]), dms::protocol::CommandId::Stop);
    QVERIFY(std::get<2>(backend_->commands[0]).isEmpty());

    QTest::qWait(30);
    QVERIFY(!client_->canReadLine()); // 受理后等终态,不提前回复

    backend_->finish(QStringLiteral("d1"), 7, dms::protocol::CommandId::Stop,
                     CommandState::Succeeded, 0);
    const QJsonObject r = readResponse(*client_);
    QVERIFY(r.value(QStringLiteral("ok")).toBool());
    QCOMPARE(r.value(QStringLiteral("result")).toString(), QStringLiteral("Succeeded"));
    QCOMPARE(r.value(QStringLiteral("ack_status")).toInt(), 0);
    QCOMPARE(r.value(QStringLiteral("id")).toInt(), 5);
}

void TestControlServer::setParameterEncodesPeriod()
{
    QJsonObject req = commandRequest(QStringLiteral("d2"), QStringLiteral("SetParameter"));
    req.insert(QStringLiteral("sample_period_ms"), 500);
    writeRequest(*client_, req);
    QTRY_COMPARE(backend_->commands.size(), 1);

    const QList<CommandParam> params = std::get<2>(backend_->commands[0]);
    QCOMPARE(params.size(), 1);
    QCOMPARE(params[0].id, quint16(1));
    QCOMPARE(params[0].valueType, dms::protocol::kValueTypeUint32);
    QCOMPARE(params[0].value.size(), 4);
    QCOMPARE(qFromBigEndian<quint32>(params[0].value.constData()), quint32(500));
}

void TestControlServer::setParameterOutOfRangeNotSent()
{
    for (const QJsonValue bad : {QJsonValue(99), QJsonValue(1001), QJsonValue(250.5),
                                 QJsonValue(QStringLiteral("500")), QJsonValue()}) {
        QJsonObject req = commandRequest(QStringLiteral("d2"), QStringLiteral("SetParameter"));
        if (!bad.isNull())
            req.insert(QStringLiteral("sample_period_ms"), bad);
        QCOMPARE(errorOf(roundTrip(*client_, req)), QStringLiteral("bad_request"));
    }
    QVERIFY(backend_->commands.isEmpty());
}

void TestControlServer::commandRejectedBySession()
{
    backend_->acceptCommands = false;
    const QJsonObject r = roundTrip(*client_, commandRequest(QStringLiteral("d1"), QStringLiteral("Start")));
    QCOMPARE(errorOf(r), QStringLiteral("not_accepted"));
    QCOMPARE(r.value(QStringLiteral("message")).toString(), QStringLiteral("会话不受理"));

    backend_->acceptCommands = true; // 拒绝后立即释放该设备
    writeRequest(*client_, commandRequest(QStringLiteral("d1"), QStringLiteral("Start")));
    QTRY_COMPARE(backend_->commands.size(), 2);
}

void TestControlServer::commandNotSucceededReported()
{
    writeRequest(*client_, commandRequest(QStringLiteral("d1"), QStringLiteral("Reset")));
    QTRY_COMPARE(backend_->commands.size(), 1);
    backend_->finish(QStringLiteral("d1"), 7, dms::protocol::CommandId::Reset,
                     CommandState::Rejected, 2);
    const QJsonObject r = readResponse(*client_);
    QVERIFY(!r.value(QStringLiteral("ok")).toBool());
    QCOMPARE(r.value(QStringLiteral("result")).toString(), QStringLiteral("Rejected"));
    QCOMPARE(r.value(QStringLiteral("ack_status")).toInt(), 2);
    QCOMPARE(errorOf(r), QStringLiteral("command_not_succeeded"));
}

void TestControlServer::busyWhileCommandPending()
{
    writeRequest(*client_, commandRequest(QStringLiteral("d1"), QStringLiteral("Stop"), 1));
    QTRY_COMPARE(backend_->commands.size(), 1);

    const QJsonObject busy = roundTrip(*client_, commandRequest(QStringLiteral("d1"), QStringLiteral("Start"), 2));
    QCOMPARE(errorOf(busy), QStringLiteral("busy"));
    QCOMPARE(busy.value(QStringLiteral("id")).toInt(), 2);
    QCOMPARE(backend_->commands.size(), 1);

    // 其他设备不受影响
    writeRequest(*client_, commandRequest(QStringLiteral("d2"), QStringLiteral("Stop"), 3));
    QTRY_COMPARE(backend_->commands.size(), 2);
}

void TestControlServer::resultTimeoutReleasesDevice()
{
    writeRequest(*client_, commandRequest(QStringLiteral("d1"), QStringLiteral("Stop")));
    const QJsonObject r = readResponse(*client_, 2000); // 300ms 兜底超时
    QCOMPARE(errorOf(r), QStringLiteral("result_timeout"));

    // 超时后迟到的终态不再回复,也不影响新请求
    backend_->finish(QStringLiteral("d1"), 7, dms::protocol::CommandId::Stop, CommandState::Succeeded);
    QTest::qWait(30);
    QVERIFY(!client_->canReadLine());
    writeRequest(*client_, commandRequest(QStringLiteral("d1"), QStringLiteral("Start")));
    QTRY_COMPARE(backend_->commands.size(), 2);
}

void TestControlServer::ignoresOtherSources()
{
    // GUI 等其他来源的受理/终态不在本类调用栈内,不能被误认成接口请求的结果
    emit backend_->commandSent(QStringLiteral("d1"), 99, dms::protocol::CommandId::Reset);
    backend_->finish(QStringLiteral("d1"), 99, dms::protocol::CommandId::Reset, CommandState::Succeeded);

    writeRequest(*client_, commandRequest(QStringLiteral("d1"), QStringLiteral("Stop")));
    QTRY_COMPARE(backend_->commands.size(), 1);
    backend_->finish(QStringLiteral("d1"), 99, dms::protocol::CommandId::Stop, CommandState::Succeeded);
    QTest::qWait(30);
    QVERIFY(!client_->canReadLine()); // seq 不符:不是本请求的终态

    backend_->finish(QStringLiteral("d1"), 7, dms::protocol::CommandId::Stop, CommandState::Succeeded);
    QVERIFY(readResponse(*client_).value(QStringLiteral("ok")).toBool());
}

void TestControlServer::ackAlarmMatchedAndNotFound()
{
    const QJsonObject ack{{QStringLiteral("op"), QStringLiteral("ack_alarm")},
                          {QStringLiteral("device"), QStringLiteral("d3")},
                          {QStringLiteral("code"), QStringLiteral("THRESHOLD_HIGH")},
                          {QStringLiteral("metric_id"), 1}};
    QVERIFY(roundTrip(*client_, ack).value(QStringLiteral("ok")).toBool());
    QCOMPARE(backend_->acks.size(), 1);
    QCOMPARE(std::get<1>(backend_->acks[0]), QStringLiteral("THRESHOLD_HIGH"));
    QCOMPARE(std::get<2>(backend_->acks[0]), quint16(1));

    backend_->ackHits = false;
    QCOMPARE(errorOf(roundTrip(*client_, ack)), QStringLiteral("not_found"));
}

void TestControlServer::ackAlarmValidatesInput()
{
    QJsonObject ack{{QStringLiteral("op"), QStringLiteral("ack_alarm")},
                    {QStringLiteral("device"), QStringLiteral("d3")},
                    {QStringLiteral("code"), QStringLiteral("SELF_DESTRUCT")},
                    {QStringLiteral("metric_id"), 1}};
    QCOMPARE(errorOf(roundTrip(*client_, ack)), QStringLiteral("bad_request"));
    ack.insert(QStringLiteral("code"), QStringLiteral("COMM_LOST"));
    ack.insert(QStringLiteral("metric_id"), 9);
    QCOMPARE(errorOf(roundTrip(*client_, ack)), QStringLiteral("bad_request"));
    QVERIFY(backend_->acks.isEmpty());
}

void TestControlServer::oversizedLineDisconnects()
{
    client_->write(QByteArray(600, 'x')); // 超过 512 字节且无换行
    client_->flush();
    const QJsonObject r = readResponse(*client_);
    QCOMPARE(errorOf(r), QStringLiteral("too_long"));
    QTRY_COMPARE(client_->state(), QAbstractSocket::UnconnectedState);
}

void TestControlServer::clientLimitEnforced()
{
    QTcpSocket second;
    second.connectToHost(QHostAddress::LocalHost, server_->serverPort());
    QTRY_COMPARE(second.state(), QAbstractSocket::ConnectedState);
    QVERIFY(roundTrip(second, {{QStringLiteral("op"), QStringLiteral("ping")}})
                .value(QStringLiteral("ok")).toBool());

    QTcpSocket third; // maxClients=2:第三个连接收到错误后被断开
    third.connectToHost(QHostAddress::LocalHost, server_->serverPort());
    QCOMPARE(errorOf(readResponse(third)), QStringLiteral("too_many_clients"));
    QTRY_COMPARE(third.state(), QAbstractSocket::UnconnectedState);
}

QTEST_MAIN(TestControlServer)
#include "tst_controlserver.moc"
