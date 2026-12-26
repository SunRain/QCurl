#include "QCCurlHandleManager.h"
#include "QCWebSocketTestServer.h"
#include "QCWebSocket_p.h"
#include "QCurlRuntime.h"
#include "private/QCWebSocketReceiveTestHooks_p.h"
#include "qcwebsocket_stalled_peer.h"
#include "test_wait_utils.h"
#include "test_websocket_evidence_utils.h"

#include <QCNetworkSslConfig.h>
#include <QCWebSocket.h>
#include <QCWebSocketReconnectPolicy.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaMethod>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QUrlQuery>
#include <QtTest>

#include <algorithm>
#include <functional>
#include <future>
#include <limits>
#include <memory>

#ifdef Q_OS_UNIX
#include <poll.h>
#include <sys/ioctl.h>
#endif

using namespace QCurl;

class AbortOnClosingChild final : public QObject
{
    Q_OBJECT

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::ChildAdded) {
            auto *socket = qobject_cast<QCWebSocket *>(watched);
            if (socket && socket->state() == QCWebSocket::State::Closing) {
                socket->abort();
            }
        }
        return false;
    }
};

/**
 * @brief QCWebSocket 单元测试
 *
 * 说明：
 * - 默认回显 / ping-pong / close 路径使用 tests/qcurl/websocket-evidence-server.js
 *   （零外部依赖；不再依赖 node_modules/ws）。
 * - frame-level 证据链同样使用 evidence server，显式发送 fragmentation/close 并输出工件。
 * - Fragment Echo 资产仅保留为补充覆盖，不再作为默认 gate 前提。
 * - 所有本地 server 均使用动态端口（0）并通过 READY marker 回传，避免固定端口导致的并发/占用冲突。
 * - WSS/SSL 覆盖同样使用本地 WSS server（自签证书），通过“默认失败 / 配置 CA 后成功”验证证书校验路径。
 */
class TestQCWebSocket : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    // ========================================================================
    // 连接测试
    // ========================================================================

    void testConnect();
    void testRuntimeShutdownRevokesConnectedSocket();
    void testDestructorTeardownIsSilent();
    void testDeleteParentFromPublicSignal_data();
    void testDeleteParentFromPublicSignal();
    void testProtocolErrorSynchronousDeletion_data();
    void testProtocolErrorSynchronousDeletion();
    void testDeleteParentFromPartialPingSuppressesAutomaticPong();
    void testOpenIsNonBlocking();
    void testConnectWss();
    void testReuseSocket();
    void testReuseSocketWithSslConfig();
    void testAutoPongConfigIgnoredWhileConnected();
    void testOptionLimitsRejectInvalidValues();
    void testCloseTimeoutFitsTimer();
    void testCloseAdmissionAndReopen_data();
    void testCloseAdmissionAndReopen();
    void testConnectInvalidUrl();
    void testAutoReconnect();
    void testCommandAdmissionRejectsInvalidStateWithoutMutation();
    void testOpenRejectsDuplicateCommandWithoutMutation();
    void testCommandsRejectWrongThreadWithoutMutation();
    void testOptionsUpdateThreadContract_data();
    void testOptionsUpdateThreadContract();

    // ========================================================================
    // 消息收发测试
    // ========================================================================

    void testSendTextMessage();
    void testSendBinaryMessage();
    void testReceiveTextMessage();
    void testReceiveBinaryMessage();
    void testLargeMessage();
    void testCloseAfterRealZeroProgressSend();
    void testNativeSendFailure_data();
    void testNativeSendFailure();
    void testReceiveDrainReachability_data();
    void testReceiveDrainReachability();
    void testQueuedReceiveContinuationSurvivesAbortReopen();

    // ========================================================================
    // 协议测试
    // ========================================================================

    void testPingPong();
    void testControlFrameCommandsRejectOversizedPayloadWithoutMutation();
    void testSendCommandReportsQueueLimitWithoutConnectionError();
    void testCloseHandshake();
    void testFragmentedMessage();
    void testFragmentedFramesReassembly();
    void testPartialControlFramesReassembleIndependently();
    void testPartialPingDoesNotAutoPongWhenDisabled();
    void testClosingDrainsPingAndCloseInSameBatch();
    void testEmptyClosePayloadReports1005();
    void testCloseReasonTruncatesAtUtf8Boundary();
    void testInvalidUtf8ClosesWith1007();
    void testUtf8PayloadDelivery_data();
    void testUtf8PayloadDelivery();
    void testFrameLimitClosesWith1009();
    void testMessageLimitClosesWith1009();
    void testReceiveBufferLimitClosesWith1009();
    void testCloseHandshakeTimeout();
    void testReconnectAfterRemoteClose();
    void testAbortCancelsReconnect_data();
    void testAbortCancelsReconnect();
    void testReconnectPolicyBounds_data();
    void testReconnectPolicyBounds();
    void testRegisteredCloseCodes_data();
    void testRegisteredCloseCodes();
    void testServerClosedWithCustomCloseCode();
    void testServerClosedWithReservedCloseCode_data();
    void testServerClosedWithReservedCloseCode();
    void testRejectReservedCloseCodeOnSend();

    // ========================================================================
    // 错误处理
    // ========================================================================

    void testConnectionRefused();
    void testSslError();
    /**
     * @brief 验证 TLS 主错误不受 SSL 验证诊断查询失败影响。
     */
    void testSslVerifyInfoFailurePreservesCurlError();
    void testServerClosedConnection();

private:
    /**
     * @brief 等待信号触发（带超时）
     * @param obj 信号发送对象
     * @param signal 信号元信息
     * @param timeout 超时时间（毫秒）
     * @return 是否成功收到信号
     */
    bool waitForSignal(QObject *obj, const QMetaMethod &signal, int timeout = 5000);

    QString m_testServerUrl;

    QString m_testWssServerUrl;
    QString m_wssEvidenceArtifactsPath;
    QString m_caCertPath;

    QCWebSocketTestServer m_wsServer;
    QCWebSocketTestServer m_wssServer;

    QString m_testEvidenceServerUrl;
    QString m_evidenceArtifactsPath;
    QCWebSocketTestServer m_wsEvidenceServer;
};

void TestQCWebSocket::initTestCase()
{
    m_testServerUrl.clear();
    m_testWssServerUrl.clear();
    m_wssEvidenceArtifactsPath.clear();
    m_caCertPath.clear();
    m_testEvidenceServerUrl.clear();
    m_evidenceArtifactsPath.clear();

    QVERIFY2(m_wsServer.start(QCWebSocketTestServer::Mode::Ws,
                              QCWebSocketTestServer::ServerKind::Evidence),
             qPrintable(m_wsServer.skipReason()));
    m_testServerUrl = m_wsServer.baseUrl();
    qDebug() << "本地测试服务器:" << m_testServerUrl;

    QVERIFY2(m_wssServer.start(QCWebSocketTestServer::Mode::Wss,
                               QCWebSocketTestServer::ServerKind::Evidence),
             qPrintable(m_wssServer.skipReason()));
    m_testWssServerUrl         = m_wssServer.baseUrl();
    m_wssEvidenceArtifactsPath = m_wssServer.artifactsPath();
    m_caCertPath               = m_wssServer.caCertPath();
    qDebug() << "本地 WSS 测试服务器:" << m_testWssServerUrl;
    qDebug() << "WSS evidence artifacts:" << m_wssEvidenceArtifactsPath;

    QVERIFY2(m_wsEvidenceServer.start(QCWebSocketTestServer::Mode::Ws,
                                      QCWebSocketTestServer::ServerKind::Evidence),
             qPrintable(m_wsEvidenceServer.skipReason()));
    m_testEvidenceServerUrl = m_wsEvidenceServer.baseUrl();
    m_evidenceArtifactsPath = m_wsEvidenceServer.artifactsPath();
    qDebug() << "本地 WS Evidence Server:" << m_testEvidenceServerUrl;
    qDebug() << "Evidence artifacts:" << m_evidenceArtifactsPath;
}

void TestQCWebSocket::cleanupTestCase()
{
    m_wsServer.stop();
    m_wssServer.stop();
    m_wsEvidenceServer.stop();
}

// ============================================================================
// 连接测试
// ============================================================================

void TestQCWebSocket::testCloseAfterRealZeroProgressSend()
{
    StalledWebSocketPeer server;
    QVERIFY(server.start());
    QCWebSocketOptions options;
    QVERIFY(options.setMaxPendingSendBytes(64 * 1024 * 1024));
    QVERIFY(options.setCloseHandshakeTimeout(std::chrono::seconds(10)));
    QCWebSocket socket(server.url(), options);
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy errors(&socket, &QCWebSocket::errorOccurred);
    QVERIFY(socket.open().isAccepted());
    QVERIFY(connected.wait(3000));
    static thread_local int zeroProgress;
    static thread_local int badArgument;
    static thread_local size_t blockedRemaining;
    zeroProgress     = 0;
    badArgument      = 0;
    blockedRemaining = 0;
    Internal::setWebSocketSendObserverForTest([](size_t requested, size_t sent, CURLcode code) {
        if (code == CURLE_AGAIN && sent == 0) {
            ++zeroProgress;
            blockedRemaining = requested;
        }
        if (code == CURLE_BAD_FUNCTION_ARGUMENT)
            ++badArgument;
    });
    const auto reset = qScopeGuard([] { Internal::setWebSocketSendObserverForTest(nullptr); });
    QList<QByteArray> submitted;
    for (int i = 0; i < 1024 * 1024 && zeroProgress == 0; ++i) {
        const QByteArray payload(1, char('a' + i % 26));
        QVERIFY(socket.sendBinaryMessage(payload).isAccepted());
        submitted.append(payload);
    }
    QVERIFY2(zeroProgress > 0, "TCP send buffer did not produce zero-progress CURLE_AGAIN");
    QCOMPARE(blockedRemaining, size_t(1));
    QVERIFY(socket.close(QCWebSocket::CloseCode::Normal, {}).isAccepted());
    server.resume();
    QTRY_VERIFY_WITH_TIMEOUT(server.closed || server.malformed, 10000);
    QVERIFY(!server.malformed);
    QVERIFY(server.closed);
    QCOMPARE(server.frames, submitted);
    QCOMPARE(badArgument, 0);
    QCOMPARE(errors.size(), 0);
    qInfo() << "Real curl_ws_send zero-progress CURLE_AGAIN calls" << zeroProgress
            << "complete frames before Close" << server.frames.size();
}

void TestQCWebSocket::testNativeSendFailure_data()
{
    QTest::addColumn<int>("nativeResult");
    QTest::addColumn<bool>("retry");
    QTest::addColumn<bool>("localClose");
    QTest::addColumn<bool>("abortFromError");
    QTest::newRow("fatal-retries") << int(CURLE_SEND_ERROR) << true << false << false;
    QTest::newRow("fatal-without-retries") << int(CURLE_SEND_ERROR) << false << false << false;
    QTest::newRow("error-handler-aborts") << int(CURLE_SEND_ERROR) << true << false << true;
    QTest::newRow("active-close-does-not-retry") << int(CURLE_SEND_ERROR) << true << true << false;
    QTest::newRow("would-block-with-policy") << int(CURLE_AGAIN) << true << false << false;
    QTest::newRow("would-block-without-policy") << int(CURLE_AGAIN) << false << false << false;
}

void TestQCWebSocket::testNativeSendFailure()
{
    QFETCH(int, nativeResult);
    QFETCH(bool, retry);
    QFETCH(bool, localClose);
    QFETCH(bool, abortFromError);
    QCWebSocketReconnectPolicy policy;
    const auto applied = QCWebSocketReconnectPolicy::UpdateResult::Applied;
    QCOMPARE(policy.setMaxRetries(retry ? 1 : 0), applied);
    QCOMPARE(policy.setInitialDelay(std::chrono::milliseconds{25}), applied);
    QCOMPARE(policy.setMaxDelay(std::chrono::milliseconds{25}), applied);
    policy.setRetriableCloseCodes({QCWebSocket::CloseCode::AbnormalClosure});
    QCWebSocketOptions options;
    options.setReconnectPolicy(policy);
    QCWebSocket socket{QUrl(m_testServerUrl), options};
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy errors(&socket, &QCWebSocket::errorOccurred);
    QSignalSpy reconnect(&socket, &QCWebSocket::reconnectAttempt);
    QSignalSpy disconnected(&socket, &QCWebSocket::disconnected);
    QSignalSpy text(&socket, &QCWebSocket::textMessageReceived);
    if (abortFromError) {
        connect(&socket, &QCWebSocket::errorOccurred, &socket, [&socket] { socket.abort(); });
    }
    QVERIFY(socket.open().isAccepted());
    QVERIFY(TestWaitUtils::waitForSpyCount(connected, 1, 5000));
    Internal::failNextWebSocketSendForTest(localClose ? CURLWS_CLOSE : CURLWS_TEXT,
                                           static_cast<CURLcode>(nativeResult));
    const auto command = localClose ? socket.close()
                                    : socket.sendTextMessage(QStringLiteral("queued-before-error"));
    QVERIFY(command.isAccepted());
    if (localClose) {
        QCOMPARE(command.acceptedBytes(), 2);
    }

    if (nativeResult == CURLE_AGAIN) {
        QCOMPARE(socket.state(), QCWebSocket::State::Connected);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(reconnect.count(), 0);
        QVERIFY(TestWaitUtils::waitForSpyCount(text, 1, 5000));
        QCOMPARE(text.first().first().toString(), QStringLiteral("queued-before-error"));
        QVERIFY(socket.close().isAccepted());
        QVERIFY(TestWaitUtils::waitForSpyCount(disconnected, 1, 5000));
        QCOMPARE(errors.count(), 0);
    } else {
        QCOMPARE(errors.count(), 1);
        if (retry && !localClose && !abortFromError) {
            QCOMPARE(reconnect.count(), 1);
            QCOMPARE(reconnect.first().at(0).toInt(), 1);
            QCOMPARE(reconnect.first().at(1).value<QCWebSocket::CloseCode>(),
                     QCWebSocket::CloseCode::AbnormalClosure);
            QCOMPARE(disconnected.count(), 0);
            QVERIFY(TestWaitUtils::waitForSpyCount(connected, 2, 5000));
            QVERIFY(socket.sendTextMessage(QStringLiteral("recovered-echo")).isAccepted());
            QVERIFY(TestWaitUtils::waitForSpyCount(text, 1, 5000));
            QCOMPARE(text.first().first().toString(), QStringLiteral("recovered-echo"));
            QVERIFY(socket.close().isAccepted());
            QVERIFY(TestWaitUtils::waitForSpyCount(disconnected, 1, 5000));
            QCOMPARE(connected.count(), 2);
        } else {
            QCOMPARE(reconnect.count(), 0);
            QCOMPARE(connected.count(), 1);
        }
        QCOMPARE(errors.count(), 1);
    }
    QCOMPARE(disconnected.count(), 1);
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
    const bool expectRetry = nativeResult != CURLE_AGAIN && retry && !localClose && !abortFromError;
    QCOMPARE(reconnect.count(), expectRetry ? 1 : 0);
    QVERIFY(TestWaitUtils::waitForNoAdditionalSignal(reconnect, 100));
}

namespace {

class NotifierActivationCounter final : public QObject
{
public:
    int count = 0;

protected:
    bool eventFilter(QObject *, QEvent *event) override
    {
        if (event->type() == QEvent::SockAct) {
            ++count; // Count before the notifier callback can abort and disconnect itself.
        }
        return false;
    }
};

struct ReceiveDrainEvidence
{
    QCWebSocketPrivate *socket = nullptr;
    int nativeCalls = 0;
    int passes = 0;
    int again = 0;
    int budgets = 0;
    int lastBudgetCall = 0;
    QList<int> budgetIterations{};
    std::function<void(const Internal::WebSocketReceiveObservation &)> onPhase{};
};
thread_local ReceiveDrainEvidence receiveEvidence;

void observeReceiveDrain(const Internal::WebSocketReceiveObservation &observation)
{
    using Phase = Internal::WebSocketReceivePhase;
    receiveEvidence.socket = observation.socket;
    if (observation.phase == Phase::BudgetExhausted) {
        ++receiveEvidence.budgets;
        receiveEvidence.lastBudgetCall = receiveEvidence.nativeCalls;
        receiveEvidence.budgetIterations.append(observation.iteration);
    } else if (observation.phase == Phase::NativeReceive) {
        ++receiveEvidence.nativeCalls;
        if (observation.iteration == 1) {
            ++receiveEvidence.passes;
        }
        if (observation.result == CURLE_AGAIN) {
            ++receiveEvidence.again;
        }
    }
    if (receiveEvidence.onPhase) {
        receiveEvidence.onPhase(observation);
    }
}

struct ReceiveBurst
{
    explicit ReceiveBurst(int count, const QByteArray &prefix = {})
    {
        for (int i = 0; i < count; ++i) {
            const auto payload = prefix + QByteArray::number(i);
            expected.append(QString::fromLatin1(payload));
            wire.append(StalledWebSocketPeer::frame(payload));
        }
    }
    QStringList expected;
    QByteArray wire;
};

class ReceiveObservationScope
{
public:
    ReceiveObservationScope()
    {
        receiveEvidence = {};
        Internal::setWebSocketReceiveObserverForTest(&observeReceiveDrain);
    }
    ~ReceiveObservationScope()
    {
        Internal::setWebSocketReceiveObserverForTest(nullptr);
        receiveEvidence = {};
    }
};

class ReceiveContinuationGate final : public QObject
{
public:
    ReceiveContinuationGate(QCWebSocket &socket, QCWebSocketPrivate *d)
        : socket(socket), d(d), oldGeneration(d->connectionGeneration)
    {
        socket.installEventFilter(this);
    }
    ~ReceiveContinuationGate() override { socket.removeEventFilter(this); }

    void release()
    {
        if (!heldEvent)
            return;
        const auto pending = d->queuedReceiveGeneration;
        newerTaskPending = pending == d->connectionGeneration
                           && d->connectionGeneration != oldGeneration;
        const int callsBeforeRelease = receiveEvidence.nativeCalls;
        releasing = true;
        // Dispatch the original posted call exactly once, before the newer continuation.
        QCoreApplication::sendEvent(&socket, heldEvent);
        releasing = false;
        pendingPreserved = d->queuedReceiveGeneration == pending;
        noNativeRead = receiveEvidence.nativeCalls == callsBeforeRelease;
        released = true;
        loop.quit();
    }

    bool held = false;
    bool released = false;
    bool newerTaskPending = false;
    bool pendingPreserved = false;
    bool noNativeRead = false;

protected:
    bool eventFilter(QObject *, QEvent *event) override
    {
        if (releasing || held || event->type() != QEvent::MetaCall
            || d->connectionGeneration == oldGeneration
            || d->queuedReceiveGeneration != oldGeneration) {
            return false;
        }
        // Abort/open has run; this is the old continuation, ahead of the queued handshake.
        // Keep its event alive on this stack while the real second handshake and burst run.
        held = true;
        heldEvent = event;
        QTimer deadline;
        deadline.setSingleShot(true);
        connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
        deadline.start(5000);
        loop.exec();
        heldEvent = nullptr;
        return true; // release() already dispatched it; a timeout is an explicit test failure.
    }

private:
    QCWebSocket &socket;
    QCWebSocketPrivate *d;
    quint64 oldGeneration;
    QEventLoop loop;
    QEvent *heldEvent = nullptr;
    bool releasing = false;
};

struct ReceiveReopenEvidence
{
    QCWebSocket &socket;
    QStringList &delivered;
    QCWebSocketPrivate *d;
    quint64 oldGeneration;
    quint64 newGeneration = 0;
    qsizetype deliveredAtAbort = -1;
    bool abortQueued = false;
    bool queuedBeforeAbort = false;
    bool reopenAccepted = false;
    int oldQueued = 0;
    int oldStarted = 0;
    int oldReadsAfterAbort = 0;
    int newQueued = 0;
    int newStarted = 0;
    bool newPendingAtStart = true;
    QStringList trace{};

    void abortAndReopen()
    {
        queuedBeforeAbort = oldQueued == 1 && oldStarted == 0
                            && d->queuedReceiveGeneration == oldGeneration;
        deliveredAtAbort = delivered.size();
        trace.append(QStringLiteral("abort:%1:%2").arg(oldGeneration).arg(deliveredAtAbort));
        socket.abort();
        reopenAccepted = socket.open().isAccepted();
        newGeneration = d->connectionGeneration;
        trace.append(QStringLiteral("reopen:%1").arg(newGeneration));
    }

    void observe(const Internal::WebSocketReceiveObservation &observation)
    {
        using Phase = Internal::WebSocketReceivePhase;
        const bool old = observation.generation == oldGeneration;
        if (observation.phase == Phase::NativeReceive) {
            if (old && newGeneration != 0)
                ++oldReadsAfterAbort;
            return;
        }
        trace.append(QStringLiteral("phase:%1:%2:%3")
                         .arg(int(observation.phase))
                         .arg(observation.generation)
                         .arg(delivered.size()));
        if (observation.phase == Phase::BudgetExhausted && old && !abortQueued) {
            abortQueued = true;
            QMetaObject::invokeMethod(&socket, [this] { abortAndReopen(); }, Qt::QueuedConnection);
        } else if (observation.phase == Phase::ContinuationQueued) {
            old ? ++oldQueued : ++newQueued;
        } else if (observation.phase == Phase::ContinuationStarted) {
            if (old) {
                ++oldStarted;
            } else {
                ++newStarted;
                newPendingAtStart &= d->queuedReceiveGeneration == newGeneration;
            }
        }
    }
};

} // namespace

void TestQCWebSocket::testReceiveDrainReachability_data()
{
    QTest::addColumn<bool>("polling");
    QTest::addColumn<int>("messageCount");
    QTest::addColumn<int>("abortAfter");
    QTest::newRow("event-small-burst") << false << 64 << 0;
    QTest::newRow("polling-small-burst") << true << 64 << 0;
    QTest::newRow("event-production-budget") << false << 1032 << 0;
    QTest::newRow("polling-production-budget") << true << 1032 << 0;
    QTest::newRow("event-abort-mid-burst") << false << 1032 << 8;
    QTest::newRow("polling-abort-mid-burst") << true << 1032 << 8;
}

void TestQCWebSocket::testReceiveDrainReachability()
{
    QFETCH(bool, polling);
    QFETCH(int, messageCount);
    QFETCH(int, abortAfter);
    StalledWebSocketPeer peer;
    QVERIFY(peer.start());
    QCWebSocket socket{peer.url(), QCWebSocketOptions{}};
    ReceiveObservationScope observationScope;
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy errors(&socket, &QCWebSocket::errorOccurred);
    QStringList delivered;
    connect(&socket, &QCWebSocket::textMessageReceived, &socket, [&](const QString &message) {
        delivered.append(message);
        if (abortAfter > 0 && delivered.size() == abortAfter) {
            socket.abort(); // The old receive generation must stop immediately.
        }
    });
    QVERIFY(socket.open().isAccepted());
    QVERIFY(TestWaitUtils::waitForSpyCount(connected, 1, 5000));
    auto *d = receiveEvidence.socket;
    QVERIFY(d);
    QVERIFY(d->eventDrivenMode);
    QVERIFY(d->socketReadNotifier);
    NotifierActivationCounter notifierActivations;
    d->socketReadNotifier->installEventFilter(&notifierActivations);
    int pollingTicks = 0;
    if (polling) {
        d->socketReadNotifier->setEnabled(false);
        d->fallbackToPollingMode();
        connect(d->receiveTimer, &QTimer::timeout, &socket, [&] { ++pollingTicks; });
    }
    receiveEvidence = {d};
    QList<qsizetype> deliveredAtEvent;
    receiveEvidence.onPhase = [&](const Internal::WebSocketReceiveObservation &observation) {
        if (observation.phase == Internal::WebSocketReceivePhase::BudgetExhausted) {
            QMetaObject::invokeMethod(
                &socket, [&] { deliveredAtEvent.append(delivered.size()); }, Qt::QueuedConnection);
        }
    };
    const ReceiveBurst burst(messageCount);
    const auto &expected = burst.expected;
    QVERIFY(peer.sendFrames(burst.wire));
    QVERIFY(TestWaitUtils::waitUntil([&] { return peer.outputDrained(); }, 1000));
    const int expectedCount = abortAfter > 0 ? abortAfter : messageCount;
    const bool normalCompletion = TestWaitUtils::waitUntil(
        [&] { return delivered.size() >= expectedCount; }, 1500);
    const int beforeQuiet = delivered.size();
    const int notifierBeforeQuiet = notifierActivations.count;
    const int pollingBeforeQuiet = pollingTicks;
    QTest::qWait(150); // The peer does not write again during this entire window.
    const int beforeControl = delivered.size();
    int kernelBytes = -1;
    bool kernelObserved = false;
    bool kernelReadable = false;
#ifdef Q_OS_UNIX
    if (!polling && abortAfter == 0 && !normalCompletion) {
        const auto descriptor = d->getSocketDescriptor();
        pollfd fd{static_cast<int>(descriptor), POLLIN, 0};
        kernelObserved = descriptor != CURL_SOCKET_BAD && ::poll(&fd, 1, 0) >= 0
                         && ::ioctl(fd.fd, FIONREAD, &kernelBytes) == 0;
        kernelReadable = fd.revents != 0;
    }
#endif
    const auto originalEvidence = receiveEvidence;
    const int followupCalls = originalEvidence.budgets > 0
                                  ? originalEvidence.nativeCalls - originalEvidence.lastBudgetCall
                                  : 0;
    bool recoveredByControl = false;
    bool completeFrameRecovered = false;
    // A direct read is diagnostic only, never part of the success path. The production
    // budget remains 1024; neither curl_ws_recv nor kernel readiness is simulated.
    if (!polling && abortAfter == 0 && !normalCompletion && beforeQuiet == beforeControl
        && notifierBeforeQuiet == notifierActivations.count && originalEvidence.budgets > 0) {
        QCOMPARE(d->processIncomingData(), Internal::SignalEmissionResult::Alive);
        recoveredByControl = delivered.size() > beforeControl;
        completeFrameRecovered = recoveredByControl && delivered.size() <= expected.size()
                                 && delivered == expected.mid(0, delivered.size());
    }
    const bool confirmedStall = completeFrameRecovered && kernelObserved && kernelBytes == 0
                                && !kernelReadable;
    qInfo() << "D-024 mode" << (polling ? "polling" : "event")
            << "native calls/passes/AGAIN/budgets" << originalEvidence.nativeCalls
            << originalEvidence.passes << originalEvidence.again << originalEvidence.budgets
            << "receive calls after last budget" << followupCalls
            << "notifier/timer" << notifierActivations.count << pollingTicks
            << "quiet-window followups" << notifierActivations.count - notifierBeforeQuiet
            << pollingTicks - pollingBeforeQuiet << "delivered before control" << beforeControl
            << "peer writes" << peer.writes << "kernel observed/bytes/readable" << kernelObserved
            << kernelBytes << kernelReadable << "control recovered/complete ordered frame"
            << recoveredByControl << completeFrameRecovered << "native stall confirmed"
            << confirmedStall << "delivered at budget event" << deliveredAtEvent;
    QVERIFY2(!confirmedStall,
             "D-024: silent peer, exhausted production budget, empty/non-readable kernel, and "
             "one extra native read recovered frames; a generation-bound continuation is required");
    QVERIFY2(normalCompletion,
             "D-024: incomplete normal delivery; inspect the recorded prerequisites before "
             "classifying this as an event-driven stall");
    QCOMPARE(delivered, expected.mid(0, expectedCount));
    QCOMPARE(errors.count(), 0);
    QCOMPARE(peer.writes, 1);
    if (messageCount < 1024 || abortAfter > 0) {
        QCOMPARE(originalEvidence.budgets, 0);
        QVERIFY(deliveredAtEvent.isEmpty());
    } else {
        QVERIFY2(originalEvidence.budgets > 0,
                 "R-005: production 1024-read budget was not reached; see native calls, "
                 "budgets, notifier/timer counts and delivered frames above");
        QCOMPARE(deliveredAtEvent.size(), originalEvidence.budgets);
        for (const auto iterations : originalEvidence.budgetIterations)
            QCOMPARE(iterations, 1024);
        for (const auto count : deliveredAtEvent) {
            QVERIFY2(count > 0 && count < expectedCount,
                     "R-005: the queued fairness event must run before the burst finishes");
        }
    }
    if (polling) {
        QVERIFY(pollingTicks > 0);
        QCOMPARE(notifierActivations.count, 0);
    } else {
        QVERIFY(notifierActivations.count > 0);
    }
    if (abortAfter > 0) {
        QCOMPARE(socket.state(), QCWebSocket::State::Closed);
    } else {
        socket.abort();
    }
}

void TestQCWebSocket::testQueuedReceiveContinuationSurvivesAbortReopen()
{
    StalledWebSocketPeer peer;
    QVERIFY(peer.start());
    QCWebSocket socket{peer.url(), QCWebSocketOptions{}};
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy errors(&socket, &QCWebSocket::errorOccurred);
    QStringList delivered;
    connect(&socket, &QCWebSocket::textMessageReceived, &socket,
            [&](const QString &message) { delivered.append(message); });
    ReceiveObservationScope observationScope;
    QVERIFY(socket.open().isAccepted());
    QVERIFY(TestWaitUtils::waitForSpyCount(connected, 1, 5000));
    auto *d = receiveEvidence.socket;
    QVERIFY(d);
    QVERIFY(d->eventDrivenMode);
    const ReceiveBurst oldBurst(1032, "o");
    const ReceiveBurst newBurst(1032, "n");
    ReceiveReopenEvidence evidence{socket, delivered, d, d->connectionGeneration};
    ReceiveContinuationGate gate(socket, d);
    bool newWriteAccepted = false;
    connect(&socket, &QCWebSocket::connected, &socket, [&] {
        newWriteAccepted = peer.sendFrames(newBurst.wire);
    });
    receiveEvidence = {d};
    receiveEvidence.onPhase = [&](const Internal::WebSocketReceiveObservation &observation) {
        evidence.observe(observation);
        if (observation.phase == Internal::WebSocketReceivePhase::BudgetExhausted
            && observation.generation == evidence.newGeneration) {
            QMetaObject::invokeMethod(&gate, [&] { gate.release(); }, Qt::QueuedConnection);
        }
    };
    const auto resetPhase = qScopeGuard([] { receiveEvidence.onPhase = {}; });
    const auto report = qScopeGuard([&] {
        qInfo() << "R-005 abort/reopen native calls/budgets/delivered/peer writes"
                << receiveEvidence.nativeCalls << receiveEvidence.budgets << delivered.size()
                << peer.writes << "old queued/started" << evidence.oldQueued
                << evidence.oldStarted << "new queued/started" << evidence.newQueued
                << evidence.newStarted << "held/released/new pending/preserved/no read"
                << gate.held << gate.released << gate.newerTaskPending << gate.pendingPreserved
                << gate.noNativeRead << "trace" << evidence.trace;
    });
    QVERIFY(peer.sendFrames(oldBurst.wire));
    QVERIFY2(TestWaitUtils::waitUntil([&] { return gate.released; }, 6000),
             "Both real production budgets must be reached before releasing the old continuation");
    QCOMPARE(connected.size(), 2);
    QVERIFY(newWriteAccepted);
    QVERIFY(gate.held);
    QVERIFY(gate.newerTaskPending);
    QVERIFY(gate.pendingPreserved);
    QVERIFY(gate.noNativeRead);
    QVERIFY(evidence.queuedBeforeAbort);
    QVERIFY(evidence.reopenAccepted);
    QVERIFY(evidence.newGeneration > evidence.oldGeneration);
    QVERIFY(evidence.deliveredAtAbort > 0 && evidence.deliveredAtAbort < oldBurst.expected.size());
    QCOMPARE(evidence.oldQueued, 1);
    QCOMPARE(evidence.oldStarted, 1);
    QCOMPARE(evidence.oldReadsAfterAbort, 0);
    const auto expected = oldBurst.expected.mid(0, evidence.deliveredAtAbort) + newBurst.expected;
    QVERIFY(TestWaitUtils::waitUntil([&] { return delivered.size() >= expected.size(); }, 1500));
    // Flush only already-posted work: no additional peer write or quiet-window retry.
    QCoreApplication::sendPostedEvents(&socket, QEvent::MetaCall);
    QCOMPARE(delivered, expected);
    QCOMPARE(receiveEvidence.budgets, 2);
    QCOMPARE(receiveEvidence.budgetIterations, (QList<int>{1024, 1024}));
    QCOMPARE(evidence.newQueued, 1);
    QCOMPARE(evidence.newStarted, 1);
    QVERIFY(evidence.newPendingAtStart);
    QVERIFY(!d->queuedReceiveGeneration.has_value());
    QCOMPARE(evidence.oldReadsAfterAbort, 0);
    QCOMPARE(errors.size(), 0);
    QCOMPARE(peer.writes, 2);
    QCOMPARE(socket.state(), QCWebSocket::State::Connected);
    socket.abort();
}

void TestQCWebSocket::testConnect()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);
    QSignalSpy stateChangedSpy(&socket, &QCWebSocket::stateChanged);
    QSignalSpy isValidChangedSpy(&socket, &QCWebSocket::isValidChanged);

    static_cast<void>(socket.open());

    // 等待连接成功信号
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(QStringLiteral("无法连接到本地 WebSocket 测试服务器：%1")
                            .arg(socket.errorString())));
    QCOMPARE(connectedSpy.count(), 1);
    QCOMPARE(socket.state(), QCWebSocket::State::Connected);
    QVERIFY(socket.isValid());
    QCOMPARE(isValidChangedSpy.count(), 1);
    QCOMPARE(isValidChangedSpy.at(0).at(0).toBool(), true);

    // 检查状态变化信号
    QVERIFY(stateChangedSpy.count() >= 2); // Connecting -> Connected

    static_cast<void>(socket.close());
    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000));
    QCOMPARE(isValidChangedSpy.count(), 2);
    QCOMPARE(isValidChangedSpy.at(1).at(0).toBool(), false);
    QVERIFY(!socket.isValid());

    qDebug() << "Basic connection contract verified";
}

/// @brief 验证 Runtime 关闭先撤销持久借用，再销毁原生 handle。
void TestQCWebSocket::testRuntimeShutdownRevokesConnectedSocket()
{
    constexpr auto kChild = "QCURL_TEST_WS_RUNTIME_SHUTDOWN";
    if (!qEnvironmentVariableIsSet(kChild)) {
        QProcess child;
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QString::fromLatin1(kChild), QStringLiteral("1"));
        child.setProcessEnvironment(environment);
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.start(QCoreApplication::applicationFilePath(), {QString::fromLatin1(__func__)});
        QVERIFY2(child.waitForFinished(20000), qPrintable(child.errorString()));
        const auto output = child.readAll();
        QVERIFY2(child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0,
                 output.constData());
        return;
    }

    QCurlRuntime runtime;
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy disconnected(&socket, &QCWebSocket::disconnected);
    QVERIFY(socket.open().isAccepted());
    QVERIFY(TestWaitUtils::waitForSpyCount(connected, 1, 5000));

    const int cleanupBefore = QCCurlHandleManager::cleanupCountForTest();
    int cleanupAtDisconnect = -1;
    connect(&socket, &QCWebSocket::disconnected, this, [&]() {
        cleanupAtDisconnect = QCCurlHandleManager::cleanupCountForTest();
        for (const auto *notifier : socket.findChildren<QSocketNotifier *>()) {
            QVERIFY(!notifier->isEnabled());
        }
        QCOMPARE(socket.sendTextMessage(QStringLiteral("closed")).status(),
                 QCWebSocketCommandResult::Status::InvalidState);
    });
    QVERIFY(runtime.confirmExternalUsersStopped());
    QCOMPARE(runtime.beginShutdown(), QCurlShutdownStartResult::Started);
    QTRY_COMPARE_WITH_TIMEOUT(QCCurlHandleManager::cleanupCountForTest(), cleanupBefore + 1, 3000);
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
    QCOMPARE(cleanupAtDisconnect, cleanupBefore);
    QCOMPARE(disconnected.count(), 1);
    QVERIFY(!socket.isValid());
    QCOMPARE(socket.ping().status(), QCWebSocketCommandResult::Status::InvalidState);
    const auto result = std::async(std::launch::async, [&runtime]() {
                            return runtime.shutdownAndWait(QDeadlineTimer(2000));
                        }).get();
    QCOMPARE(result, QCurlShutdownResult::Succeeded);
}

void TestQCWebSocket::testDestructorTeardownIsSilent()
{
    QObject observer;
    int stateChangedCount               = 0;
    int isValidChangedCount             = 0;
    int disconnectedCount               = 0;
    int reconnectAttemptCount           = 0;
    int stateChangedBeforeDestruction   = 0;
    int isValidChangedBeforeDestruction = 0;

    {
        QCWebSocketOptions options;
        options.setReconnectPolicy(QCWebSocketReconnectPolicy::standardReconnect());
        QCWebSocket socket{QUrl(m_testServerUrl), options};
        QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);

        QObject::connect(&socket, &QCWebSocket::stateChanged, &observer, [&stateChangedCount]() {
            ++stateChangedCount;
        });
        QObject::connect(&socket, &QCWebSocket::isValidChanged, &observer, [&isValidChangedCount]() {
            ++isValidChangedCount;
        });
        QObject::connect(&socket, &QCWebSocket::disconnected, &observer, [&disconnectedCount]() {
            ++disconnectedCount;
        });
        QObject::connect(&socket,
                         &QCWebSocket::reconnectAttempt,
                         &observer,
                         [&reconnectAttemptCount]() { ++reconnectAttemptCount; });

        static_cast<void>(socket.open());
        QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
                 qPrintable(socket.errorString()));
        QCOMPARE(socket.state(), QCWebSocket::State::Connected);

        stateChangedBeforeDestruction   = stateChangedCount;
        isValidChangedBeforeDestruction = isValidChangedCount;
    }

    QCoreApplication::processEvents();
    QCOMPARE(stateChangedCount, stateChangedBeforeDestruction);
    QCOMPARE(isValidChangedCount, isValidChangedBeforeDestruction);
    QCOMPARE(disconnectedCount, 0);
    QCOMPARE(reconnectAttemptCount, 0);
}

void TestQCWebSocket::testConnectWss()
{
    QVERIFY2(!m_wssEvidenceArtifactsPath.isEmpty(),
             "WSS evidence artifactsPath 为空，无法复核握手证据。");

    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());
    const QUrl url       = TestWebSocketEvidenceUtils::buildCaseUrl(m_testWssServerUrl,
                                                                    QStringLiteral("/"),
                                                                    caseId);

    // 使用本地 wss:// 加密连接（自签证书，需配置 CA）
    QCWebSocket socket{url, QCWebSocketOptions{}};
    QCNetworkSslConfig sslConfig;
    sslConfig.setCaCertPath(m_caCertPath);
    QCWebSocketOptions options = socket.options();
    options.setSslConfig(sslConfig);
    QVERIFY(socket.setOptions(options));
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);

    static_cast<void>(socket.open());

    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 15000),
             qPrintable(QStringLiteral("无法连接本地 WSS 测试服务器，caCertPath=%1，错误=%2")
                            .arg(m_caCertPath, socket.errorString())));
    QCOMPARE(connectedSpy.count(), 1);
    QCOMPARE(socket.state(), QCWebSocket::State::Connected);

    const QString handshakeError = TestWebSocketEvidenceUtils::verifyHandshakeEvidence(
        m_wssEvidenceArtifactsPath, caseId, QStringLiteral("/"), true, 1, 2000);
    QVERIFY2(handshakeError.isEmpty(), qPrintable(handshakeError));

    static_cast<void>(socket.close());

    qDebug() << "WSS connection contract verified";
}

void TestQCWebSocket::testOpenIsNonBlocking()
{
    QTcpServer stalledServer;
    QVERIFY(stalledServer.listen(QHostAddress::LocalHost, 0));

    QCWebSocket socket{QUrl(QStringLiteral("ws://127.0.0.1:%1").arg(stalledServer.serverPort())),
                       QCWebSocketOptions{}};
    QCWebSocketOptions options = socket.options();
    QString optionError;
    QVERIFY(options.setConnectTimeout(std::chrono::milliseconds{500}, &optionError));
    QVERIFY(socket.setOptions(options, &optionError));

    QTimer heartbeat;
    heartbeat.setSingleShot(true);
    QSignalSpy tick(&heartbeat, &QTimer::timeout);
    heartbeat.start(100);
    constexpr qint64 kMaxOpenMs = 80;
    QElapsedTimer elapsed;
    elapsed.start();
    const auto command = socket.open();
    const auto openMs  = elapsed.elapsed();
    QVERIFY(command.isAccepted());
    QCOMPARE_LT(openMs, kMaxOpenMs);

    // 服务端只读完整的 Upgrade 请求，不发送响应。连接超时不限定握手等待时间。
    QTRY_VERIFY_WITH_TIMEOUT(stalledServer.hasPendingConnections(), 2000);
    auto *peer = stalledServer.nextPendingConnection();
    QVERIFY(peer);
    QByteArray request;
    QVERIFY(TestWaitUtils::waitUntil(
        [&]() {
            request += peer->readAll();
            return request.contains("\r\n\r\n");
        },
        2000));
    QVERIFY(request.toLower().contains("\r\nupgrade: websocket\r\n"));
    QTRY_COMPARE_WITH_TIMEOUT(tick.count(), 1, 1000);
    QCOMPARE(peer->state(), QAbstractSocket::ConnectedState);
    QCOMPARE(socket.state(), QCWebSocket::State::Connecting);
    socket.abort();
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
}

void TestQCWebSocket::testDeleteParentFromPublicSignal_data()
{
    QTest::addColumn<int>("signalCase");
    QTest::newRow("stateChanged") << 0;
    QTest::newRow("isValidChanged") << 1;
    QTest::newRow("connected") << 2;
    QTest::newRow("textMessageReceived") << 3;
    QTest::newRow("binaryMessageReceived") << 4;
    QTest::newRow("pingReceived") << 5;
    QTest::newRow("pongReceived") << 6;
    QTest::newRow("closeReceived") << 7;
    QTest::newRow("errorOccurred") << 8;
    QTest::newRow("reconnectAttempt") << 9;
    QTest::newRow("disconnected") << 10;
    QTest::newRow("sslErrorsDetailed") << 11;
}

void TestQCWebSocket::testDeleteParentFromPublicSignal()
{
    QFETCH(int, signalCase);

    const QString caseId = QStringLiteral("delete-parent-%1").arg(signalCase);
    QUrl url(m_testEvidenceServerUrl);
    QCWebSocketOptions options;
    if (signalCase == 4) {
        QUrlQuery query;
        query.addQueryItem(QStringLiteral("type"), QStringLiteral("binary"));
        query.addQueryItem(QStringLiteral("len"), QStringLiteral("16"));
        query.addQueryItem(QStringLiteral("parts"), QStringLiteral("2"));
        query.addQueryItem(QStringLiteral("seed"), QStringLiteral("3"));
        query.addQueryItem(QStringLiteral("case"), caseId);
        url.setPath(QStringLiteral("/fragment"));
        url.setQuery(query);
    } else if (signalCase >= 5 && signalCase <= 7) {
        url = TestWebSocketEvidenceUtils::buildCaseUrl(m_testEvidenceServerUrl,
                                                       QStringLiteral("/partial-control"),
                                                       caseId);
    } else if (signalCase == 8) {
        url.setPath(QStringLiteral("/invalid-utf8"));
    } else if (signalCase == 9) {
        url = TestWebSocketEvidenceUtils::buildCaseUrl(m_testEvidenceServerUrl,
                                                       QStringLiteral("/close-once"),
                                                       caseId);
        QCWebSocketReconnectPolicy policy;
        const auto applied = QCWebSocketReconnectPolicy::UpdateResult::Applied;
        QCOMPARE(policy.setMaxRetries(1), applied);
        QCOMPARE(policy.setInitialDelay(std::chrono::milliseconds{10}), applied);
        QCOMPARE(policy.setMaxDelay(std::chrono::milliseconds{10}), applied);
        QCOMPARE(policy.setBackoffMultiplier(1.0), applied);
        policy.setRetriableCloseCodes({QCWebSocket::CloseCode::GoingAway});
        options.setReconnectPolicy(policy);
    } else if (signalCase == 10) {
        QUrlQuery query;
        query.addQueryItem(QStringLiteral("code"), QStringLiteral("1000"));
        query.addQueryItem(QStringLiteral("reason"), QStringLiteral("done"));
        query.addQueryItem(QStringLiteral("case"), caseId);
        url.setPath(QStringLiteral("/close"));
        url.setQuery(query);
    } else if (signalCase == 11) {
        url = QUrl(m_testWssServerUrl);
    }

    auto *parent = new QObject;
    auto *socket = new QCWebSocket{url, options, parent};
    const QPointer<QObject> guardedParent(parent);
    const auto deleteParent = [parent]() { delete parent; };

    switch (signalCase) {
        case 0:
            QObject::connect(socket,
                             &QCWebSocket::stateChanged,
                             this,
                             [deleteParent](QCWebSocket::State state) {
                                 if (state == QCWebSocket::State::Connecting) {
                                     deleteParent();
                                 }
                             });
            break;
        case 1:
            QObject::connect(socket, &QCWebSocket::isValidChanged, this, [deleteParent](bool valid) {
                if (valid) {
                    deleteParent();
                }
            });
            break;
        case 2:
            QObject::connect(socket, &QCWebSocket::connected, this, deleteParent);
            break;
        case 3:
            QObject::connect(socket,
                             &QCWebSocket::textMessageReceived,
                             this,
                             [deleteParent](const QString &) { deleteParent(); });
            break;
        case 4:
            QObject::connect(socket,
                             &QCWebSocket::binaryMessageReceived,
                             this,
                             [deleteParent](const QByteArray &) { deleteParent(); });
            break;
        case 5:
            QObject::connect(socket,
                             &QCWebSocket::pingReceived,
                             this,
                             [deleteParent](const QByteArray &) { deleteParent(); });
            break;
        case 6:
            QObject::connect(socket,
                             &QCWebSocket::pongReceived,
                             this,
                             [deleteParent](const QByteArray &) { deleteParent(); });
            break;
        case 7:
            QObject::connect(socket,
                             &QCWebSocket::closeReceived,
                             this,
                             [deleteParent](int, const QString &) { deleteParent(); });
            break;
        case 8:
            QObject::connect(socket,
                             &QCWebSocket::errorOccurred,
                             this,
                             [deleteParent](const QString &) { deleteParent(); });
            break;
        case 9:
            QObject::connect(socket,
                             &QCWebSocket::reconnectAttempt,
                             this,
                             [deleteParent](int, QCWebSocket::CloseCode) { deleteParent(); });
            break;
        case 10:
            QObject::connect(socket, &QCWebSocket::disconnected, this, deleteParent);
            break;
        case 11:
            QObject::connect(socket,
                             &QCWebSocket::sslErrorsDetailed,
                             this,
                             [deleteParent](const QStringList &) { deleteParent(); });
            break;
        default:
            QFAIL("unknown signal deletion case");
    }

    static_cast<void>(socket->open());
    if (signalCase == 3) {
        QTRY_COMPARE_WITH_TIMEOUT(socket->state(), QCWebSocket::State::Connected, 10000);
        static_cast<void>(socket->sendTextMessage(QStringLiteral("delete-parent")));
    }

    QTRY_VERIFY_WITH_TIMEOUT(guardedParent.isNull(), 15000);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
}

void TestQCWebSocket::testProtocolErrorSynchronousDeletion_data()
{
    QTest::addColumn<bool>("deleteOnClosing");
    QTest::addColumn<bool>("viaSendQueue");
    QTest::newRow("error") << false << false;
    QTest::newRow("closing") << true << false;
    QTest::newRow("flush-error") << false << true;
    QTest::newRow("flush-closing") << true << true;
}

void TestQCWebSocket::testProtocolErrorSynchronousDeletion()
{
    QFETCH(bool, deleteOnClosing);
    QFETCH(bool, viaSendQueue);
    auto *socket = new QCWebSocket{QUrl(m_testEvidenceServerUrl), QCWebSocketOptions{}};
    const QPointer<QCWebSocket> observer(socket);
    const auto cleanupSocket = qScopeGuard([observer] { delete observer.data(); });
    QSignalSpy errors(socket, &QCWebSocket::errorOccurred);
    QSignalSpy states(socket, &QCWebSocket::stateChanged);
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curlHandle(viaSendQueue ? curl_easy_init()
                                                                                : nullptr,
                                                                   &curl_easy_cleanup);
    // 独立 private 保留至返回，避免依赖释放后内存布局来验证销毁结果的传播。
    QCWebSocketPrivate privateData(socket);
    privateData.state = QCWebSocket::State::Connected;
    if (deleteOnClosing) {
        connect(socket, &QCWebSocket::stateChanged, this, [observer](QCWebSocket::State state) {
            if (state == QCWebSocket::State::Closing) {
                delete observer.data();
            }
        });
    } else {
        connect(socket, &QCWebSocket::errorOccurred, this, [observer] { delete observer.data(); });
    }
    auto result = Internal::SignalEmissionResult::Alive;
    if (viaSendQueue) {
        QVERIFY(curlHandle != nullptr);
        privateData.transportBorrow         = std::make_shared<QCCurlPersistentTransferBorrow>();
        privateData.transportBorrow->handle = curlHandle.get();
        QString error;
        QVERIFY2(privateData.sendQueue.enqueue(QByteArrayLiteral("pending"),
                                               CURLWS_TEXT,
                                               false,
                                               privateData.options.maxPendingSendBytes(),
                                               &error),
                 qPrintable(error));
        Internal::failNextWebSocketSendForTest(CURLWS_TEXT, CURLE_OK);
        result = privateData.flushSendQueue();
    } else {
        result = privateData.protocolError(QCWebSocket::CloseCode::ProtocolError,
                                           QStringLiteral("协议输入无效"));
    }
    QVERIFY(observer.isNull());
    QCOMPARE(errors.count(), 1);
    QCOMPARE(states.count(), deleteOnClosing ? 1 : 0);
    if (deleteOnClosing) {
        QCOMPARE(states.first().first().value<QCWebSocket::State>(), QCWebSocket::State::Closing);
    }
    QCOMPARE(result, Internal::SignalEmissionResult::Destroyed);
}

void TestQCWebSocket::testDeleteParentFromPartialPingSuppressesAutomaticPong()
{
    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());
    const QUrl url = TestWebSocketEvidenceUtils::buildCaseUrl(m_testEvidenceServerUrl,
                                                              QStringLiteral("/partial-control"),
                                                              caseId);
    auto *parent   = new QObject;
    auto *socket   = new QCWebSocket{url, QCWebSocketOptions{}, parent};
    const QPointer<QObject> guardedParent(parent);
    QObject::connect(socket, &QCWebSocket::pingReceived, this, [parent](const QByteArray &) {
        delete parent;
    });

    static_cast<void>(socket->open());
    QTRY_VERIFY_WITH_TIMEOUT(guardedParent.isNull(), 10000);

    const auto evidence = TestWebSocketEvidenceUtils::waitFrameEventsByCase(m_evidenceArtifactsPath,
                                                                            caseId,
                                                                            0,
                                                                            2000,
                                                                            QStringLiteral("recv"));
    QVERIFY2(evidence.error.isEmpty(), qPrintable(evidence.error));
    const auto &receivedFrames = evidence.events;
    const bool sentPong = std::any_of(receivedFrames.cbegin(),
                                      receivedFrames.cend(),
                                      [](const QJsonObject &frame) {
                                          return frame.value(QStringLiteral("opcode")).toInt(-1)
                                                 == 0xA;
                                      });
    QVERIFY(!sentPong);
}

void TestQCWebSocket::testReuseSocket()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};

    for (int round = 0; round < 2; ++round) {
        QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
        QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);

        static_cast<void>(socket.open());
        QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
                 qPrintable(QStringLiteral("第 %1 次连接未成功，错误=%2")
                                .arg(round + 1)
                                .arg(socket.errorString())));
        QCOMPARE(socket.state(), QCWebSocket::State::Connected);

        static_cast<void>(socket.close());
        QVERIFY2(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000),
                 qPrintable(QStringLiteral("第 %1 次关闭未完成").arg(round + 1)));
        QCOMPARE(socket.state(), QCWebSocket::State::Closed);
    }

    qDebug() << "WebSocket lifecycle survives socket reuse";
}

void TestQCWebSocket::testReuseSocketWithSslConfig()
{
    QVERIFY2(!m_wssEvidenceArtifactsPath.isEmpty(),
             "WSS evidence artifactsPath 为空，无法复核复用握手证据。");

    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());
    const QUrl url       = TestWebSocketEvidenceUtils::buildCaseUrl(m_testWssServerUrl,
                                                                    QStringLiteral("/"),
                                                                    caseId);

    QCWebSocket socket{url, QCWebSocketOptions{}};
    QCNetworkSslConfig sslConfig;
    sslConfig.setCaCertPath(m_caCertPath);
    QCWebSocketOptions options = socket.options();
    options.setSslConfig(sslConfig);
    QVERIFY(socket.setOptions(options));

    for (int round = 0; round < 2; ++round) {
        QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
        QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);

        static_cast<void>(socket.open());
        QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 15000),
                 qPrintable(QStringLiteral("第 %1 次 WSS 连接未成功，ca=%2，错误=%3")
                                .arg(round + 1)
                                .arg(m_caCertPath, socket.errorString())));
        QCOMPARE(socket.state(), QCWebSocket::State::Connected);

        static_cast<void>(socket.close());
        QVERIFY2(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000),
                 qPrintable(QStringLiteral("第 %1 次 WSS 关闭未完成").arg(round + 1)));
        QCOMPARE(socket.state(), QCWebSocket::State::Closed);
    }

    const QString handshakeError = TestWebSocketEvidenceUtils::verifyHandshakeEvidence(
        m_wssEvidenceArtifactsPath, caseId, QStringLiteral("/"), true, 2, 2000);
    QVERIFY2(handshakeError.isEmpty(), qPrintable(handshakeError));

    qDebug() << "TLS option lifecycle survives socket reuse";
}

void TestQCWebSocket::testAutoPongConfigIgnoredWhileConnected()
{
    QCWebSocket socket{QUrl(QStringLiteral("ws://127.0.0.1:65535")), QCWebSocketOptions{}};
    QCWebSocketOptions options = socket.options();
    options.setAutoPongEnabled(true);
    QVERIFY(socket.setOptions(options));

    static_cast<void>(socket.open());
    QCOMPARE(socket.state(), QCWebSocket::State::Connecting);
    QVERIFY(socket.options().autoPongEnabled());

    QCWebSocketOptions disabledOptions = socket.options();
    disabledOptions.setAutoPongEnabled(false);
    QString error;
    QVERIFY(!socket.setOptions(disabledOptions, &error));
    QVERIFY(!error.isEmpty());
    QVERIFY(socket.options().autoPongEnabled());
}

void TestQCWebSocket::testOptionLimitsRejectInvalidValues()
{
    QCWebSocketOptions options;
    QString error;

    const auto connectTimeout = options.connectTimeout();
    QVERIFY(!options.setConnectTimeout(std::chrono::milliseconds{0}, &error));
    QVERIFY(!error.isEmpty());
    QCOMPARE(options.connectTimeout(), connectTimeout);

    const qint64 maxFrameBytes = options.maxFrameBytes();
    error.clear();
    QVERIFY(!options.setMaxFrameBytes(0, &error));
    QVERIFY(!error.isEmpty());
    QCOMPARE(options.maxFrameBytes(), maxFrameBytes);

    const qint64 maxMessageBytes = options.maxMessageBytes();
    error.clear();
    QVERIFY(!options.setMaxMessageBytes(std::numeric_limits<qint64>::max(), &error));
    QVERIFY(!error.isEmpty());
    QCOMPARE(options.maxMessageBytes(), maxMessageBytes);

    const qint64 maxPendingSendBytes = options.maxPendingSendBytes();
    error.clear();
    QVERIFY(!options.setMaxPendingSendBytes(-1, &error));
    QVERIFY(!error.isEmpty());
    QCOMPARE(options.maxPendingSendBytes(), maxPendingSendBytes);

    const qint64 maxReceiveBufferBytes = options.maxReceiveBufferBytes();
    error.clear();
    QVERIFY(!options.setMaxReceiveBufferBytes(0, &error));
    QVERIFY(!error.isEmpty());
    QCOMPARE(options.maxReceiveBufferBytes(), maxReceiveBufferBytes);

    const auto closeTimeout = options.closeHandshakeTimeout();
    error.clear();
    QVERIFY(!options.setCloseHandshakeTimeout(std::chrono::milliseconds{0}, &error));
    QVERIFY(!error.isEmpty());
    QCOMPARE(options.closeHandshakeTimeout(), closeTimeout);
}

void TestQCWebSocket::testCloseTimeoutFitsTimer()
{
    const auto maximum = std::chrono::milliseconds{std::numeric_limits<int>::max()};
    QCWebSocketOptions options;
    QVERIFY(options.setCloseHandshakeTimeout(maximum));
    for (const auto invalid : {maximum + std::chrono::milliseconds{1},
                               std::chrono::milliseconds{0}}) {
        QString error;
        QVERIFY(!options.setCloseHandshakeTimeout(invalid, &error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(options.closeHandshakeTimeout(), maximum);
    }
    const QUrl url(m_testEvidenceServerUrl + QStringLiteral("/ignore-close"));
    QCWebSocket socket{url, options};
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QVERIFY(socket.open().isAccepted());
    QVERIFY(TestWaitUtils::waitForSpyCount(connected, 1, 5000));
    QVERIFY(socket.close().isAccepted());
    const auto timers = socket.findChildren<QTimer *>();
    const auto closeTimer = std::find_if(timers.cbegin(), timers.cend(), [](const QTimer *timer) {
        return timer->isSingleShot() && timer->isActive();
    });
    QVERIFY(closeTimer != timers.cend());
    QCOMPARE((*closeTimer)->interval(), std::numeric_limits<int>::max());
    socket.abort(); // Do not wait for a multi-day deadline.
}

void TestQCWebSocket::testCloseAdmissionAndReopen_data()
{
    QTest::addColumn<bool>("abortOnState");
    QTest::newRow("closing") << true;
    QTest::newRow("child-added") << false;
}

void TestQCWebSocket::testCloseAdmissionAndReopen()
{
    QFETCH(bool, abortOnState);
    QCWebSocketOptions options;
    QVERIFY(options.setCloseHandshakeTimeout(std::chrono::milliseconds{400}));
    QCWebSocket socket{QUrl(m_testServerUrl), options};
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy disconnected(&socket, &QCWebSocket::disconnected);
    QSignalSpy received(&socket, &QCWebSocket::closeReceived);
    QVERIFY(socket.open().isAccepted());
    QTRY_COMPARE(connected.count(), 1);

    AbortOnClosingChild filter;
    if (abortOnState) {
        connect(&socket, &QCWebSocket::stateChanged, &socket, [&socket](QCWebSocket::State state) {
            if (state == QCWebSocket::State::Closing) {
                socket.abort();
            }
        });
    } else {
        socket.installEventFilter(&filter);
    }
    const auto result = socket.close();
    socket.removeEventFilter(&filter);
    QTRY_COMPARE(disconnected.count(), 1);
    QVERIFY(socket.open().isAccepted());
    QTRY_COMPARE(connected.count(), 2);
    // 覆盖上一条连接的关闭期限，再用回显确认新连接仍可收发。
    QTest::qWait(750);
    QCOMPARE(disconnected.count(), 1);
    QCOMPARE(socket.state(), QCWebSocket::State::Connected);
    QSignalSpy echo(&socket, &QCWebSocket::textMessageReceived);
    QVERIFY(socket.sendTextMessage(QStringLiteral("reopened")).isAccepted());
    QTRY_COMPARE(echo.count(), 1);
    QCOMPARE(echo.first().first().toString(), QStringLiteral("reopened"));

    if (abortOnState) {
        QCOMPARE(result.status(), QCWebSocketCommandResult::Status::InvalidState);
        QCOMPARE(result.acceptedBytes(), 0);
        QCOMPARE(received.count(), 0);
    } else {
        QVERIFY(result.isAccepted());
        QCOMPARE(result.acceptedBytes(), 2);
        QCOMPARE(received.count(), 1);
    }
}

void TestQCWebSocket::testConnectInvalidUrl()
{
    QCWebSocket socket{QUrl("wss://invalid-host-that-does-not-exist.example.com"),
                       QCWebSocketOptions{}};
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);

    static_cast<void>(socket.open());

    // 等待错误信号
    QVERIFY(TestWaitUtils::waitForSpyCount(errorSpy, 1, 10000));
    QVERIFY(errorSpy.count() >= 1);
    QVERIFY(!socket.errorString().isEmpty());
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);

    qDebug() << "错误信息:" << socket.errorString();
    qDebug() << "Invalid URL error path verified";
}

void TestQCWebSocket::testAutoReconnect()
{
    // 自动重连功能测试
    // 创建一个会失败的连接（避免固定端口假设；使用临时端口并立即释放，获得更稳定的“连接失败”语义）
    QTcpServer portPicker;
    QVERIFY2(portPicker.listen(QHostAddress::LocalHost, 0),
             "无法绑定本机端口用于生成确定性 connection-refused 场景");
    const quint16 port = portPicker.serverPort();
    portPicker.close();

    QCWebSocket socket(QUrl(QStringLiteral("ws://127.0.0.1:%1").arg(port)), QCWebSocketOptions{});

    // 设置标准重连策略（3 次重连，1s → 2s → 4s）
    QCWebSocketOptions options = socket.options();
    options.setReconnectPolicy(QCWebSocketReconnectPolicy::standardReconnect());
    QVERIFY(socket.setOptions(options));

    // 监听重连尝试信号
    QSignalSpy reconnectSpy(&socket, &QCWebSocket::reconnectAttempt);
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);

    // 尝试连接（会失败）
    static_cast<void>(socket.open());

    // 等待初始连接失败
    QVERIFY(TestWaitUtils::waitForSpyCount(errorSpy, 1, 2000));

    // 等待第一次重连尝试（延迟 1 秒）
    QVERIFY(TestWaitUtils::waitForSpyCount(reconnectSpy, 1, 2500));

    // 验证至少有一次重连尝试
    QVERIFY2(reconnectSpy.count() >= 1, "应该至少有一次重连尝试");

    // 验证重连参数
    if (reconnectSpy.count() > 0) {
        auto args            = reconnectSpy.at(0);
        int attemptCount     = args.at(0).toInt();
        const auto closeCode = args.at(1).value<QCWebSocket::CloseCode>();

        QCOMPARE(attemptCount, 1); // 第一次重连
        QCOMPARE(closeCode, QCWebSocket::CloseCode::AbnormalClosure);
    }

    qDebug() << "Reconnect attempts observed:" << reconnectSpy.count();

    // 停止重连
    socket.abort();
}

/**
 * @brief 验证未连接状态下的数据与关闭命令会被同步拒绝，且不污染连接错误。
 */
void TestQCWebSocket::testCommandAdmissionRejectsInvalidStateWithoutMutation()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    const auto initialState = socket.state();

    const auto textResult = socket.sendTextMessage(QStringLiteral("not-connected"));
    QCOMPARE(textResult.status(), QCWebSocketCommandResult::Status::InvalidState);
    QCOMPARE(textResult.acceptedBytes(), 0);

    const auto binaryResult = socket.sendBinaryMessage(QByteArrayLiteral("not-connected"));
    QCOMPARE(binaryResult.status(), QCWebSocketCommandResult::Status::InvalidState);
    QCOMPARE(binaryResult.acceptedBytes(), 0);

    const auto closeResult = socket.close();
    QCOMPARE(closeResult.status(), QCWebSocketCommandResult::Status::InvalidState);
    QCOMPARE(closeResult.acceptedBytes(), 0);

    const auto pingResult = socket.ping();
    QCOMPARE(pingResult.status(), QCWebSocketCommandResult::Status::InvalidState);
    QCOMPARE(pingResult.acceptedBytes(), 0);

    const auto pongResult = socket.pong();
    QCOMPARE(pongResult.status(), QCWebSocketCommandResult::Status::InvalidState);
    QCOMPARE(pongResult.acceptedBytes(), 0);

    QCOMPARE(socket.state(), initialState);
    QVERIFY(socket.errorString().isEmpty());
}

/**
 * @brief 验证重复 open 命令被同步拒绝，既有连接周期保持不变。
 */
void TestQCWebSocket::testOpenRejectsDuplicateCommandWithoutMutation()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);

    const auto firstResult = socket.open();
    QCOMPARE(firstResult.status(), QCWebSocketCommandResult::Status::Accepted);
    QCOMPARE(firstResult.acceptedBytes(), 0);
    QCOMPARE(socket.state(), QCWebSocket::State::Connecting);

    const auto duplicateResult = socket.open();
    QCOMPARE(duplicateResult.status(), QCWebSocketCommandResult::Status::InvalidState);
    QCOMPARE(duplicateResult.acceptedBytes(), 0);
    QCOMPARE(socket.state(), QCWebSocket::State::Connecting);

    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(socket.errorString()));
    QCOMPARE(socket.state(), QCWebSocket::State::Connected);

    const auto connectedResult = socket.open();
    QCOMPARE(connectedResult.status(), QCWebSocketCommandResult::Status::InvalidState);
    QCOMPARE(socket.state(), QCWebSocket::State::Connected);
    QVERIFY(socket.errorString().isEmpty());

    QCOMPARE(socket.close().status(), QCWebSocketCommandResult::Status::Accepted);
}

/**
 * @brief 验证所有 WebSocket 命令在非 owner thread 同步拒绝且不修改 socket 状态。
 */
void TestQCWebSocket::testCommandsRejectWrongThreadWithoutMutation()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};

    const auto results = std::async(std::launch::async, [&socket]() {
                             return QList<QCWebSocketCommandResult>{
                                 socket.open(),
                                 socket.close(),
                                 socket.sendTextMessage(QStringLiteral("wrong-thread")),
                                 socket.sendBinaryMessage(QByteArrayLiteral("wrong-thread")),
                                 socket.ping(),
                                 socket.pong(),
                             };
                         }).get();

    for (const auto &result : results) {
        QCOMPARE(result.status(), QCWebSocketCommandResult::Status::WrongThread);
        QCOMPARE(result.acceptedBytes(), 0);
    }
    QCOMPARE(socket.state(), QCWebSocket::State::Unconnected);
    QVERIFY(socket.errorString().isEmpty());
}

void TestQCWebSocket::testOptionsUpdateThreadContract_data()
{
    QTest::addColumn<bool>("wrongThread");
    QTest::addColumn<bool>("reportError");
    QTest::newRow("owner-clears-error") << false << true;
    QTest::newRow("owner-null-error") << false << false;
    QTest::newRow("wrong-thread-error") << true << true;
    QTest::newRow("wrong-thread-null-error") << true << false;
}

void TestQCWebSocket::testOptionsUpdateThreadContract()
{
    QFETCH(bool, wrongThread);
    QFETCH(bool, reportError);
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    const bool initialAutoPong = socket.options().autoPongEnabled();
    auto changedOptions        = socket.options();
    changedOptions.setAutoPongEnabled(!initialAutoPong);
    const QString staleError = QStringLiteral("上一次配置错误");
    QString error            = staleError;
    QString *output          = reportError ? &error : nullptr;
    const auto update        = [&] { return socket.setOptions(changedOptions, output); };
    const bool accepted = wrongThread ? std::async(std::launch::async, update).get() : update();

    QCOMPARE(accepted, !wrongThread);
    QCOMPARE(socket.options().autoPongEnabled(), wrongThread ? initialAutoPong : !initialAutoPong);
    QCOMPARE(socket.state(), QCWebSocket::State::Unconnected);
    QVERIFY(socket.errorString().isEmpty());
    if (!reportError) {
        QCOMPARE(error, staleError);
    } else if (wrongThread) {
        QVERIFY(!error.isEmpty());
        QVERIFY(error != staleError);
    } else {
        QVERIFY(error.isEmpty());
    }
}

// ============================================================================
// 消息收发测试
// ============================================================================

void TestQCWebSocket::testSendTextMessage()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy textSpy(&socket, &QCWebSocket::textMessageReceived);

    static_cast<void>(socket.open());
    QVERIFY2(waitForSignal(&socket, QMetaMethod::fromSignal(&QCWebSocket::connected), 10000),
             qPrintable(QStringLiteral("无法连接到本地 WebSocket 测试服务器：%1")
                            .arg(socket.errorString())));

    QString testMessage   = QStringLiteral("Hello WebSocket!");
    const auto sendResult = socket.sendTextMessage(testMessage);
    QVERIFY(sendResult.isAccepted());
    QCOMPARE(sendResult.acceptedBytes(), testMessage.toUtf8().size());
    qDebug() << "接受字节数:" << sendResult.acceptedBytes();

    // 等待本地 echo 服务器回显
    QVERIFY(TestWaitUtils::waitForSpyCount(textSpy, 1, 10000));
    QCOMPARE(textSpy.count(), 1);

    QString received = textSpy.first().first().toString();
    qDebug() << "收到消息:" << received;

    QCOMPARE(received, testMessage);

    static_cast<void>(socket.close());

    qDebug() << "Text echo contract verified";
}

void TestQCWebSocket::testSendBinaryMessage()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy binarySpy(&socket, &QCWebSocket::binaryMessageReceived);

    static_cast<void>(socket.open());
    QVERIFY2(waitForSignal(&socket, QMetaMethod::fromSignal(&QCWebSocket::connected), 10000),
             qPrintable(QStringLiteral("无法连接到本地 WebSocket 测试服务器：%1")
                            .arg(socket.errorString())));

    QByteArray testData   = "Binary Data: \x01\x02\x03\x04";
    const auto sendResult = socket.sendBinaryMessage(testData);
    QVERIFY(sendResult.isAccepted());
    QCOMPARE(sendResult.acceptedBytes(), testData.size());
    qDebug() << "接受字节数:" << sendResult.acceptedBytes();

    // 等待 Echo 服务器回显
    QVERIFY(TestWaitUtils::waitForSpyCount(binarySpy, 1, 10000));
    QCOMPARE(binarySpy.count(), 1);

    QByteArray received = binarySpy.first().first().toByteArray();
    QCOMPARE(received, testData);

    static_cast<void>(socket.close());

    qDebug() << "Binary echo contract verified";
}

void TestQCWebSocket::testReceiveTextMessage()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy textSpy(&socket, &QCWebSocket::textMessageReceived);

    static_cast<void>(socket.open());
    QVERIFY2(waitForSignal(&socket, QMetaMethod::fromSignal(&QCWebSocket::connected), 10000),
             qPrintable(QStringLiteral("无法连接到本地 WebSocket 测试服务器：%1")
                            .arg(socket.errorString())));

    const QString testMessage = QStringLiteral("Receive Test");
    static_cast<void>(socket.sendTextMessage(testMessage));

    QVERIFY(TestWaitUtils::waitForSpyCount(textSpy, 1, 10000));
    QCOMPARE(textSpy.count(), 1);
    QCOMPARE(textSpy.first().first().toString(), testMessage);

    static_cast<void>(socket.close());

    qDebug() << "Text receive path verified";
}

void TestQCWebSocket::testReceiveBinaryMessage()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy binarySpy(&socket, &QCWebSocket::binaryMessageReceived);

    static_cast<void>(socket.open());
    QVERIFY2(waitForSignal(&socket, QMetaMethod::fromSignal(&QCWebSocket::connected), 10000),
             qPrintable(QStringLiteral("无法连接到本地 WebSocket 测试服务器：%1")
                            .arg(socket.errorString())));

    // 发送多条二进制消息
    for (int i = 0; i < 3; ++i) {
        QByteArray data;
        data.append(static_cast<char>(i));
        data.append("Test Binary Data");
        static_cast<void>(socket.sendBinaryMessage(data));
        QVERIFY2(TestWaitUtils::waitForSpyCount(binarySpy, i + 1, 10000),
                 qPrintable(QStringLiteral("第 %1 条二进制回显未按时到达，当前累计=%2")
                                .arg(i + 1)
                                .arg(binarySpy.count())));
    }

    QCOMPARE(binarySpy.count(), 3);

    static_cast<void>(socket.close());

    qDebug() << "Binary receive path verified";
}

void TestQCWebSocket::testLargeMessage()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy textSpy(&socket, &QCWebSocket::textMessageReceived);

    static_cast<void>(socket.open());
    QVERIFY2(waitForSignal(&socket, QMetaMethod::fromSignal(&QCWebSocket::connected), 10000),
             qPrintable(QStringLiteral("无法连接到本地 WebSocket 测试服务器：%1")
                            .arg(socket.errorString())));

    // 创建一个大消息（64KB）
    QString largeMessage;
    for (int i = 0; i < 1024; ++i) {
        largeMessage.append(
            QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789abcdefghijklmnopqrstuvwxyz01"));
    }
    qDebug() << "大消息大小:" << largeMessage.toUtf8().size() << "字节";

    const auto sendResult = socket.sendTextMessage(largeMessage);
    QVERIFY(sendResult.isAccepted());
    QCOMPARE(sendResult.acceptedBytes(), largeMessage.toUtf8().size());

    // 等待服务器回显（可能需要更长时间）
    QVERIFY(TestWaitUtils::waitForSpyCount(textSpy, 1, 20000));
    QCOMPARE(textSpy.count(), 1);

    QString received = textSpy.first().first().toString();
    qDebug() << "收到消息大小:" << received.size() << "字节";

    QCOMPARE(received, largeMessage);

    static_cast<void>(socket.close());

    qDebug() << "Large message echo verified";
}

// ============================================================================
// 协议测试
// ============================================================================

void TestQCWebSocket::testPingPong()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy pongSpy(&socket, &QCWebSocket::pongReceived);

    QVERIFY(socket.open().isAccepted());
    QVERIFY2(waitForSignal(&socket, QMetaMethod::fromSignal(&QCWebSocket::connected), 10000),
             qPrintable(QStringLiteral("无法连接到本地 WebSocket 测试服务器：%1")
                            .arg(socket.errorString())));

    const QByteArray payload = QByteArrayLiteral("Ping Test");
    const auto command       = socket.ping(payload);
    QVERIFY(command.isAccepted());
    QCOMPARE(command.acceptedBytes(), payload.size());
    QVERIFY(TestWaitUtils::waitForSpyCount(pongSpy, 1, 5000));
    QCOMPARE(pongSpy.first().first().toByteArray(), payload);
    QVERIFY(socket.close().isAccepted());
}

/**
 * @brief 验证过大的 Ping/Pong payload 被拒绝，不截断发送且连接状态保持不变。
 */
void TestQCWebSocket::testControlFrameCommandsRejectOversizedPayloadWithoutMutation()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QCOMPARE(socket.open().status(), QCWebSocketCommandResult::Status::Accepted);
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(socket.errorString()));

    const QByteArray oversizedPayload(126, 'x');
    const auto pingResult = socket.ping(oversizedPayload);
    QCOMPARE(pingResult.status(), QCWebSocketCommandResult::Status::InvalidArgument);
    QCOMPARE(pingResult.acceptedBytes(), 0);

    const auto pongResult = socket.pong(oversizedPayload);
    QCOMPARE(pongResult.status(), QCWebSocketCommandResult::Status::InvalidArgument);
    QCOMPARE(pongResult.acceptedBytes(), 0);

    QCOMPARE(socket.state(), QCWebSocket::State::Connected);
    QVERIFY(socket.errorString().isEmpty());
    QCOMPARE(socket.close().status(), QCWebSocketCommandResult::Status::Accepted);
}

/**
 * @brief 验证发送队列拒绝通过命令结果报告，不改变连接生命周期错误。
 */
void TestQCWebSocket::testSendCommandReportsQueueLimitWithoutConnectionError()
{
    QCWebSocketOptions options;
    QString optionError;
    QVERIFY(options.setMaxPendingSendBytes(1, &optionError));

    QCWebSocket socket{QUrl(m_testServerUrl), options};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QCOMPARE(socket.open().status(), QCWebSocketCommandResult::Status::Accepted);
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(socket.errorString()));

    const auto result = socket.sendBinaryMessage(QByteArrayLiteral("too-large"));
    QCOMPARE(result.status(), QCWebSocketCommandResult::Status::QueueLimitReached);
    QCOMPARE(result.acceptedBytes(), 0);
    QVERIFY(!result.error().isEmpty());
    QCOMPARE(socket.state(), QCWebSocket::State::Connected);
    QVERIFY(socket.errorString().isEmpty());

    QCOMPARE(socket.close().status(), QCWebSocketCommandResult::Status::Accepted);
}

void TestQCWebSocket::testCloseHandshake()
{
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};
    QSignalSpy received(&socket, &QCWebSocket::closeReceived);
    QSignalSpy errors(&socket, &QCWebSocket::errorOccurred);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);

    QVERIFY(socket.open().isAccepted());
    QVERIFY2(waitForSignal(&socket, QMetaMethod::fromSignal(&QCWebSocket::connected), 10000),
             qPrintable(QStringLiteral("无法连接到本地 WebSocket 测试服务器：%1")
                            .arg(socket.errorString())));

    const QString reason = QStringLiteral("Test Close");
    QVERIFY(socket.close(QCWebSocket::CloseCode::Normal, reason).isAccepted());
    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000));
    QCOMPARE(received.count(), 1);
    QCOMPARE(received.first().at(0).toInt(), 1000);
    QCOMPARE(received.first().at(1).toString(), reason);
    QVERIFY2(errors.isEmpty(), qPrintable(socket.errorString()));
    QCOMPARE(disconnectedSpy.count(), 1);
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
}

void TestQCWebSocket::testFragmentedMessage()
{
    // message-level 回显测试：验证“大消息收发链路”可用，但不证明 continuation frames（帧级分片）一定发生。
    QCWebSocket socket{QUrl(m_testServerUrl), QCWebSocketOptions{}};

    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy textSpy(&socket, &QCWebSocket::textMessageReceived);
    QSignalSpy binarySpy(&socket, &QCWebSocket::binaryMessageReceived);

    static_cast<void>(socket.open());

    // 验证连接
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 5000),
             qPrintable(QStringLiteral("无法连接到本地 WebSocket 测试服务器：%1")
                            .arg(socket.errorString())));

    QCOMPARE(connectedSpy.count(), 1);

    // 验证 10KB 文本消息在 echo 往返后仍保持完整。
    qDebug() << "Verifying 10KB text echo integrity";

    QByteArray largeText(10240, 'A');
    QString testMessage = QString::fromUtf8(largeText);

    textSpy.clear();
    static_cast<void>(socket.sendTextMessage(testMessage));

    // 等待回显消息
    QVERIFY(TestWaitUtils::waitForSpyCount(textSpy, 1, 10000));
    QCOMPARE(textSpy.count(), 1);

    QString receivedText = textSpy.at(0).at(0).toString();
    QCOMPARE(receivedText.size(), 10240);
    QCOMPARE(receivedText, testMessage);

    qDebug() << "10KB text echo integrity verified";

    // 验证较大二进制负载的完整往返。
    qDebug() << "Verifying 100KB binary echo integrity";

    QByteArray largeBinary(102400, 0x42); // 填充 'B' (0x42)

    binarySpy.clear();
    static_cast<void>(socket.sendBinaryMessage(largeBinary));

    // 等待回显消息
    QVERIFY(TestWaitUtils::waitForSpyCount(binarySpy, 1, 15000));
    QCOMPARE(binarySpy.count(), 1);

    QByteArray receivedBinary = binarySpy.at(0).at(0).toByteArray();
    QCOMPARE(receivedBinary.size(), 102400);
    QCOMPARE(receivedBinary, largeBinary);

    qDebug() << "100KB binary echo integrity verified";

    // 4096 字节用于覆盖常见分帧边界附近的回显完整性。
    qDebug() << "Verifying 4096-byte boundary echo";

    QByteArray boundaryBinary(4096, 0x43); // 填充 'C' (0x43)

    binarySpy.clear();
    static_cast<void>(socket.sendBinaryMessage(boundaryBinary));

    QVERIFY(TestWaitUtils::waitForSpyCount(binarySpy, 1, 10000));
    QCOMPARE(binarySpy.count(), 1);

    QByteArray receivedBoundary = binarySpy.at(0).at(0).toByteArray();
    QCOMPARE(receivedBoundary.size(), 4096);
    QCOMPARE(receivedBoundary, boundaryBinary);

    qDebug() << "4096-byte boundary echo verified";

    // 连续发送大消息，验证连接在多次往返下仍能完整交付。
    qDebug() << "Verifying repeated large-message echo";

    textSpy.clear();
    for (int i = 0; i < 3; ++i) {
        QByteArray msg(8192, 'D' + i);
        static_cast<void>(socket.sendTextMessage(QString::fromUtf8(msg)));
    }

    // 等待所有消息返回（避免固定 sleep 导致 flaky）
    const int expectedMessages = 3;
    QVERIFY2(TestWaitUtils::waitForSpyCount(textSpy, expectedMessages, 5000),
             qPrintable(QStringLiteral("WebSocket 分片/连续消息回显超时，预期=%1，实际=%2")
                            .arg(expectedMessages)
                            .arg(textSpy.count())));
    QVERIFY(textSpy.count() >= 3);

    qDebug() << "Repeated large-message echo verified, count =" << textSpy.count();

    // 关闭连接
    static_cast<void>(socket.close());

    qDebug() << "Fragmented message integrity contract verified";
}

static QString sha256Hex(const QByteArray &data)
{
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

static QByteArray generateDeterministicBytes(int len, int seed)
{
    QByteArray out;
    out.resize(qMax(0, len));
    for (int i = 0; i < out.size(); ++i) {
        out[i] = static_cast<char>((seed + i) & 0xFF);
    }
    return out;
}

static QList<int> splitParts(int totalLen, int parts)
{
    const int n    = qBound(1, parts, 128);
    const int base = totalLen / n;
    const int rem  = totalLen % n;
    QList<int> sizes;
    sizes.reserve(n);
    for (int i = 0; i < n; ++i) {
        const int size = base + ((i < rem) ? 1 : 0);
        if (size > 0) {
            sizes.append(size);
        }
    }
    return sizes;
}

void TestQCWebSocket::testFragmentedFramesReassembly()
{
    QVERIFY2(!m_evidenceArtifactsPath.isEmpty(),
             "Evidence server artifactsPath 为空，无法复核帧级证据。");

    const int totalLen   = 8192;
    const int parts      = 3;
    const int seed       = 7;
    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());

    QUrl url(m_testEvidenceServerUrl + QStringLiteral("/fragment"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("type"), QStringLiteral("binary"));
    q.addQueryItem(QStringLiteral("len"), QString::number(totalLen));
    q.addQueryItem(QStringLiteral("parts"), QString::number(parts));
    q.addQueryItem(QStringLiteral("seed"), QString::number(seed));
    q.addQueryItem(QStringLiteral("case"), caseId);
    url.setQuery(q);

    QCWebSocket socket{url, QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy binarySpy(&socket, &QCWebSocket::binaryMessageReceived);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(
                 QStringLiteral("Evidence server connect failed: %1").arg(socket.errorString())));

    QVERIFY(TestWaitUtils::waitForSpyCount(binarySpy, 1, 10000));
    QCOMPARE(binarySpy.count(), 1);

    const QByteArray received = binarySpy.at(0).at(0).toByteArray();
    QCOMPARE(received.size(), totalLen);
    const QByteArray expected = generateDeterministicBytes(totalLen, seed);
    QCOMPARE(sha256Hex(received), sha256Hex(expected));

    // 复核证据：服务端工件必须记录“确实发送了 continuation frames”。
    const auto evidence = TestWebSocketEvidenceUtils::waitFrameEventsByCase(m_evidenceArtifactsPath,
                                                                            caseId,
                                                                            parts,
                                                                            2000,
                                                                            QStringLiteral("send"));
    QVERIFY2(evidence.error.isEmpty(), qPrintable(evidence.error));
    const auto &frames = evidence.events;
    QCOMPARE(frames.size(), parts);

    const QList<int> sizes = splitParts(totalLen, parts);
    QCOMPARE(sizes.size(), parts);

    int offset = 0;
    for (int i = 0; i < frames.size(); ++i) {
        const QJsonObject obj = frames.at(i);
        const int opcode      = obj.value(QStringLiteral("opcode")).toInt(-1);
        const int fin         = obj.value(QStringLiteral("fin")).toInt(-1);
        const int payloadLen  = obj.value(QStringLiteral("payload_len")).toInt(-1);
        const QString sha     = obj.value(QStringLiteral("payload_sha256")).toString();

        QCOMPARE(payloadLen, sizes.at(i));
        const QByteArray chunk = expected.mid(offset, payloadLen);
        offset += payloadLen;
        QCOMPARE(sha, sha256Hex(chunk));

        if (i == 0) {
            QCOMPARE(opcode, 0x2); // binary
        } else {
            QCOMPARE(opcode, 0x0); // continuation
        }
        if (i == frames.size() - 1) {
            QCOMPARE(fin, 1);
        } else {
            QCOMPARE(fin, 0);
        }
    }
    QCOMPARE(offset, totalLen);

    static_cast<void>(socket.close());
    qDebug() << "Frame-level reassembly verified (len/sha256 + evidence log)";
}

void TestQCWebSocket::testPartialControlFramesReassembleIndependently()
{
    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());
    const QUrl url = TestWebSocketEvidenceUtils::buildCaseUrl(m_testEvidenceServerUrl,
                                                              QStringLiteral("/partial-control"),
                                                              caseId);
    QCWebSocket socket{url, QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy textSpy(&socket, &QCWebSocket::textMessageReceived);
    QSignalSpy pingSpy(&socket, &QCWebSocket::pingReceived);
    QSignalSpy pongSpy(&socket, &QCWebSocket::pongReceived);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(
                 QStringLiteral("Evidence server connect failed: %1").arg(socket.errorString())));
    QVERIFY(TestWaitUtils::waitForSpyCount(closeSpy, 1, 10000));

    QCOMPARE(errorSpy.count(), 0);
    QCOMPARE(pingSpy.count(), 1);
    QCOMPARE(pingSpy.first().at(0).toByteArray(), QByteArrayLiteral("partial-ping"));
    QCOMPARE(pongSpy.count(), 1);
    QCOMPARE(pongSpy.first().at(0).toByteArray(), QByteArrayLiteral("partial-pong"));
    QCOMPARE(textSpy.count(), 1);
    QCOMPARE(textSpy.first().at(0).toString(), QStringLiteral("hello"));
    QCOMPARE(closeSpy.first().at(0).toInt(), 1000);
    QCOMPARE(closeSpy.first().at(1).toString(), QStringLiteral("partial-close"));

    const auto evidence = TestWebSocketEvidenceUtils::waitFrameEventsByCase(m_evidenceArtifactsPath,
                                                                            caseId,
                                                                            2,
                                                                            2000,
                                                                            QStringLiteral("recv"));
    QVERIFY2(evidence.error.isEmpty(), qPrintable(evidence.error));
    const auto &receivedFrames = evidence.events;
    const auto pongIt = std::find_if(receivedFrames.cbegin(),
                                     receivedFrames.cend(),
                                     [](const QJsonObject &frame) {
                                         return frame.value(QStringLiteral("opcode")).toInt(-1)
                                                == 0xA;
                                     });
    QVERIFY(pongIt != receivedFrames.cend());
    QCOMPARE(pongIt->value(QStringLiteral("payload_len")).toInt(-1), 12);
    QCOMPARE(pongIt->value(QStringLiteral("payload_sha256")).toString(),
             sha256Hex(QByteArrayLiteral("partial-ping")));
}

void TestQCWebSocket::testPartialPingDoesNotAutoPongWhenDisabled()
{
    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());
    const QUrl url = TestWebSocketEvidenceUtils::buildCaseUrl(m_testEvidenceServerUrl,
                                                              QStringLiteral("/partial-control"),
                                                              caseId);
    QCWebSocketOptions options;
    options.setAutoPongEnabled(false);
    QCWebSocket socket{url, options};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy pingSpy(&socket, &QCWebSocket::pingReceived);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(
                 QStringLiteral("Evidence server connect failed: %1").arg(socket.errorString())));
    QVERIFY(TestWaitUtils::waitForSpyCount(closeSpy, 1, 10000));

    QCOMPARE(errorSpy.count(), 0);
    QCOMPARE(pingSpy.count(), 1);
    QCOMPARE(pingSpy.first().at(0).toByteArray(), QByteArrayLiteral("partial-ping"));

    const auto evidence = TestWebSocketEvidenceUtils::waitFrameEventsByCase(m_evidenceArtifactsPath,
                                                                            caseId,
                                                                            0,
                                                                            2000,
                                                                            QStringLiteral("recv"));
    QVERIFY2(evidence.error.isEmpty(), qPrintable(evidence.error));
    const auto &receivedFrames = evidence.events;
    const bool sentPong = std::any_of(receivedFrames.cbegin(),
                                      receivedFrames.cend(),
                                      [](const QJsonObject &frame) {
                                          return frame.value(QStringLiteral("opcode")).toInt(-1)
                                                 == 0xA;
                                      });
    QVERIFY(!sentPong);
}

void TestQCWebSocket::testClosingDrainsPingAndCloseInSameBatch()
{
    StalledWebSocketPeer peer;
    QVERIFY(peer.start());
    QCWebSocketOptions options;
    QVERIFY(options.setCloseHandshakeTimeout(std::chrono::seconds(10)));
    QCWebSocket socket{peer.url(), options};
    ReceiveObservationScope observationScope;
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy ping(&socket, &QCWebSocket::pingReceived);
    QSignalSpy close(&socket, &QCWebSocket::closeReceived);
    QSignalSpy disconnected(&socket, &QCWebSocket::disconnected);
    QSignalSpy errors(&socket, &QCWebSocket::errorOccurred);
    QVERIFY(socket.open().isAccepted());
    QVERIFY(TestWaitUtils::waitForSpyCount(connected, 1, 5000));
    auto *d = receiveEvidence.socket;
    QVERIFY(d != nullptr);
    QVERIFY(d->socketReadNotifier != nullptr);
    d->socketReadNotifier->setEnabled(false);
    QVERIFY(socket.close().isAccepted());
    QCOMPARE(socket.state(), QCWebSocket::State::Closing);

    const auto wire = StalledWebSocketPeer::frame(QByteArrayLiteral("closing-ping"), 9)
                      + StalledWebSocketPeer::frame(QByteArray::fromHex("03e8"), 8);
    QVERIFY(peer.sendFrames(wire));
    // 收到首个 Ping 后不再补读，关闭握手必须在该次排空中完成，不能依赖超时。
    QVERIFY(TestWaitUtils::waitUntil(
        [&] {
            static_cast<void>(d->processIncomingData());
            return ping.count() == 1;
        },
        1000));
    QCOMPARE(ping.count(), 1);
    QCOMPARE(close.count(), 1);
    QCOMPARE(close.first().first().toInt(), 1000);
    QCOMPARE(disconnected.count(), 1);
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
    QCOMPARE(errors.count(), 0);
}

void TestQCWebSocket::testEmptyClosePayloadReports1005()
{
    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());
    const QUrl url       = TestWebSocketEvidenceUtils::buildCaseUrl(m_testEvidenceServerUrl,
                                                                    QStringLiteral("/close-empty"),
                                                                    caseId);
    QCWebSocket socket{url, QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(
                 QStringLiteral("Evidence server connect failed: %1").arg(socket.errorString())));
    QVERIFY(TestWaitUtils::waitForSpyCount(closeSpy, 1, 10000));

    QCOMPARE(errorSpy.count(), 0);
    QCOMPARE(closeSpy.count(), 1);
    QCOMPARE(closeSpy.first().at(0).toInt(),
             static_cast<int>(QCWebSocket::CloseCode::NoStatusReceived));
    QVERIFY(closeSpy.first().at(1).toString().isEmpty());
}

void TestQCWebSocket::testCloseReasonTruncatesAtUtf8Boundary()
{
    QVERIFY2(!m_evidenceArtifactsPath.isEmpty(),
             "Evidence server artifactsPath 为空，无法复核 close reason wire 证据。");
    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());
    const QUrl url       = TestWebSocketEvidenceUtils::buildCaseUrl(m_testEvidenceServerUrl,
                                                                    QStringLiteral("/echo"),
                                                                    caseId);
    QCWebSocket socket{url, QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(
                 QStringLiteral("Evidence server connect failed: %1").arg(socket.errorString())));

    const QString expectedReason(121, QLatin1Char('a'));
    const QString oversizedReason = expectedReason + QChar(0x20AC) + QStringLiteral("tail");
    static_cast<void>(socket.close(QCWebSocket::CloseCode::Normal, oversizedReason));
    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000));

    const auto evidence = TestWebSocketEvidenceUtils::waitFrameEventsByCase(m_evidenceArtifactsPath,
                                                                            caseId,
                                                                            1,
                                                                            2000,
                                                                            QStringLiteral("recv"));
    QVERIFY2(evidence.error.isEmpty(), qPrintable(evidence.error));
    const auto &frames = evidence.events;
    QVERIFY(!frames.isEmpty());
    const QJsonObject closeFrame = frames.constLast();
    QCOMPARE(closeFrame.value(QStringLiteral("opcode")).toInt(-1), 0x8);
    QCOMPARE(closeFrame.value(QStringLiteral("close_code")).toInt(-1), 1000);
    QCOMPARE(closeFrame.value(QStringLiteral("close_reason")).toString(), expectedReason);
    QCOMPARE(closeFrame.value(QStringLiteral("payload_len")).toInt(-1), 123);
}

void TestQCWebSocket::testInvalidUtf8ClosesWith1007()
{
    QUrl url(m_testEvidenceServerUrl + QStringLiteral("/invalid-utf8"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("case"), QString::fromLatin1(QTest::currentTestFunction()));
    url.setQuery(query);

    QCWebSocket socket{url, QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(socket.errorString()));
    QVERIFY(TestWaitUtils::waitForSpyCount(errorSpy, 1, 10000));
    QVERIFY(socket.errorString().contains(QStringLiteral("UTF-8")));
    QVERIFY(TestWaitUtils::waitForSpyCount(closeSpy, 1, 10000));
    QCOMPARE(closeSpy.first().at(0).toInt(),
             static_cast<int>(QCWebSocket::CloseCode::InvalidPayload));
    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000));
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
}

void TestQCWebSocket::testUtf8PayloadDelivery_data()
{
    QTest::addColumn<QByteArray>("wire");
    QTest::addColumn<QString>("expectedText");
    QTest::addColumn<int>("expectedCloseCode");
    QTest::addColumn<int>("expectedClientClose");
    const auto frame = &StalledWebSocketPeer::frame;
    QTest::newRow("leading-bom-text")
        << frame(QByteArray::fromHex("efbbbf61"), 1, true) << QStringLiteral("a") << 0 << 1000;
    QTest::newRow("multibyte-fragments")
        << (frame(QByteArray::fromHex("e2"), 1, false)
            + frame(QByteArray::fromHex("82ac"), 0, true))
        << QString(QChar(0x20AC)) << 0 << 1000;
    QTest::newRow("leading-bom-close-reason")
        << frame(QByteArray::fromHex("03e9efbbbf627965"), 8, true) << QStringLiteral("bye") << 1001
        << 1001;
    QTest::newRow("invalid-text")
        << frame(QByteArray::fromHex("c328"), 1, true) << QString() << 1007 << 1007;
    QTest::newRow("invalid-close-reason")
        << frame(QByteArray::fromHex("03e8c328"), 8, true) << QString() << 1002 << 1002;
    QTest::newRow("single-close-code-byte")
        << frame(QByteArray::fromHex("03"), 8, true) << QString() << 1002 << 1002;
}

void TestQCWebSocket::testUtf8PayloadDelivery()
{
    QFETCH(QByteArray, wire);
    QFETCH(QString, expectedText);
    QFETCH(int, expectedCloseCode);
    QFETCH(int, expectedClientClose);
    StalledWebSocketPeer peer;
    QVERIFY(peer.start());
    QCWebSocket socket{peer.url(), QCWebSocketOptions{}};
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy text(&socket, &QCWebSocket::textMessageReceived);
    QSignalSpy close(&socket, &QCWebSocket::closeReceived);
    QSignalSpy errors(&socket, &QCWebSocket::errorOccurred);
    QSignalSpy disconnected(&socket, &QCWebSocket::disconnected);
    QVERIFY(socket.open().isAccepted());
    QVERIFY(TestWaitUtils::waitForSpyCount(connected, 1, 5000));
    peer.resume();
    QVERIFY(peer.sendFrames(wire));
    if (expectedCloseCode == 0) {
        QVERIFY(TestWaitUtils::waitForSpyCount(text, 1, 5000));
        QCOMPARE(text.count(), 1);
        QCOMPARE(text.first().first().toString(), expectedText);
        QVERIFY(socket.close().isAccepted());
    }
    QVERIFY(TestWaitUtils::waitForSpyCount(close, 1, 5000));
    QVERIFY(TestWaitUtils::waitForSpyCount(disconnected, 1, 5000));
    QCOMPARE(close.count(), 1);
    QCOMPARE(close.first().at(0).toInt(), expectedClientClose);
    QTRY_COMPARE_WITH_TIMEOUT(peer.receivedCloseCode, expectedClientClose, 5000);
    if (expectedCloseCode == 1001) {
        QCOMPARE(close.first().at(1).toString(), expectedText);
    }
    const bool invalidPayload = expectedCloseCode == 1002 || expectedCloseCode == 1007;
    QCOMPARE(errors.count(), invalidPayload ? 1 : 0);
    QCOMPARE(text.count(), expectedCloseCode == 0 ? 1 : 0);
    QCOMPARE(disconnected.count(), 1);
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
}

void TestQCWebSocket::testFrameLimitClosesWith1009()
{
    QUrl url(m_testEvidenceServerUrl + QStringLiteral("/payload"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("type"), QStringLiteral("binary"));
    query.addQueryItem(QStringLiteral("len"), QStringLiteral("8"));
    query.addQueryItem(QStringLiteral("case"), QString::fromLatin1(QTest::currentTestFunction()));
    url.setQuery(query);

    QCWebSocketOptions options;
    QVERIFY(options.setMaxFrameBytes(4));
    QCWebSocket socket{url, options};
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);

    static_cast<void>(socket.open());
    QVERIFY(TestWaitUtils::waitForSpyCount(errorSpy, 1, 10000));
    QVERIFY(socket.errorString().contains(QStringLiteral("frame")));
    QVERIFY(TestWaitUtils::waitForSpyCount(closeSpy, 1, 10000));
    QCOMPARE(closeSpy.first().at(0).toInt(),
             static_cast<int>(QCWebSocket::CloseCode::MessageTooBig));
    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000));
}

void TestQCWebSocket::testMessageLimitClosesWith1009()
{
    QUrl url(m_testEvidenceServerUrl + QStringLiteral("/fragment"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("type"), QStringLiteral("binary"));
    query.addQueryItem(QStringLiteral("len"), QStringLiteral("12"));
    query.addQueryItem(QStringLiteral("parts"), QStringLiteral("3"));
    query.addQueryItem(QStringLiteral("case"), QString::fromLatin1(QTest::currentTestFunction()));
    url.setQuery(query);

    QCWebSocketOptions options;
    QVERIFY(options.setMaxFrameBytes(4));
    QVERIFY(options.setMaxMessageBytes(8));
    QCWebSocket socket{url, options};
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);

    static_cast<void>(socket.open());
    QVERIFY(TestWaitUtils::waitForSpyCount(errorSpy, 1, 10000));
    QVERIFY(socket.errorString().contains(QStringLiteral("message")));
    QVERIFY(TestWaitUtils::waitForSpyCount(closeSpy, 1, 10000));
    QCOMPARE(closeSpy.first().at(0).toInt(),
             static_cast<int>(QCWebSocket::CloseCode::MessageTooBig));
    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000));
}

void TestQCWebSocket::testReceiveBufferLimitClosesWith1009()
{
    QUrl url(m_testEvidenceServerUrl + QStringLiteral("/fragment"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("type"), QStringLiteral("binary"));
    query.addQueryItem(QStringLiteral("len"), QStringLiteral("12"));
    query.addQueryItem(QStringLiteral("parts"), QStringLiteral("3"));
    query.addQueryItem(QStringLiteral("case"), QString::fromLatin1(QTest::currentTestFunction()));
    url.setQuery(query);

    QCWebSocketOptions options;
    QVERIFY(options.setMaxFrameBytes(4));
    QVERIFY(options.setMaxMessageBytes(16));
    QVERIFY(options.setMaxReceiveBufferBytes(8));
    QCWebSocket socket{url, options};
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);

    static_cast<void>(socket.open());
    QVERIFY(TestWaitUtils::waitForSpyCount(errorSpy, 1, 10000));
    QVERIFY(socket.errorString().contains(QStringLiteral("receive buffer")));
    QVERIFY(TestWaitUtils::waitForSpyCount(closeSpy, 1, 10000));
    QCOMPARE(closeSpy.first().at(0).toInt(),
             static_cast<int>(QCWebSocket::CloseCode::MessageTooBig));
    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000));
}

void TestQCWebSocket::testCloseHandshakeTimeout()
{
    QUrl url(m_testEvidenceServerUrl + QStringLiteral("/ignore-close"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("case"), QString::fromLatin1(QTest::currentTestFunction()));
    url.setQuery(query);

    QCWebSocketOptions options;
    QVERIFY(options.setCloseHandshakeTimeout(std::chrono::milliseconds{100}));
    QCWebSocket socket{url, options};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(socket.errorString()));

    QElapsedTimer elapsed;
    elapsed.start();
    QVERIFY(socket.close(QCWebSocket::CloseCode::Normal, QStringLiteral("Test Close")).isAccepted());
    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 3000));
    QCOMPARE(disconnectedSpy.count(), 1);
    QVERIFY(elapsed.elapsed() >= 50);
    QVERIFY(elapsed.elapsed() < 3000);
    QCOMPARE(closeSpy.count(), 0);
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
}

void TestQCWebSocket::testReconnectAfterRemoteClose()
{
    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());
    QUrl url(m_testEvidenceServerUrl + QStringLiteral("/close-once"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("case"), caseId);
    url.setQuery(query);

    QCWebSocketReconnectPolicy reconnectPolicy;
    const auto applied = QCWebSocketReconnectPolicy::UpdateResult::Applied;
    QCOMPARE(reconnectPolicy.setMaxRetries(1), applied);
    QCOMPARE(reconnectPolicy.setInitialDelay(std::chrono::milliseconds{50}), applied);
    QCOMPARE(reconnectPolicy.setMaxDelay(std::chrono::milliseconds{50}), applied);
    QCOMPARE(reconnectPolicy.setBackoffMultiplier(1.0), applied);
    reconnectPolicy.setRetriableCloseCodes({QCWebSocket::CloseCode::GoingAway});

    QCWebSocketOptions options;
    options.setReconnectPolicy(reconnectPolicy);
    QCWebSocket socket{url, options};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy reconnectSpy(&socket, &QCWebSocket::reconnectAttempt);
    QSignalSpy textSpy(&socket, &QCWebSocket::textMessageReceived);
    bool reconnectStartedFromUnconnected = false;
    QObject::connect(&socket,
                     &QCWebSocket::reconnectAttempt,
                     &socket,
                     [&socket, &reconnectStartedFromUnconnected]() {
                         reconnectStartedFromUnconnected = socket.state()
                                                           == QCWebSocket::State::Unconnected;
                     });

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(socket.errorString()));
    QVERIFY(TestWaitUtils::waitForSpyCount(reconnectSpy, 1, 10000));
    QVERIFY(reconnectStartedFromUnconnected);
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 2, 10000),
             qPrintable(socket.errorString()));

    const QString message = QStringLiteral("reconnected-echo");
    const auto sendResult = socket.sendTextMessage(message);
    QVERIFY(sendResult.isAccepted());
    QCOMPARE(sendResult.acceptedBytes(), message.toUtf8().size());
    QVERIFY(TestWaitUtils::waitForSpyCount(textSpy, 1, 10000));
    QCOMPARE(textSpy.first().at(0).toString(), message);

    static_cast<void>(socket.close());
}

void TestQCWebSocket::testAbortCancelsReconnect_data()
{
    QTest::addColumn<bool>("duringReconnect");
    QTest::newRow("connected") << false;
    QTest::newRow("from-reconnectAttempt") << true;
}

void TestQCWebSocket::testAbortCancelsReconnect()
{
    QFETCH(bool, duringReconnect);
    const QString caseId = QStringLiteral("abort-%1")
                               .arg(QString::fromLatin1(QTest::currentDataTag()));
    const QUrl url = TestWebSocketEvidenceUtils::buildCaseUrl(m_testEvidenceServerUrl,
                                                              duringReconnect
                                                                  ? QStringLiteral("/close-once")
                                                                  : QStringLiteral("/echo"),
                                                              caseId);
    auto policy    = QCWebSocketReconnectPolicy::standardReconnect();
    constexpr std::chrono::milliseconds delay{80};
    const auto applied = QCWebSocketReconnectPolicy::UpdateResult::Applied;
    QCOMPARE(policy.setInitialDelay(delay), applied);
    QCOMPARE(policy.setMaxRetries(1), applied);
    QCWebSocketOptions options;
    options.setReconnectPolicy(policy);
    QCWebSocket socket(url, options);
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy disconnected(&socket, &QCWebSocket::disconnected);
    QSignalSpy reconnect(&socket, &QCWebSocket::reconnectAttempt);
    if (duringReconnect) {
        connect(&socket, &QCWebSocket::reconnectAttempt, &socket, [&]() { socket.abort(); });
    }
    QVERIFY(socket.open().isAccepted());
    QTRY_COMPARE_WITH_TIMEOUT(connected.count(), 1, 2000);
    if (duringReconnect) {
        QTRY_COMPARE_WITH_TIMEOUT(reconnect.count(), 1, 2000);
    } else {
        socket.abort();
    }
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
    QVERIFY(!TestWaitUtils::waitForSpyCount(connected, 2, 3 * delay.count()));
    socket.abort();
    QCOMPARE(disconnected.count(), 1);
    const auto handshakes = TestWebSocketEvidenceUtils::waitCaseEvents(m_evidenceArtifactsPath,
                                                                       caseId,
                                                                       QStringLiteral(
                                                                           "handshake_ok"),
                                                                       1,
                                                                       2000);
    QVERIFY2(handshakes.error.isEmpty(), qPrintable(handshakes.error));
    QCOMPARE(handshakes.events.size(), 1);
    QVERIFY(socket.open().isAccepted());
    QTRY_COMPARE_WITH_TIMEOUT(connected.count(), 2, 2000);
}

void TestQCWebSocket::testReconnectPolicyBounds_data()
{
    QTest::addColumn<long long>("invalidDelay");
    QTest::addColumn<double>("invalidMultiplier");
    QTest::newRow("negative-and-nan") << -1LL << std::numeric_limits<double>::quiet_NaN();
    QTest::newRow("too-large-and-infinite")
        << (1LL + std::numeric_limits<int>::max()) << std::numeric_limits<double>::infinity();
    QTest::newRow("negative-multiplier") << -1LL << -0.5;
}

void TestQCWebSocket::testReconnectPolicyBounds()
{
    QFETCH(long long, invalidDelay);
    QFETCH(double, invalidMultiplier);
    using namespace std::chrono_literals;
    const auto maxTimerDelay = std::chrono::milliseconds{std::numeric_limits<int>::max()};
    auto policy              = QCWebSocketReconnectPolicy::standardReconnect();
    using UpdateResult       = QCWebSocketReconnectPolicy::UpdateResult;
    QCOMPARE(policy.setMaxRetries(-1), UpdateResult::InvalidArgument);
    QCOMPARE(policy.setInitialDelay(std::chrono::milliseconds{invalidDelay}),
             UpdateResult::InvalidArgument);
    QCOMPARE(policy.setMaxDelay(std::chrono::milliseconds{invalidDelay}),
             UpdateResult::InvalidArgument);
    QCOMPARE(policy.setBackoffMultiplier(invalidMultiplier), UpdateResult::InvalidArgument);
    QCOMPARE(policy.maxRetries(), 3);
    QCOMPARE(policy.initialDelay(), 1000ms);
    QCOMPARE(policy.maxDelay(), 30000ms);
    QCOMPARE(policy.backoffMultiplier(), 2.0);
    QVERIFY(!policy.shouldRetry(QCWebSocket::CloseCode::GoingAway, 0));
    QVERIFY(!policy.shouldRetry(QCWebSocket::CloseCode::GoingAway, -1));
    QCOMPARE(policy.delayForAttempt(0), 0ms);
    QCOMPARE(policy.delayForAttempt(1), 1000ms);
    QCOMPARE(policy.delayForAttempt(3), 4000ms);
    QCOMPARE(policy.delayForAttempt(std::numeric_limits<int>::max()), 30000ms);
    QCOMPARE(QCWebSocketReconnectPolicy::aggressiveReconnect().delayForAttempt(3), 1125ms);
    QCOMPARE(policy.setMaxDelay(maxTimerDelay), UpdateResult::Applied);
    QCOMPARE(policy.setInitialDelay(maxTimerDelay), UpdateResult::Applied);
    QCOMPARE(policy.setBackoffMultiplier(0.0), UpdateResult::Applied);
    QCOMPARE(policy.delayForAttempt(1), maxTimerDelay);
    QCOMPARE(policy.delayForAttempt(2), 0ms);
    QCOMPARE(policy.setInitialDelay(0ms), UpdateResult::Applied);
    QCOMPARE(policy.setBackoffMultiplier(2.0), UpdateResult::Applied);
    QCOMPARE(policy.delayForAttempt(std::numeric_limits<int>::max()), 0ms);
}

// ============================================================================
// 错误处理
// ============================================================================

void TestQCWebSocket::testConnectionRefused()
{
    // 连接到一个拒绝连接的端口（避免固定端口假设；使用临时端口并立即释放）
    QTcpServer portPicker;
    QVERIFY2(portPicker.listen(QHostAddress::LocalHost, 0),
             "无法绑定本机端口用于生成确定性 connection-refused 场景");
    const quint16 port = portPicker.serverPort();
    portPicker.close();

    QCWebSocket socket{QUrl(QStringLiteral("ws://127.0.0.1:%1").arg(port)), QCWebSocketOptions{}};
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);

    static_cast<void>(socket.open());

    // 等待错误信号
    QVERIFY(TestWaitUtils::waitForSpyCount(errorSpy, 1, 10000));
    QVERIFY(errorSpy.count() >= 1);
    QVERIFY(!socket.errorString().isEmpty());

    qDebug() << "错误信息:" << socket.errorString();
    qDebug() << "Connection-refused error path verified";
}

void TestQCWebSocket::testSslError()
{
    // 默认安全配置必须拒绝未被信任的自签名证书。
    qDebug() << "Verifying default rejection of self-signed certificate";

    QCWebSocket socket{QUrl(m_testWssServerUrl), QCWebSocketOptions{}};
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);
    QSignalSpy sslErrorSpy(&socket, &QCWebSocket::sslErrorsDetailed);

    static_cast<void>(socket.open());

    QVERIFY2(TestWaitUtils::waitForSpyCount(errorSpy, 1, 15000),
             qPrintable(
                 QStringLiteral(
                     "预期应拒绝自签名证书（未配置 CA），但未观察到 errorOccurred。当前错误=%1")
                     .arg(socket.errorString())));

    qDebug() << "SSL 错误已检测:" << socket.errorString();

    // 可能不会触发 sslErrorsDetailed（取决于 libcurl 版本和 SSL 后端）
    if (sslErrorSpy.count() > 0) {
        const QStringList errors = sslErrorSpy.at(0).at(0).toStringList();
        qDebug() << "详细 SSL 错误:" << errors;
        QVERIFY(!errors.isEmpty());
    }

    qDebug() << "Default TLS policy rejected self-signed certificate";

    // 显式配置信任 CA 后，连接应恢复成功。
    qDebug() << "Verifying connection succeeds after CA is configured";

    QCWebSocket socket2{QUrl(m_testWssServerUrl), QCWebSocketOptions{}};
    QCNetworkSslConfig sslConfig;
    sslConfig.setCaCertPath(m_caCertPath);
    QCWebSocketOptions options2 = socket2.options();
    options2.setSslConfig(sslConfig);
    QVERIFY(socket2.setOptions(options2));

    QSignalSpy connectedSpy(&socket2, &QCWebSocket::connected);

    static_cast<void>(socket2.open());

    // 等待连接（可能需要较长时间）
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 15000),
             qPrintable(QStringLiteral("预期配置 CA 后应连接成功，caCertPath=%1，错误=%2")
                            .arg(m_caCertPath, socket2.errorString())));

    qDebug() << "Connection succeeded after CA configuration";
    QCOMPARE(connectedSpy.count(), 1);
    static_cast<void>(socket2.close());

    qDebug() << "TLS validation path verified";
}

void TestQCWebSocket::testSslVerifyInfoFailurePreservesCurlError()
{
    QCWebSocket baseline{QUrl(m_testWssServerUrl), QCWebSocketOptions{}};
    QSignalSpy baselineErrorSpy(&baseline, &QCWebSocket::errorOccurred);
    static_cast<void>(baseline.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(baselineErrorSpy, 1, 15000),
             qPrintable(QStringLiteral("基线 TLS 失败未发生：%1").arg(baseline.errorString())));
    const QString expectedCurlError = baseline.errorString();
    QVERIFY(!expectedCurlError.isEmpty());

    const QByteArray previousFailure = qgetenv("QCURL_TEST_FORCE_GETINFO_ERROR");
    const auto restoreFailure        = qScopeGuard([previousFailure]() {
        if (previousFailure.isEmpty()) {
            qunsetenv("QCURL_TEST_FORCE_GETINFO_ERROR");
        } else {
            qputenv("QCURL_TEST_FORCE_GETINFO_ERROR", previousFailure);
        }
    });
    Q_UNUSED(restoreFailure);
    qputenv("QCURL_TEST_FORCE_GETINFO_ERROR", "CURLINFO_SSL_VERIFYRESULT");

    QCWebSocket socket{QUrl(m_testWssServerUrl), QCWebSocketOptions{}};
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);
    QSignalSpy sslErrorSpy(&socket, &QCWebSocket::sslErrorsDetailed);
    static_cast<void>(socket.open());

    QVERIFY2(TestWaitUtils::waitForSpyCount(errorSpy, 1, 15000),
             qPrintable(QStringLiteral("注入 getinfo 失败后未发生 TLS 错误：%1")
                            .arg(socket.errorString())));
    QCOMPARE(socket.errorString(), expectedCurlError);
    QVERIFY(!sslErrorSpy.isEmpty());

    const QStringList diagnostics = sslErrorSpy.first().at(0).toStringList();
    QVERIFY(diagnostics.contains(
        QStringLiteral("Detailed SSL verification diagnostics are unavailable")));
    for (const QString &diagnostic : diagnostics) {
        QVERIFY(!diagnostic.contains(QStringLiteral("SSL verification result code:")));
    }
}

void TestQCWebSocket::testServerClosedConnection()
{
    QVERIFY2(!m_evidenceArtifactsPath.isEmpty(),
             "Evidence server artifactsPath 为空，无法复核 close 证据。");

    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());
    QUrl url(m_testEvidenceServerUrl + QStringLiteral("/close"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("code"), QStringLiteral("1001"));
    q.addQueryItem(QStringLiteral("reason"), QStringLiteral("bye"));
    q.addQueryItem(QStringLiteral("case"), caseId);
    url.setQuery(q);

    QCWebSocket socket{url, QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(
                 QStringLiteral("Evidence server connect failed: %1").arg(socket.errorString())));

    // server-initiated close：服务端发送 close(code/reason) 并断开；禁止用 abort() 伪装。
    QVERIFY(TestWaitUtils::waitForSpyCount(closeSpy, 1, 10000));
    QCOMPARE(closeSpy.count(), 1);
    QCOMPARE(closeSpy.at(0).at(0).toInt(), static_cast<int>(QCWebSocket::CloseCode::GoingAway));
    QCOMPARE(closeSpy.at(0).at(1).toString(), QStringLiteral("bye"));

    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000));
    QCOMPARE(disconnectedSpy.count(), 1);
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);

    // 允许实现差异：close 期间不应出现 error；若出现则输出用于定位。
    if (errorSpy.count() > 0) {
        qWarning() << "Unexpected error during server close:" << socket.errorString();
    }

    const auto evidence = TestWebSocketEvidenceUtils::waitFrameEventsByCase(m_evidenceArtifactsPath,
                                                                            caseId,
                                                                            1,
                                                                            2000,
                                                                            QStringLiteral("send"));
    QVERIFY2(evidence.error.isEmpty(), qPrintable(evidence.error));
    const auto &frames = evidence.events;
    QVERIFY2(!frames.isEmpty(), "未在 evidence 工件中找到 close 帧记录。");
    const QJsonObject last = frames.last();
    QCOMPARE(last.value(QStringLiteral("opcode")).toInt(-1), 0x8);
    QCOMPARE(last.value(QStringLiteral("close_code")).toInt(-1), 1001);
    QCOMPARE(last.value(QStringLiteral("close_reason")).toString(), QStringLiteral("bye"));

    qDebug() << "Server-driven close path verified";
}

void TestQCWebSocket::testServerClosedWithCustomCloseCode()
{
    QVERIFY2(!m_evidenceArtifactsPath.isEmpty(),
             "Evidence server artifactsPath 为空，无法复核 close 证据。");

    const QString caseId = QString::fromLatin1(QTest::currentTestFunction());
    QUrl url(m_testEvidenceServerUrl + QStringLiteral("/close"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("code"), QStringLiteral("3001"));
    q.addQueryItem(QStringLiteral("reason"), QStringLiteral("custom"));
    q.addQueryItem(QStringLiteral("case"), caseId);
    url.setQuery(q);

    QCWebSocketOptions options;
    options.setReconnectPolicy(QCWebSocketReconnectPolicy::standardReconnect());
    QCWebSocket socket{url, options};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);
    QSignalSpy reconnectSpy(&socket, &QCWebSocket::reconnectAttempt);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(
                 QStringLiteral("Evidence server connect failed: %1").arg(socket.errorString())));

    QVERIFY(TestWaitUtils::waitForSpyCount(closeSpy, 1, 10000));
    QCOMPARE(closeSpy.at(0).at(0).toInt(), 3001);
    QCOMPARE(closeSpy.at(0).at(1).toString(), QStringLiteral("custom"));

    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000));
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
    QCOMPARE(reconnectSpy.count(), 0);

    const auto evidence = TestWebSocketEvidenceUtils::waitFrameEventsByCase(m_evidenceArtifactsPath,
                                                                            caseId,
                                                                            1,
                                                                            2000,
                                                                            QStringLiteral("send"));
    QVERIFY2(evidence.error.isEmpty(), qPrintable(evidence.error));
    const auto &frames = evidence.events;
    QVERIFY2(!frames.isEmpty(), "未在 evidence 工件中找到 custom close 帧记录。");
    QCOMPARE(frames.last().value(QStringLiteral("close_code")).toInt(-1), 3001);
}

void TestQCWebSocket::testRegisteredCloseCodes_data()
{
    QTest::addColumn<int>("code");
    QTest::addColumn<bool>("remote");
    QTest::newRow("recv-1013") << 1013 << true;
    QTest::newRow("recv-1014") << 1014 << true;
    QTest::newRow("send-1013") << 1013 << false;
    QTest::newRow("send-1014") << 1014 << false;
}

void TestQCWebSocket::testRegisteredCloseCodes()
{
    QFETCH(int, code);
    QFETCH(bool, remote);
    const QString caseId = QStringLiteral("registered-%1")
                               .arg(QString::fromLatin1(QTest::currentDataTag()));
    QUrl url = TestWebSocketEvidenceUtils::buildCaseUrl(m_testEvidenceServerUrl,
                                                        remote ? QStringLiteral("/close")
                                                               : QStringLiteral("/echo"),
                                                        caseId);
    QUrlQuery query(url);
    query.addQueryItem(QStringLiteral("code"), QString::number(code));
    url.setQuery(query);

    QCWebSocket socket(url, QCWebSocketOptions{});
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy close(&socket, &QCWebSocket::closeReceived);
    QSignalSpy disconnected(&socket, &QCWebSocket::disconnected);
    QSignalSpy errors(&socket, &QCWebSocket::errorOccurred);
    QVERIFY(socket.open().isAccepted());
    QTRY_COMPARE_WITH_TIMEOUT(connected.count(), 1, 2000);
    if (!remote) {
        QVERIFY(socket.close(static_cast<QCWebSocket::CloseCode>(code)).isAccepted());
    }
    QTRY_COMPARE_WITH_TIMEOUT(disconnected.count(), 1, 2000);
    QVERIFY2(errors.isEmpty(), qPrintable(socket.errorString()));
    QCOMPARE(close.count(), 1);
    QCOMPARE(close.first().at(0).toInt(), code);
    const auto evidence = TestWebSocketEvidenceUtils::waitFrameEventsByCase(m_evidenceArtifactsPath,
                                                                            caseId,
                                                                            1,
                                                                            2000,
                                                                            QStringLiteral("recv"));
    QVERIFY2(evidence.error.isEmpty(), qPrintable(evidence.error));
    const auto &frames = evidence.events;
    QCOMPARE(frames.size(), 1);
    QCOMPARE(frames.first().value(QStringLiteral("opcode")).toInt(), 8);
    QCOMPARE(frames.first().value(QStringLiteral("close_code")).toInt(), code);
}

void TestQCWebSocket::testServerClosedWithReservedCloseCode_data()
{
    QTest::addColumn<QString>("code");
    QTest::newRow("no-status") << QStringLiteral("1005");
    QTest::newRow("abnormal") << QStringLiteral("1006");
    QTest::newRow("tls-handshake") << QStringLiteral("1015");
}

void TestQCWebSocket::testServerClosedWithReservedCloseCode()
{
    QFETCH(QString, code);
    const QString caseId = QStringLiteral("reserved-%1").arg(code);
    QUrl url(m_testEvidenceServerUrl + QStringLiteral("/close"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("code"), code);
    q.addQueryItem(QStringLiteral("reason"), QStringLiteral("reserved"));
    q.addQueryItem(QStringLiteral("case"), caseId);
    url.setQuery(q);

    QCWebSocket socket{url, QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy closeSpy(&socket, &QCWebSocket::closeReceived);
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);
    QSignalSpy disconnectedSpy(&socket, &QCWebSocket::disconnected);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(
                 QStringLiteral("Evidence server connect failed: %1").arg(socket.errorString())));

    QVERIFY(TestWaitUtils::waitForSpyCount(errorSpy, 1, 10000));
    QCOMPARE(closeSpy.count(), 0);
    const QString observedError = errorSpy.first().at(0).toString();
    QVERIFY2(observedError.contains(code),
             qPrintable(QStringLiteral("未观察到保留 close code 诊断，signal=%1 current=%2")
                            .arg(observedError, socket.errorString())));
    QVERIFY(TestWaitUtils::waitForSpyCount(disconnectedSpy, 1, 10000));
    QCOMPARE(socket.state(), QCWebSocket::State::Closed);
}

void TestQCWebSocket::testRejectReservedCloseCodeOnSend()
{
    QCWebSocket socket{QUrl(m_testEvidenceServerUrl), QCWebSocketOptions{}};
    QSignalSpy connectedSpy(&socket, &QCWebSocket::connected);
    QSignalSpy errorSpy(&socket, &QCWebSocket::errorOccurred);

    static_cast<void>(socket.open());
    QVERIFY2(TestWaitUtils::waitForSpyCount(connectedSpy, 1, 10000),
             qPrintable(
                 QStringLiteral("Evidence server connect failed: %1").arg(socket.errorString())));

    const QList<int> invalidCodes{-1, 0, 999, 1004, 1005, 1006, 1015, 1016, 2999, 5000, 65535};
    for (const int code : invalidCodes) {
        const auto result = socket.close(static_cast<QCWebSocket::CloseCode>(code),
                                         QStringLiteral("invalid"));
        QCOMPARE(result.status(), QCWebSocketCommandResult::Status::InvalidArgument);
        QCOMPARE(result.acceptedBytes(), 0);
        QVERIFY2(result.error().contains(QString::number(code)),
                 qPrintable(QStringLiteral("close code %1 缺少结果诊断").arg(code)));
        QCOMPARE(socket.state(), QCWebSocket::State::Connected);
        QVERIFY(socket.errorString().isEmpty());
    }
    QCOMPARE(errorSpy.count(), 0);

    socket.abort();
}

// ============================================================================
// 辅助方法
// ============================================================================

bool TestQCWebSocket::waitForSignal(QObject *obj, const QMetaMethod &signal, int timeout)
{
    if (!obj) {
        return false;
    }

    // 抗竞态：connected/disconnected/errorOccurred 属于“可由状态反推”的信号，
    // 若信号在 waitForSignal 调用前已触发，QSignalSpy 后置创建会造成假阴性。
    if (auto *socket = qobject_cast<QCWebSocket *>(obj)) {
        if (signal == QMetaMethod::fromSignal(&QCWebSocket::connected)) {
            if (socket->state() == QCWebSocket::State::Connected) {
                return true;
            }
        } else if (signal == QMetaMethod::fromSignal(&QCWebSocket::disconnected)) {
            if (socket->state() == QCWebSocket::State::Closed) {
                return true;
            }
        } else if (signal == QMetaMethod::fromSignal(&QCWebSocket::errorOccurred)) {
            if (!socket->errorString().isEmpty()) {
                return true;
            }
        }
    }

    QSignalSpy spy(obj, signal);
    return TestWaitUtils::waitForSpyCount(spy, 1, timeout);
}

QTEST_MAIN(TestQCWebSocket)
#include "tst_QCWebSocket.moc"
