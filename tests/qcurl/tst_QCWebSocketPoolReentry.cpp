#include "QCWebSocket.h"
#include "QCWebSocketPool.h"
#include "QCWebSocketTestServer.h"
#include "QCWebSocket_p.h"

#include <QElapsedTimer>
#include <QPointer>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTimer>
#include <QtTest>

#include <memory>
#include <utility>

using namespace QCurl;

class tst_QCWebSocketPoolReentry : public QObject
{
    Q_OBJECT

public:
    tst_QCWebSocketPoolReentry() = default;

private:
    Q_DISABLE_COPY_MOVE(tst_QCWebSocketPoolReentry)

private Q_SLOTS:
    void initTestCase();
    void failureContinuationClearsPool_data();
    void failureContinuationClearsPool();
    void failureReleasesCapacityBeforeContinuation();
    void cancelledAcquireReleasesCapacity();
    void terminalPaths_data();
    void terminalPaths();
    void bulkClearPreservesNewConnections();
    void successContinuationInvalidatesLease_data();
    void successContinuationInvalidatesLease();
    void successContinuationReturnsIdleConnection();
    void continuationDestroysOwner_data();
    void continuationDestroysOwner();
    void preWarmContinuation_data();
    void preWarmContinuation();
    void lateNotificationsKeepReplacementAndOtherUrl();
    void idleCleanupRechecksCandidates_data();
    void idleCleanupRechecksCandidates();
    void keepAliveSendFailureKeepsOtherConnections();
    void keepAliveExpiryRechecksCandidates_data();
    void keepAliveExpiryRechecksCandidates();
    void keepAliveSkippedPingHasNoDeadline_data();
    void keepAliveSkippedPingHasNoDeadline();
    void keepAlivePongAppliesToCurrentIdleCycle_data();
    void keepAlivePongAppliesToCurrentIdleCycle();
    void maintenanceCloseDestroysOwner_data();
    void maintenanceCloseDestroysOwner();

private:
    static void acquireIdle(QCWebSocketPool &pool, const QUrl &url);
    static void acquireIdlePair(QCWebSocketPool &pool, const QUrl &url, QCWebSocket **second);
    static void verifyEcho(QCWebSocket *socket);
    static void stopMaintenanceTimers(QCWebSocketPool &pool);
    QCWebSocketTestServer m_server;
};

void tst_QCWebSocketPoolReentry::initTestCase()
{
    QVERIFY2(m_server.start(QCWebSocketTestServer::Mode::Ws), qPrintable(m_server.skipReason()));
}

void tst_QCWebSocketPoolReentry::failureContinuationClearsPool_data()
{
    QTest::addColumn<bool>("all");
    QTest::newRow("url") << false;
    QTest::newRow("all") << true;
}

void tst_QCWebSocketPoolReentry::failureContinuationClearsPool()
{
    QFETCH(bool, all);
    // 动态保留端口并关闭监听，使用真实本地拒绝连接路径。
    QTcpServer reservation;
    QVERIFY(reservation.listen(QHostAddress::LocalHost, 0));
    const QUrl url(QStringLiteral("ws://127.0.0.1:%1/failure").arg(reservation.serverPort()));
    reservation.close();
    QCWebSocketPool pool;
    int calls         = 0;
    auto future       = pool.acquire(url);
    auto continuation = future.then([&](QCWebSocketAcquireResult result) {
        ++calls;
        const int before = pool.statistics().totalConnections();
        QString error;
        const bool cleared = pool.clearPool(all ? QUrl() : url, &error);
        QCOMPARE(result.status(), QCWebSocketAcquireResult::Status::ConnectionFailed);
        QCOMPARE(before, 0);
        QVERIFY2(cleared, qPrintable(error));
        QCOMPARE(pool.statistics().totalConnections(), 0);
    });
    QTRY_VERIFY_WITH_TIMEOUT(continuation.isFinished(), 10000);
    QCOMPARE(calls, 1);
    QCOMPARE(future.resultCount(), 1);
}

void tst_QCWebSocketPoolReentry::failureReleasesCapacityBeforeContinuation()
{
    QTcpServer reservation;
    QVERIFY(reservation.listen(QHostAddress::LocalHost, 0));
    const QUrl url(QStringLiteral("ws://127.0.0.1:%1/failure").arg(reservation.serverPort()));
    reservation.close();
    QCWebSocketPoolConfig config;
    config.setMaxPoolSize(1);
    config.setMinIdleConnections(0);
    config.setMaxTotalConnections(1);
    QCWebSocketPool pool(config);
    QCOMPARE(pool.config().maxPoolSize(), 1);
    QCOMPARE(pool.config().minIdleConnections(), 0);
    QCOMPARE(pool.config().maxTotalConnections(), 1);
    auto first = pool.acquire(url);
    QFuture<QCWebSocketAcquireResult> second;
    auto continuation = first.then([&](QCWebSocketAcquireResult result) {
        QCOMPARE(result.status(), QCWebSocketAcquireResult::Status::ConnectionFailed);
        QCOMPARE(pool.statistics(url).totalConnections(), 0);
        second = pool.acquire(url);
        QVERIFY(!second.isFinished());
        QCOMPARE(pool.statistics(url).totalConnections(), 1);
    });
    QTRY_VERIFY(continuation.isFinished());
    QTRY_VERIFY(second.isFinished());
    QCOMPARE(second.result().status(), QCWebSocketAcquireResult::Status::ConnectionFailed);
    QCOMPARE(second.resultCount(), 1);
    QCOMPARE(first.resultCount(), 1);
    QCOMPARE(pool.statistics().totalConnections(), 0);
}

void tst_QCWebSocketPoolReentry::cancelledAcquireReleasesCapacity()
{
    QCWebSocketPoolConfig config;
    config.setMinIdleConnections(0);
    config.setMaxPoolSize(1);
    config.setMaxTotalConnections(1);
    QCWebSocketPool pool(config);
    QCOMPARE(pool.config().minIdleConnections(), 0);
    QCOMPARE(pool.config().maxPoolSize(), 1);
    QCOMPARE(pool.config().maxTotalConnections(), 1);

    QSignalSpy created(&pool, &QCWebSocketPool::connectionCreated);
    auto first = pool.acquire(QUrl(m_server.urlWithPath("/echo?case=cancel")));
    QVERIFY(!first.isFinished());
    QCOMPARE(pool.statistics().activeConnections(), 1);
    first.cancel();
    QTRY_VERIFY(first.isFinished());
    QVERIFY(first.isCanceled());
    QCOMPARE(first.resultCount(), 0);
    QCOMPARE(pool.statistics().activeConnections(), 0);
    QCOMPARE(pool.statistics().idleConnections(), 0);
    QCOMPARE(pool.statistics().totalConnections(), 0);
    QCOMPARE(created.count(), 0);

    const QUrl other(m_server.urlWithPath("/echo?case=after-cancel"));
    auto second = pool.acquire(other);
    QTRY_VERIFY(second.isFinished());
    QVERIFY(second.result().isSuccess());
    QCOMPARE(created.count(), 1);
    QCOMPARE(created.first().first().toUrl(), other);
}

void tst_QCWebSocketPoolReentry::terminalPaths_data()
{
    QTest::addColumn<QString>("cause");
    QTest::newRow("timeout") << QStringLiteral("timeout");
    QTest::newRow("disconnect") << QStringLiteral("disconnect");
    QTest::newRow("destroyed") << QStringLiteral("destroyed");
}

void tst_QCWebSocketPoolReentry::terminalPaths()
{
    QFETCH(QString, cause);
    QTcpServer stalled;
    QVERIFY(stalled.listen(QHostAddress::LocalHost, 0));
    const QUrl url(QStringLiteral("ws://127.0.0.1:%1/stall").arg(stalled.serverPort()));
    QCWebSocketPool pool;
    auto future        = pool.acquire(url);
    const auto sockets = pool.findChildren<QCWebSocket *>();
    QCOMPARE(sockets.size(), 1);
    QPointer<QCWebSocket> socket(sockets.first());
    int calls         = 0;
    auto continuation = future.then([&](QCWebSocketAcquireResult result) {
        ++calls;
        QCOMPARE(result.status(), QCWebSocketAcquireResult::Status::ConnectionFailed);
        QCOMPARE(pool.statistics(url).totalConnections(), 0);
        QVERIFY(!pool.contains(url));
        QString error;
        QVERIFY2(pool.clearPool(url, &error), qPrintable(error));
    });
    if (cause == "destroyed") {
        QObject owner;
        socket->setParent(&owner);
    } else if (cause == "disconnect") {
        QTRY_COMPARE(socket->state(), QCWebSocket::State::Connecting);
        socket->abort();
    }
    QTRY_VERIFY_WITH_TIMEOUT(continuation.isFinished(), 8000);
    if (cause == "timeout") {
        QVERIFY(future.result().error().contains("timed out"));
    }
    QCOMPARE(calls, 1);
    QCOMPARE(future.resultCount(), 1);
}

void tst_QCWebSocketPoolReentry::bulkClearPreservesNewConnections()
{
    QCWebSocketPool pool;
    const QUrl firstUrl(m_server.urlWithPath("/echo?case=bulk-first"));
    const QUrl secondUrl(m_server.urlWithPath("/echo?case=bulk-second"));
    auto first  = pool.acquire(firstUrl);
    auto second = pool.acquire(secondUrl);
    QFuture<QCWebSocketAcquireResult> replacement;
    bool replaced      = false;
    int calls          = 0;
    const auto reenter = [&](QCWebSocketAcquireResult result) {
        ++calls;
        QCOMPARE(result.status(), QCWebSocketAcquireResult::Status::Cancelled);
        if (!std::exchange(replaced, true)) {
            QCOMPARE(pool.statistics().totalConnections(), 0);
            QVERIFY(!pool.contains(firstUrl) && !pool.contains(secondUrl));
            QString error;
            QVERIFY2(pool.clearPool(QUrl(), &error), qPrintable(error));
            replacement = pool.acquire(secondUrl);
            QCOMPARE(pool.statistics().totalConnections(), 1);
        }
    };
    auto firstDone  = first.then(reenter);
    auto secondDone = second.then(reenter);
    QString error;
    QVERIFY2(pool.clearPool(QUrl(), &error), qPrintable(error));
    QVERIFY(firstDone.isFinished() && secondDone.isFinished());
    QCOMPARE(calls, 2);
    QCOMPARE(first.resultCount(), 1);
    QCOMPARE(second.resultCount(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(replacement.isFinished(), 8000);
    QCOMPARE(replacement.result().status(), QCWebSocketAcquireResult::Status::Success);
    QCOMPARE(pool.statistics().totalConnections(), 1);
    QCWebSocket *socket = nullptr;
    QCOMPARE(pool.resolveLease(replacement.result().leaseId(), &socket),
             QCWebSocketPool::LeaseResult::Success);
}

void tst_QCWebSocketPoolReentry::successContinuationInvalidatesLease_data()
{
    QTest::addColumn<bool>("replace");
    QTest::newRow("clear") << false;
    QTest::newRow("replace") << true;
}

void tst_QCWebSocketPoolReentry::successContinuationInvalidatesLease()
{
    QFETCH(bool, replace);
    QFuture<QCWebSocketAcquireResult> replacement;
    QCWebSocketPool pool;
    const QUrl url(m_server.urlWithPath("/echo?case=success"));
    const QUrl otherUrl(m_server.urlWithPath("/echo?case=other"));
    auto other = pool.acquire(otherUrl);
    QTRY_VERIFY(other.isFinished());
    QSignalSpy created(&pool, &QCWebSocketPool::connectionCreated);
    auto future       = pool.acquire(url);
    auto continuation = future.then([&](QCWebSocketAcquireResult result) {
        QCOMPARE(result.status(), QCWebSocketAcquireResult::Status::Success);
        QCWebSocket *socket = nullptr;
        QCOMPARE(pool.resolveLease(result.leaseId(), &socket),
                 QCWebSocketPool::LeaseResult::Success);
        QVERIFY(socket);
        QString error;
        QVERIFY2(pool.clearPool(url, &error), qPrintable(error));
        QCOMPARE(pool.resolveLease(result.leaseId(), &socket),
                 QCWebSocketPool::LeaseResult::InactiveLease);
        QCOMPARE(pool.resolveLease(other.result().leaseId(), &socket),
                 QCWebSocketPool::LeaseResult::Success);
        if (replace) {
            replacement = pool.acquire(url);
        }
    });
    QTRY_VERIFY(continuation.isFinished());
    QCOMPARE(future.resultCount(), 1);
    QCOMPARE(future.result().status(), QCWebSocketAcquireResult::Status::Success);
    if (replace) {
        QTRY_VERIFY(replacement.isFinished());
        QVERIFY(replacement.result().isSuccess());
        QCOMPARE(created.count(), 1);
        QCOMPARE(created.first().first().toUrl(), url);
    } else {
        QCOMPARE(created.count(), 0);
    }
}

void tst_QCWebSocketPoolReentry::successContinuationReturnsIdleConnection()
{
    QCWebSocketPool pool;
    QSignalSpy created(&pool, &QCWebSocketPool::connectionCreated);
    const QUrl url(m_server.urlWithPath("/echo?case=returned"));
    auto released = pool.acquire(url).then(
        [&pool](QCWebSocketAcquireResult result) { return pool.release(result.leaseId()); });
    QTRY_VERIFY(released.isFinished());
    QCOMPARE(released.result(), QCWebSocketPool::LeaseResult::Success);
    QCOMPARE(pool.statistics().idleConnections(), 1);
    QCOMPARE(created.count(), 1);
    QCOMPARE(created.first().first().toUrl(), url);
}

void tst_QCWebSocketPoolReentry::continuationDestroysOwner_data()
{
    QTest::addColumn<bool>("success");
    QTest::newRow("success") << true;
    QTest::newRow("failure") << false;
}

void tst_QCWebSocketPoolReentry::continuationDestroysOwner()
{
    QFETCH(bool, success);
    QTcpServer stalled;
    QVERIFY(stalled.listen(QHostAddress::LocalHost, 0));
    const QUrl pendingUrl(QStringLiteral("ws://127.0.0.1:%1/stall").arg(stalled.serverPort()));
    auto owner = std::make_unique<QObject>();
    auto *pool = new QCWebSocketPool(owner.get());
    QPointer<QCWebSocketPool> safePool(pool);
    auto pending = pool->acquire(pendingUrl);
    const QUrl url(m_server.urlWithPath("/echo?case=owner"));
    auto future = pool->acquire(success ? url : QUrl("invalid://failure"));
    QSignalSpy created(pool, &QCWebSocketPool::connectionCreated);
    auto continuation = future.then([&](QCWebSocketAcquireResult result) {
        QCOMPARE(result.status(),
                 success ? QCWebSocketAcquireResult::Status::Success
                         : QCWebSocketAcquireResult::Status::ConnectionFailed);
        owner.reset();
    });
    QTRY_VERIFY(continuation.isFinished());
    QVERIFY(!safePool);
    QCOMPARE(future.resultCount(), 1);
    QVERIFY(pending.isFinished());
    QCOMPARE(pending.resultCount(), 1);
    QCOMPARE(pending.result().status(), QCWebSocketAcquireResult::Status::PoolDestroyed);
    QCOMPARE(created.count(), 0);
}

void tst_QCWebSocketPoolReentry::preWarmContinuation_data()
{
    QTest::addColumn<bool>("destroy");
    QTest::addColumn<bool>("success");
    QTest::newRow("clear-success") << false << true;
    QTest::newRow("destroy-success") << true << true;
    QTest::newRow("clear-failure") << false << false;
    QTest::newRow("destroy-failure") << true << false;
}

void tst_QCWebSocketPoolReentry::preWarmContinuation()
{
    QFETCH(bool, destroy);
    QFETCH(bool, success);
    QTcpServer stalled;
    QVERIFY(stalled.listen(QHostAddress::LocalHost, 0));
    const QUrl pendingUrl(QStringLiteral("ws://127.0.0.1:%1/stall").arg(stalled.serverPort()));
    auto owner = std::make_unique<QObject>();
    auto *pool = new QCWebSocketPool(owner.get());
    const QUrl url(m_server.urlWithPath("/echo?case=warm"));
    QSignalSpy created(pool, &QCWebSocketPool::connectionCreated);
    auto pending      = pool->preWarm(pendingUrl, 1);
    auto future       = pool->preWarm(success ? url : QUrl("invalid://failure"), 2);
    int calls         = 0;
    auto continuation = future.then([&](QCWebSocketPreWarmResult result) {
        ++calls;
        QCOMPARE(result.status(),
                 success ? QCWebSocketPreWarmResult::Status::Success
                         : QCWebSocketPreWarmResult::Status::ConnectionFailed);
        QCOMPARE(result.requestedCount(), 2);
        QCOMPARE(result.warmedCount(), success ? 2 : 0);
        if (destroy) {
            owner.reset();
        } else {
            QString error;
            QVERIFY2(pool->clearPool(QUrl(), &error), qPrintable(error));
            QCOMPARE(pool->statistics().totalConnections(), 0);
        }
    });
    QTRY_VERIFY(continuation.isFinished());
    QCOMPARE(future.resultCount(), 1);
    QCOMPARE(calls, 1);
    QCOMPARE(created.count(), success ? 2 : 0);
    QTRY_VERIFY(pending.isFinished());
    QCOMPARE(pending.resultCount(), 1);
    QCOMPARE(pending.result().status(),
             destroy ? QCWebSocketPreWarmResult::Status::PoolDestroyed
                     : QCWebSocketPreWarmResult::Status::Cancelled);
}

void tst_QCWebSocketPoolReentry::lateNotificationsKeepReplacementAndOtherUrl()
{
    QCWebSocketPool pool;
    const QUrl url(m_server.urlWithPath("/echo?case=late"));
    const QUrl otherUrl(m_server.urlWithPath("/echo?case=late-other"));
    auto first = pool.acquire(url);
    const QPointer<QCWebSocket> oldSocket(pool.findChild<QCWebSocket *>());
    QVERIFY(oldSocket);
    int calls      = 0;
    auto firstDone = first.then([&](QCWebSocketAcquireResult result) {
        ++calls;
        QCOMPARE(result.status(), QCWebSocketAcquireResult::Status::Cancelled);
    });
    QSignalSpy closed(&pool, &QCWebSocketPool::connectionClosed);
    QString error;
    QVERIFY2(pool.clearPool(url, &error), qPrintable(error));
    auto replacement = pool.acquire(url);
    auto other       = pool.acquire(otherUrl);
    // 旧 socket 尚未执行 DeferredDelete；其真实断开通知不得摘除新的连接。
    oldSocket->abort();
    QTRY_VERIFY(replacement.isFinished() && other.isFinished());
    QCOMPARE(replacement.result().status(), QCWebSocketAcquireResult::Status::Success);
    QCOMPARE(other.result().status(), QCWebSocketAcquireResult::Status::Success);
    // 走过旧连接的五秒 watchdog，验证迟到定时器也不会再次结算。
    QTest::qWait(5200);
    QCOMPARE(calls, 1);
    QCOMPARE(first.resultCount(), 1);
    QVERIFY(firstDone.isFinished());
    QCOMPARE(closed.count(), 1);
    QCOMPARE(pool.statistics().totalConnections(), 2);
    QCWebSocket *socket = nullptr;
    QCOMPARE(pool.resolveLease(replacement.result().leaseId(), &socket),
             QCWebSocketPool::LeaseResult::Success);
    QCOMPARE(pool.resolveLease(other.result().leaseId(), &socket),
             QCWebSocketPool::LeaseResult::Success);
}

void tst_QCWebSocketPoolReentry::idleCleanupRechecksCandidates_data()
{
    QTest::addColumn<bool>("borrowDuringCleanup");
    QTest::newRow("expired-with-idle-floor") << false;
    QTest::newRow("borrow-next-in-close-signal") << true;
}

void tst_QCWebSocketPoolReentry::idleCleanupRechecksCandidates()
{
    QFETCH(bool, borrowDuringCleanup);
    QCWebSocketPoolConfig config;
    config.setMaxIdleTime(0);
    config.setMinIdleConnections(1);
    config.setEnableKeepAlive(false);
    QCWebSocketPool pool(config);
    const QUrl url(m_server.urlWithPath(QStringLiteral("/echo?case=idle-cleanup")));
    QFuture<QCWebSocketAcquireResult> borrowed;
    QObject notificationContext;
    const auto first  = pool.acquire(url);
    const auto second = pool.acquire(url);
    const auto third  = pool.acquire(url);
    QTRY_VERIFY_WITH_TIMEOUT(first.isFinished() && second.isFinished() && third.isFinished(), 3000);
    QCWebSocket *secondSocket = nullptr;
    QVERIFY(first.result().isSuccess() && second.result().isSuccess() && third.result().isSuccess());
    QCOMPARE(pool.resolveLease(second.result().leaseId(), &secondSocket),
             QCWebSocketPool::LeaseResult::Success);
    for (auto id : {first.result().leaseId(), second.result().leaseId(), third.result().leaseId()}) {
        QCOMPARE(pool.release(id), QCWebSocketPool::LeaseResult::Success);
    }
    QTest::qWait(1100); // 空闲时间以整秒配置，须跨过 0 秒过期边界。
    QSignalSpy closed(&pool, &QCWebSocketPool::connectionClosed);
    if (borrowDuringCleanup) {
        connect(&pool, &QCWebSocketPool::connectionClosed, &notificationContext, [&]() {
            if (!borrowed.isValid()) {
                borrowed = pool.acquire(url);
            }
        });
    }
    QVERIFY(QMetaObject::invokeMethod(&pool, "onCleanupTimer", Qt::DirectConnection));
    if (borrowDuringCleanup) {
        QVERIFY(borrowed.isFinished() && borrowed.result().isSuccess());
        QCWebSocket *resolved = nullptr;
        QCOMPARE(pool.resolveLease(borrowed.result().leaseId(), &resolved),
                 QCWebSocketPool::LeaseResult::Success);
        QCOMPARE(resolved, secondSocket);
        QCOMPARE(pool.release(borrowed.result().leaseId()), QCWebSocketPool::LeaseResult::Success);
    }
    QCOMPARE(closed.count(), borrowDuringCleanup ? 1 : 2);
    QCOMPARE(pool.statistics(url).idleConnections(), borrowDuringCleanup ? 2 : 1);
}

void tst_QCWebSocketPoolReentry::acquireIdle(QCWebSocketPool &pool, const QUrl &url)
{
    auto future = pool.acquire(url);
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 5000);
    QVERIFY(future.result().isSuccess());
    QCOMPARE(pool.release(future.result().leaseId()), QCWebSocketPool::LeaseResult::Success);
}

void tst_QCWebSocketPoolReentry::keepAliveSendFailureKeepsOtherConnections()
{
    QCWebSocketPoolConfig config;
    config.setAutoReconnect(false); // Exercise terminal cleanup, not the retrying socket path.
    config.setEnableKeepAlive(true);
    config.setKeepAliveInterval(3600);
    QCWebSocketPool pool(config);
    const QUrl firstUrl(m_server.urlWithPath(QStringLiteral("/echo?case=keepalive-failure-a")));
    const QUrl secondUrl(m_server.urlWithPath(QStringLiteral("/echo?case=keepalive-failure-b")));
    acquireIdle(pool, firstUrl);
    acquireIdle(pool, secondUrl);
    QCOMPARE(pool.statistics().totalConnections(), 2);
    int pongs = 0;
    for (auto *socket : pool.findChildren<QCWebSocket *>()) {
        connect(socket, &QCWebSocket::pongReceived, &pool, [&pongs](const QByteArray &) {
            ++pongs;
        });
    }
    QSignalSpy closed(&pool, &QCWebSocketPool::connectionClosed);
    QObject reentryContext;
    connect(&pool, &QCWebSocketPool::connectionClosed, &reentryContext, [&pool](const QUrl &url) {
        QVERIFY(!pool.contains(url));
        QVERIFY(pool.clearPool(url)); // Synchronously revisit the retired URL while the tick runs.
    });
    // 首个 Ping 不上线，直接报告发送失败；该连接同步终态并由池回收。
    Internal::failNextWebSocketSendForTest(CURLWS_PING, CURLE_SEND_ERROR);
    QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    const bool firstRemoved  = !pool.contains(firstUrl);
    const bool secondRemoved = !pool.contains(secondUrl);
    QVERIFY(firstRemoved != secondRemoved); // 恰好移除注入失败的那一条
    QCOMPARE(closed.count(), 1);
    QCOMPARE(closed.first().first().toUrl(), firstRemoved ? firstUrl : secondUrl);
    QCOMPARE(pool.statistics().totalConnections(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(pongs, 1, 3000);
    // 匹配 Pong 后存活连接仍按策略维护，不再重复摘除。
    QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    QCOMPARE(closed.count(), 1);
    QCOMPARE(pool.statistics().totalConnections(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(pongs, 2, 3000);
}

void tst_QCWebSocketPoolReentry::stopMaintenanceTimers(QCWebSocketPool &pool)
{
    for (auto *timer : pool.findChildren<QTimer *>()) {
        timer->stop();
    }
}

void tst_QCWebSocketPoolReentry::acquireIdlePair(QCWebSocketPool &pool,
                                               const QUrl &url,
                                               QCWebSocket **second)
{
    const auto firstAcquire  = pool.acquire(url);
    const auto secondAcquire = pool.acquire(url);
    QTRY_VERIFY_WITH_TIMEOUT(firstAcquire.isFinished() && secondAcquire.isFinished(), 5000);
    QVERIFY(firstAcquire.result().isSuccess() && secondAcquire.result().isSuccess());
    QCOMPARE(pool.resolveLease(secondAcquire.result().leaseId(), second),
             QCWebSocketPool::LeaseResult::Success);
    QCOMPARE(pool.release(firstAcquire.result().leaseId()), QCWebSocketPool::LeaseResult::Success);
    QCOMPARE(pool.release(secondAcquire.result().leaseId()), QCWebSocketPool::LeaseResult::Success);
}

void tst_QCWebSocketPoolReentry::verifyEcho(QCWebSocket *socket)
{
    QVERIFY(socket);
    QCOMPARE(socket->state(), QCWebSocket::State::Connected);
    const QString message = QStringLiteral("lease-survives-maintenance");
    QSignalSpy echoed(socket, &QCWebSocket::textMessageReceived);
    QVERIFY(socket->sendTextMessage(message).isAccepted());
    QTRY_COMPARE_WITH_TIMEOUT(echoed.size(), 1, 3000);
    QCOMPARE(echoed.first().first().toString(), message);
}

void tst_QCWebSocketPoolReentry::keepAliveExpiryRechecksCandidates_data()
{
    QTest::addColumn<bool>("borrow");
    QTest::addColumn<bool>("releaseInCallback");
    QTest::newRow("borrow-next-on-close") << true << false;
    QTest::newRow("borrow-release-next-on-close") << true << true;
    QTest::newRow("unanswered-pings-expire") << false << false;
}

void tst_QCWebSocketPoolReentry::keepAliveExpiryRechecksCandidates()
{
    QFETCH(bool, borrow);
    QFETCH(bool, releaseInCallback);
    QCWebSocketPoolConfig config;
    config.setEnableKeepAlive(true);
    config.setKeepAliveInterval(1);
    config.setAutoReconnect(false);
    QCWebSocketPool pool(config);
    stopMaintenanceTimers(pool);
    const QUrl url(m_server.urlWithPath(QStringLiteral("/echo?case=expiry-reentry&pong=none")));
    QCWebSocket *second = nullptr;
    acquireIdlePair(pool, url, &second);
    QVERIFY(second);
    const QPointer<QCWebSocket> safeSecond(second);
    QSignalSpy closed(&pool, &QCWebSocketPool::connectionClosed);
    QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    QTest::qWait(1100);
    QFuture<QCWebSocketAcquireResult> borrowed;
    QObject context;
    connect(&pool, &QCWebSocketPool::connectionClosed, &context, [&] {
        if (borrow && !borrowed.isValid()) {
            borrowed = pool.acquire(url);
            QVERIFY(borrowed.isFinished() && borrowed.result().isSuccess());
            if (releaseInCallback) {
                QCOMPARE(pool.release(borrowed.result().leaseId()),
                         QCWebSocketPool::LeaseResult::Success);
            }
        }
    });
    QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    QCOMPARE(closed.size(), borrow ? 1 : 2);
    QCOMPARE(pool.statistics().totalConnections(), borrow ? 1 : 0);
    if (!borrow) {
        QTRY_VERIFY_WITH_TIMEOUT(safeSecond.isNull(), 3000);
        return;
    }
    QVERIFY(borrowed.isFinished() && borrowed.result().isSuccess());
    auto leaseId = borrowed.result().leaseId();
    QCWebSocket *resolved = nullptr;
    if (releaseInCallback) {
        QCOMPARE(pool.resolveLease(leaseId, &resolved), QCWebSocketPool::LeaseResult::InactiveLease);
        const auto next = pool.acquire(url);
        QVERIFY(next.isFinished() && next.result().isSuccess());
        leaseId = next.result().leaseId();
    }
    QCOMPARE(pool.resolveLease(leaseId, &resolved), QCWebSocketPool::LeaseResult::Success);
    QCOMPARE(resolved, safeSecond.data());
    verifyEcho(resolved);
    QCOMPARE(pool.release(leaseId), QCWebSocketPool::LeaseResult::Success);
    // The previous expired Ping must not survive the new idle cycle.
    QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    QCOMPARE(closed.size(), 1);
    QCOMPARE(pool.statistics().totalConnections(), 1);
}

void tst_QCWebSocketPoolReentry::keepAliveSkippedPingHasNoDeadline_data()
{
    QTest::addColumn<bool>("releaseInCallback");
    QTest::newRow("borrow-next-on-send-failure") << false;
    QTest::newRow("borrow-release-next-on-send-failure") << true;
}

void tst_QCWebSocketPoolReentry::keepAliveSkippedPingHasNoDeadline()
{
    QFETCH(bool, releaseInCallback);
    QCWebSocketPoolConfig config;
    config.setEnableKeepAlive(true);
    config.setKeepAliveInterval(1);
    config.setAutoReconnect(false);
    QCWebSocketPool pool(config);
    stopMaintenanceTimers(pool);
    const QUrl url(m_server.urlWithPath(QStringLiteral("/echo?case=skipped-ping")));
    QCWebSocket *second = nullptr;
    acquireIdlePair(pool, url, &second);
    QVERIFY(second);
    QSignalSpy pongs(second, &QCWebSocket::pongReceived);
    QSignalSpy closed(&pool, &QCWebSocketPool::connectionClosed);
    QFuture<QCWebSocketAcquireResult> borrowed;
    QObject context;
    connect(&pool, &QCWebSocketPool::connectionClosed, &context, [&] {
        if (!borrowed.isValid()) {
            borrowed = pool.acquire(url);
            QVERIFY(borrowed.isFinished() && borrowed.result().isSuccess());
            if (releaseInCallback) {
                QCOMPARE(pool.release(borrowed.result().leaseId()),
                         QCWebSocketPool::LeaseResult::Success);
            }
        }
    });
    Internal::failNextWebSocketSendForTest(CURLWS_PING, CURLE_SEND_ERROR);
    QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    QVERIFY(borrowed.isFinished() && borrowed.result().isSuccess());
    QCOMPARE(closed.size(), 1);
    QCOMPARE(pool.statistics().totalConnections(), 1);
    QCWebSocket *resolved = nullptr;
    QCOMPARE(pool.resolveLease(borrowed.result().leaseId(), &resolved),
             releaseInCallback ? QCWebSocketPool::LeaseResult::InactiveLease
                               : QCWebSocketPool::LeaseResult::Success);
    if (!releaseInCallback) {
        QCOMPARE(resolved, second);
    }
    // Echo is a wire barrier: a wrongly sent Ping and its Pong precede the echo response.
    verifyEcho(second);
    QCOMPARE(pongs.size(), 0);
    if (!releaseInCallback) {
        QCOMPARE(pool.release(borrowed.result().leaseId()), QCWebSocketPool::LeaseResult::Success);
    }
    QTest::qWait(1100);
    QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    QCOMPARE(pool.statistics().totalConnections(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(pongs.size(), 1, 3000);
    QTest::qWait(1100);
    QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    QTRY_COMPARE_WITH_TIMEOUT(pongs.size(), 2, 3000);
    QCOMPARE(closed.size(), 1);
    QCOMPARE(pool.statistics().totalConnections(), 1);
}

void tst_QCWebSocketPoolReentry::keepAlivePongAppliesToCurrentIdleCycle_data()
{
    QTest::addColumn<bool>("stale");
    QTest::newRow("matching-pong-clears-wait") << false;
    QTest::newRow("old-pong-does-not-clear-new-wait") << true;
}

void tst_QCWebSocketPoolReentry::keepAlivePongAppliesToCurrentIdleCycle()
{
    QFETCH(bool, stale);
    QCWebSocketPoolConfig config;
    config.setEnableKeepAlive(true);
    config.setKeepAliveInterval(stale ? 1 : 3);
    config.setAutoReconnect(false);
    QCWebSocketPool pool(config);
    stopMaintenanceTimers(pool);
    const QUrl url(m_server.urlWithPath(
        QStringLiteral("/echo?case=pong-idle-cycle&pong=delay&delay_ms=2500")));
    acquireIdle(pool, url);
    const QPointer<QCWebSocket> socket(pool.findChild<QCWebSocket *>());
    QVERIFY(socket);
    QSignalSpy pongs(socket, &QCWebSocket::pongReceived);
    QSignalSpy closed(&pool, &QCWebSocketPool::connectionClosed);
    QElapsedTimer pending;
    pending.start();
    QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    verifyEcho(socket); // Ensure the peer has received the first Ping before spacing the cycles.
    if (stale) {
        // The old Pong arrives while the next idle cycle awaits its own delayed Pong.
        const auto borrowed = pool.acquire(url);
        QVERIFY(borrowed.isFinished() && borrowed.result().isSuccess());
        QTest::qWait(1600);
        QCOMPARE(pongs.size(), 0);
        QCOMPARE(pool.release(borrowed.result().leaseId()), QCWebSocketPool::LeaseResult::Success);
        pending.restart();
        QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    }
    QTRY_COMPARE_WITH_TIMEOUT(pongs.size(), 1, 3500);
    const auto untilExpiry = (stale ? 1100 : 3100) - pending.elapsed();
    if (untilExpiry > 0) {
        QTest::qWait(static_cast<int>(untilExpiry));
    }
    QCOMPARE(pongs.size(), 1); // In the stale row, only the old cycle's response has arrived.
    QVERIFY(QMetaObject::invokeMethod(&pool, "onKeepAliveTimer", Qt::DirectConnection));
    QCOMPARE(closed.size(), stale ? 1 : 0);
    QCOMPARE(pool.statistics().totalConnections(), stale ? 0 : 1);
    if (stale) {
        QTRY_VERIFY_WITH_TIMEOUT(socket.isNull(), 3000);
    } else {
        verifyEcho(socket);
    }
}

void tst_QCWebSocketPoolReentry::maintenanceCloseDestroysOwner_data()
{
    QTest::addColumn<bool>("keepAliveExpiry");
    QTest::addColumn<bool>("destroyOwner");
    QTest::newRow("idle-eviction-destroys-owner") << false << true;
    QTest::newRow("idle-eviction-control") << false << false;
    QTest::newRow("keepalive-expiry-destroys-owner") << true << true;
    QTest::newRow("keepalive-expiry-control") << true << false;
}

void tst_QCWebSocketPoolReentry::maintenanceCloseDestroysOwner()
{
    QFETCH(bool, keepAliveExpiry);
    QFETCH(bool, destroyOwner);
    QCWebSocketPoolConfig config;
    config.setMinIdleConnections(0);
    config.setEnableKeepAlive(keepAliveExpiry);
    if (keepAliveExpiry) {
        config.setKeepAliveInterval(1);
    } else {
        config.setMaxIdleTime(0);
    }
    QObject context;
    auto owner = std::make_unique<QObject>();
    auto *pool = new QCWebSocketPool(config, owner.get());
    const QPointer<QCWebSocketPool> safePool(pool);
    // 只由用例驱动维护 tick，避免真实定时器与等待窗口竞争。
    for (auto *timer : pool->findChildren<QTimer *>()) {
        timer->stop();
    }
    const QString target = keepAliveExpiry
                               ? QStringLiteral("/echo?case=close-destroys-owner&pong=none")
                               : QStringLiteral("/echo?case=close-destroys-owner");
    const QUrl url(m_server.urlWithPath(target));
    acquireIdle(*pool, url);
    const QPointer<QCWebSocket> socket(pool->findChild<QCWebSocket *>());
    QVERIFY(socket);
    int closedCount = 0;
    connect(pool, &QCWebSocketPool::connectionClosed, &context, [&closedCount](const QUrl &) {
        ++closedCount;
    });
    if (destroyOwner) {
        connect(socket, &QCWebSocket::stateChanged, &context, [&owner](QCWebSocket::State state) {
            if (state == QCWebSocket::State::Closing) {
                owner.reset();
            }
        });
    }
    if (keepAliveExpiry) {
        // pong=none 的对端不回应；跨过 1 秒 deadline 后的 tick 走保活过期关闭。
        QVERIFY(QMetaObject::invokeMethod(pool, "onKeepAliveTimer", Qt::DirectConnection));
        QCOMPARE(closedCount, 0);
        QTest::qWait(1100);
        QVERIFY(QMetaObject::invokeMethod(pool, "onKeepAliveTimer", Qt::DirectConnection));
    } else {
        QTest::qWait(1100); // 空闲时间以整秒配置，须跨过 0 秒过期边界。
        QVERIFY(QMetaObject::invokeMethod(pool, "onCleanupTimer", Qt::DirectConnection));
    }
    if (destroyOwner) {
        QVERIFY(safePool.isNull());
        QVERIFY(socket.isNull());
        // 记录在关闭前已提交移除，析构通知只针对仍在池中的连接。
        QCOMPARE(closedCount, 0);
    } else {
        QVERIFY(safePool);
        QCOMPARE(closedCount, 1);
        QVERIFY(!pool->contains(url));
        QCOMPARE(pool->statistics().totalConnections(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(socket.isNull(), 5000);
        QCOMPARE(closedCount, 1);
    }
}

QTEST_GUILESS_MAIN(tst_QCWebSocketPoolReentry)
#include "tst_QCWebSocketPoolReentry.moc"
