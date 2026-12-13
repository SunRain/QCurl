#include "tst_QCCurlMultiDomains.h"

#include "QCCurlMultiManager.h"
#include "QCNetworkAccessManager.h"
#include "QCNetworkConnectionPoolManager.h"
#include "QCNetworkHttpVersion.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "private/QCCurlMultiDomain_p.h"
#include "private/QCCurlMultiManagerTestAccess_p.h"
#include "private/QCCurlMultiTransferRecord_p.h"
#include "private/QCNetworkReplyCallbacks_p.h"
#include "qcurl_resolve_test_server.h"

#include <QScopeGuard>
#include <QSignalSpy>
#include <QtTest>

#include <utility>

using namespace QCurl;
using Access = QCCurlMultiManagerTestAccess;

void TestQCCurlMultiDomains::optionalNativeDiagnostics_data()
{
    QTest::addColumn<int>("scenario");
    QTest::addColumn<QByteArray>("fault");
    QTest::newRow("limits-success") << 0 << QByteArray{};
    QTest::newRow("limits-invalid") << 1 << QByteArray{};
    QTest::newRow("limits-closed") << 2 << QByteArray{};
    QTest::newRow("limits-option") << 0 << QByteArray("CURLMOPT_MAX_TOTAL_CONNECTIONS");
    QTest::newRow("domain-success") << 3 << QByteArray{};
    QTest::newRow("domain-init") << 3 << QByteArray("init");
    QTest::newRow("domain-callbacks") << 3 << QByteArray("callbacks");
    QTest::newRow("limits-wrong-thread") << 4 << QByteArray{};
}

void TestQCCurlMultiDomains::optionalNativeDiagnostics()
{
    QFETCH(int, scenario);
    QFETCH(QByteArray, fault);
    auto *engine       = Access::createManager();
    const auto destroy = qScopeGuard([engine] { Access::destroyManager(engine); });
    QVERIFY(engine->isReady());
    const auto restore = qScopeGuard([] { qunsetenv("QCURL_TEST_FORCE_MULTI_FAILURE"); });
    qputenv("QCURL_TEST_FORCE_MULTI_FAILURE", fault);
    QCNetworkConnectionPoolConfig config;
    if (scenario == 1) {
        config.setMultiMaxTotalConnections(-1);
    } else if (scenario == 2) {
        engine->shutdownForTest();
    }
    bool result = false;
    if (scenario == 3) {
        result = Access::createAndRetireDomain(engine, nullptr);
    } else if (scenario == 4) {
        std::unique_ptr<QThread> worker(
            QThread::create([&] { result = engine->applyLimitsConfig(config, nullptr); }));
        worker->start();
        QVERIFY(worker->wait(3000));
    } else {
        result = engine->applyLimitsConfig(config, nullptr);
    }
    QCOMPARE(result, (scenario == 0 || scenario == 3) && fault.isEmpty());
}

void TestQCCurlMultiDomains::genericTransferClearsPrivate_data()
{
    QTest::addColumn<bool>("cancel");
    QTest::addColumn<bool>("earlyExit");
    QTest::newRow("completed") << false << false;
    QTest::newRow("removed") << true << false;
    QTest::newRow("registered-early-exit") << true << true;
}

void TestQCCurlMultiDomains::configureGenericTransferHandle(QCCurlHandleManager &handle,
                                                            const QByteArray &url,
                                                            QByteArray &body)
{
    QCOMPARE(curl_easy_setopt(handle.handle(), CURLOPT_URL, url.constData()), CURLE_OK);
    QCOMPARE(curl_easy_setopt(
                 handle.handle(),
                 CURLOPT_WRITEFUNCTION,
                 +[](char *bytes, size_t size, size_t count, void *userdata) {
                     const auto length = size * count;
                     static_cast<QByteArray *>(userdata)->append(bytes, qsizetype(length));
                     return length;
                 }),
             CURLE_OK);
    QCOMPARE(curl_easy_setopt(handle.handle(), CURLOPT_WRITEDATA, &body), CURLE_OK);
}

void TestQCCurlMultiDomains::genericTransferClearsPrivate()
{
    QFETCH(bool, cancel);
    QFETCH(bool, earlyExit);
    ResolveTestServer server(QByteArrayLiteral("generic"));
    QVERIFY(server.start(QStringLiteral("127.0.0.1")));
    server.setHoldResponses(cancel);
    const QByteArray url = QByteArrayLiteral("http://127.0.0.1:")
                           + QByteArray::number(server.serverPort()) + '/';
    QByteArray body;
    QCCurlHandleManager handle;
    configureGenericTransferHandle(handle, url, body);
    QVERIFY(!QTest::currentTestFailed());
    auto *engine           = QCCurlMultiManager::instance();
    const int activeBefore = engine->activeRepliesCountForTest();
    std::optional<QCCurlHandleManager> completed;
    CURLcode result                         = CURLE_FAILED_INIT;
    QCCurlMultiManager::TransferToken token = 0;
    QString error;
    int completionCount = 0;
    // 反例失败后仍在借用对象存活时兜底；退出清理的断言在此守卫析构前执行。
    const auto fallback = qScopeGuard([&] { engine->removeTransfer(token); });
    [&] {
        // 先解除 completion 和写入回调的借用，再允许观察变量离开作用域。
        const auto cleanup = qScopeGuard([&] { engine->removeTransfer(token); });
        QVERIFY2(engine->addTransfer(
                     std::move(handle),
                     [&](QCCurlHandleManager &&returned, CURLcode code, long) {
                         ++completionCount;
                         completed.emplace(std::move(returned));
                         result = code;
                     },
                     &token,
                     &error),
                 qPrintable(error));
        QCOMPARE(engine->activeRepliesCountForTest(), activeBefore + 1);
        QVERIFY(!completed.has_value());
        if (earlyExit) {
            return; // 已注册但尚未推进事件，确定性模拟 QTRY 提前返回。
        }
        if (cancel) {
            QTRY_COMPARE_WITH_TIMEOUT(server.requests().size(), 1, 2000);
            engine->removeTransfer(token);
        }
        QTRY_VERIFY_WITH_TIMEOUT(completed.has_value(), 2000);
    }();
    QCOMPARE(engine->activeRepliesCountForTest(), activeBefore);
    QVERIFY(completed.has_value());
    QCOMPARE(completionCount, 1);
    QCOMPARE(result, cancel ? CURLE_ABORTED_BY_CALLBACK : CURLE_OK);
    void *privateData = nullptr;
    QCOMPARE(curl_easy_getinfo(completed->handle(), CURLINFO_PRIVATE, &privateData), CURLE_OK);
    QCOMPARE(privateData, nullptr);
    server.releaseResponses();
    QCoreApplication::processEvents();
    QCOMPARE(engine->activeRepliesCountForTest(), activeBefore);
    QCOMPARE(completionCount, 1);
    QCOMPARE(body, cancel ? QByteArray{} : QByteArrayLiteral("generic"));
}

void TestQCCurlMultiDomains::transferHandleCanBeTakenRepeatedly()
{
    QCCurlHandleManager handle;
    CURL *original = handle.handle();
    QVERIFY(original);
    QCCurlMultiTransferRecord record(std::move(handle));
    auto first = record.takeHandle();
    QCOMPARE(first.handle(), original);
    QCOMPARE(record.handle(), nullptr);
    auto second = record.takeHandle();
    auto third  = record.takeHandle();
    QVERIFY(!second.isValid());
    QVERIFY(!third.isValid());
    QCCurlMultiTransferRecord empty(QCCurlHandleManager{nullptr});
    QVERIFY(!empty.takeHandle().isValid());
    QVERIFY(!empty.takeHandle().isValid());
}

QCNetworkRequest TestQCCurlMultiDomains::requestFor(const ResolveTestServer &server,
                                                    const QString &address)
{
    QCNetworkRequest request(QUrl(QStringLiteral("http://localhost:%1/").arg(server.serverPort())));
    const auto result = request.setResolveOverride(
        {QStringLiteral("localhost:%1:%2").arg(server.serverPort()).arg(address)});
    Q_ASSERT(result == QCNetworkConfigUpdateResult::Applied);
    return request;
}

QCNetworkAccessManager::ShareHandleConfig TestQCCurlMultiDomains::sharing(bool cookies, bool ssl)
{
    QCNetworkAccessManager::ShareHandleConfig config;
    config.setShareCookies(cookies);
    config.setShareSslSession(ssl);
    return config;
}

void TestQCCurlMultiDomains::verifyCookieSharing(QCNetworkAccessManager &manager,
                                                 ResolveTestServer &server,
                                                 bool expected)
{
    server.setHoldResponses(false);
    server.setResponseHeaders(QByteArrayLiteral("Set-Cookie: final_config=applied; Path=/\r\n"));
    const auto request = requestFor(server, QStringLiteral("127.0.0.2"));
    for (int index = 0; index < 2; ++index) {
        auto *reply = manager.get(request);
        QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 2000);
        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(reply->httpStatusCode(), 200);
    }
    QCOMPARE(server.requests().last().contains("Cookie: final_config=applied"), expected);
}

void TestQCCurlMultiDomains::shareTransitions_data()
{
    QTest::addColumn<int>("desiredFlags");
    QTest::addColumn<bool>("intermediateUpdate");
    QTest::addColumn<bool>("submitNext");
    QTest::newRow("nonempty-delayed") << 2 << false << true;
    QTest::newRow("pending-latest") << 3 << true << true;
    QTest::newRow("pending-latest-without-new-request") << 3 << true << false;
    QTest::newRow("pending-withdrawn-without-new-request") << 1 << true << false;
    QTest::newRow("off-immediate") << 0 << false << true;
    QTest::newRow("off-replaces-pending") << 0 << true << true;
    QTest::newRow("off-without-new-request") << 0 << true << false;
}

void TestQCCurlMultiDomains::shareTransitions()
{
    QFETCH(int, desiredFlags);
    QFETCH(bool, intermediateUpdate);
    QFETCH(bool, submitNext);
    ResolveTestServer first(QByteArrayLiteral("first")), second(QByteArrayLiteral("second"));
    QVERIFY(first.start(QStringLiteral("127.0.0.1")));
    QVERIFY(second.start(QStringLiteral("127.0.0.2"), first.serverPort()));
    first.setHoldResponses(true);
    second.setHoldResponses(true);
    QCNetworkAccessManager manager;
    manager.setShareHandleConfig(sharing(true, false));
    auto *engine = QCCurlMultiManager::instance();
    auto *old    = manager.get(requestFor(first, QStringLiteral("127.0.0.1")));
    QTRY_COMPARE_WITH_TIMEOUT(first.requests().size(), 1, 2000);
    QVERIFY(Access::hasShareBinding(engine, old));
    if (intermediateUpdate) {
        manager.setShareHandleConfig(sharing(false, true));
        QVERIFY(Access::hasPendingShareConfig(engine, &manager));
    }
    manager.setShareHandleConfig(sharing(desiredFlags & 1, desiredFlags & 2));
    QCOMPARE(Access::hasPendingShareConfig(engine, &manager), desiredFlags != 1);
    QCNetworkReply *next = nullptr;
    if (submitNext) {
        next = manager.get(requestFor(first, QStringLiteral("127.0.0.2")));
        QTRY_COMPARE_WITH_TIMEOUT(second.requests().size(), 1, 2000);
        QCOMPARE(Access::hasShareBinding(engine, next), desiredFlags != 0);
        if (desiredFlags != 0) {
            QVERIFY(!next->capabilityWarnings().isEmpty());
        }
    }
    const auto applied = Access::appliedShareConfig(engine, &manager);
    QVERIFY(applied.shareCookies() && !applied.shareSslSession());
    first.releaseResponses();
    QTRY_VERIFY_WITH_TIMEOUT(old->isFinished(), 2000);
    QCOMPARE(old->error(), NetworkError::NoError);
    QCOMPARE(old->readAll().value(), QByteArrayLiteral("first"));
    if (next) {
        QCOMPARE(Access::hasPendingShareConfig(engine, &manager), desiredFlags != 0);
        second.releaseResponses();
        QTRY_VERIFY_WITH_TIMEOUT(next->isFinished(), 2000);
        QCOMPARE(next->error(), NetworkError::NoError);
        QCOMPARE(next->readAll().value(), QByteArrayLiteral("second"));
    }
    const auto final = Access::appliedShareConfig(engine, &manager);
    QCOMPARE(final.shareCookies(), bool(desiredFlags & 1));
    QCOMPARE(final.shareSslSession(), bool(desiredFlags & 2));
    QVERIFY(!Access::hasPendingShareConfig(engine, &manager));
    verifyCookieSharing(manager, second, desiredFlags & 1);
}

void TestQCCurlMultiDomains::limitsAndAdmissionSnapshots()
{
    auto *pool       = QCNetworkConnectionPoolManager::instance();
    const auto saved = pool->config();
    const auto restore = qScopeGuard([pool, saved]() { static_cast<void>(pool->setConfig(saved)); });
    auto config = saved;
    config.setMultiMaxTotalConnections(1);
    config.setMultiMaxHostConnections(1);
    QCOMPARE(pool->setConfig(config), QCNetworkConnectionPoolManager::UpdateResult::Applied);
    ResolveTestServer first(QByteArrayLiteral("first")), second(QByteArrayLiteral("second"));
    QVERIFY(first.start(QStringLiteral("127.0.0.1")));
    QVERIFY(second.start(QStringLiteral("127.0.0.2"), first.serverPort()));
    first.setHoldResponses(true);
    second.setHoldResponses(true);
    QCNetworkAccessManager manager;
    auto *engine = QCCurlMultiManager::instance();
    auto invalid = config;
    invalid.setMultiMaxTotalConnections(3);
    invalid.setMultiMaxConcurrentStreams(0);
    QString error;
    QVERIFY(!engine->applyLimitsConfig(invalid, &error));
    QVERIFY(!error.isEmpty());
    const auto requestA = requestFor(first, QStringLiteral("127.0.0.1"));
    const auto requestB = requestFor(first, QStringLiteral("127.0.0.2"));
    auto *active        = manager.get(requestA);
    auto *waiting       = manager.get(requestA);
    auto *other         = manager.get(requestB);
    QTRY_VERIFY_WITH_TIMEOUT(first.requests().size() == 1 && second.requests().size() == 1, 2000);
    const auto domainA = Access::domainForReply(engine, active).lock();
    const auto domainB = Access::domainForReply(engine, other).lock();
    QVERIFY(domainA && domainB && domainA != domainB);
    QCOMPARE(domainA->maxTotalConnections.value(), 1);
    QCOMPARE(domainB->maxTotalConnections.value(), 1);
    waiting->cancel();
    QTRY_VERIFY(waiting->isFinished());
    config.setMultiMaxTotalConnections(2);
    QCOMPARE(pool->setConfig(config), QCNetworkConnectionPoolManager::UpdateResult::Applied);
    QCOMPARE(domainB->maxTotalConnections.value(), 1);
    auto *admitted = manager.get(requestB);
    QTRY_COMPARE(domainB->maxTotalConnections.value(), 2);
    QCOMPARE(domainA->maxTotalConnections.value(), 1);
    first.releaseResponses();
    second.releaseResponses();
    QTRY_VERIFY(active->isFinished() && other->isFinished() && admitted->isFinished());
    QCOMPARE(first.requests().size(), 1);
    QCOMPARE(second.requests().size(), 2);
    config.clearMultiMaxTotalConnections();
    QCOMPARE(pool->setConfig(config), QCNetworkConnectionPoolManager::UpdateResult::Applied);
    auto *cleared = manager.get(requestA);
    QTRY_VERIFY(cleared->isFinished());
    QCOMPARE(domainA->maxTotalConnections.value(), 0);
    QCOMPARE(domainB->maxTotalConnections.value(), 2);
}

void TestQCCurlMultiDomains::fatalSocketActionStopsDomain_data()
{
    QTest::addColumn<bool>("recursiveDetach");
    QTest::addColumn<bool>("insideCallback");
    QTest::newRow("safe-detach") << false << false;
    QTest::newRow("deferred-detach") << true << false;
    QTest::newRow("nested-callback") << false << true;
}

void TestQCCurlMultiDomains::fatalSocketActionStopsDomain()
{
    QFETCH(bool, recursiveDetach);
    QFETCH(bool, insideCallback);
    const auto previous = qgetenv("QCURL_TEST_FORCE_MULTI_REMOVE_ERROR");
    const auto restore  = qScopeGuard([previous]() {
        if (previous.isNull()) {
            qunsetenv("QCURL_TEST_FORCE_MULTI_REMOVE_ERROR");
        } else {
            qputenv("QCURL_TEST_FORCE_MULTI_REMOVE_ERROR", previous);
        }
    });
    ResolveTestServer server(QByteArrayLiteral("ok"));
    QVERIFY(server.start(QStringLiteral("127.0.0.1")));
    server.setHoldResponses(true);
    QCNetworkAccessManager manager;
    auto request = requestFor(server, QStringLiteral("127.0.0.1"));
    request.setHttpVersion(QCNetworkHttpVersion::Http1_1);
    auto *first  = manager.get(request);
    auto *second = manager.get(request);
    QSignalSpy firstDone(first, &QCNetworkReply::finished);
    QSignalSpy secondDone(second, &QCNetworkReply::finished);
    QTRY_COMPARE_WITH_TIMEOUT(server.requests().size(), 2, 2000);
    auto *engine      = QCCurlMultiManager::instance();
    const auto domain = Access::domainForReply(engine, first).lock();
    QVERIFY(domain && Access::domainForReply(engine, second).lock() == domain);
    const QPointer<QTimer> timer = domain->timer;
    QList<QPointer<QSocketNotifier>> notifiers;
    for (const auto &socket : std::as_const(domain->sockets)) {
        if (socket->readNotifier) {
            notifiers.append(socket->readNotifier);
        }
        if (socket->writeNotifier) {
            notifiers.append(socket->writeNotifier);
        }
    }
    QVERIFY(!notifiers.isEmpty());
    if (recursiveDetach) {
        qputenv("QCURL_TEST_FORCE_MULTI_REMOVE_ERROR", "recursive-once");
    }
    domain->failNextSocketActionForTest = true;
    if (insideCallback) {
        Internal::ReplyCurlCallbackScope callbackScope;
        QVERIFY(QMetaObject::invokeMethod(timer.data(), "timeout", Qt::DirectConnection));
        QCOMPARE(firstDone.size(), 0);
        QCOMPARE(secondDone.size(), 0);
        QVERIFY(!timer->isActive());
        const int actions = engine->socketActionCountForTest();
        QVERIFY(QMetaObject::invokeMethod(timer.data(), "timeout", Qt::DirectConnection));
        QCOMPARE(engine->socketActionCountForTest(), actions);
    } else {
        timer->start(0);
    }
    QTRY_VERIFY_WITH_TIMEOUT(firstDone.size() == 1 && secondDone.size() == 1, 2000);
    QCOMPARE(first->error(), fromCurlCode(CURLE_FAILED_INIT));
    QCOMPARE(second->error(), first->error());
    QCOMPARE(engine->runningRequestsCount(), 0);
    QCOMPARE(domain->multi, nullptr);
    QVERIFY(!timer || !timer->isActive());
    for (const auto &notifier : std::as_const(notifiers)) {
        QVERIFY(!notifier || !notifier->isEnabled());
    }
    QVERIFY(!engine->isPoisonedForTest());

    auto *rejected = manager.get(request);
    QTRY_VERIFY_WITH_TIMEOUT(rejected->isFinished(), 2000);
    QCOMPARE(rejected->error(), NetworkError::InvalidRequest);
    QCOMPARE(server.requests().size(), 2);

    // 独立的健康域仍支持准入和正常完成。
    server.releaseResponses();
    auto url = request.url();
    url.setHost(QStringLiteral("127.0.0.1"));
    auto *healthy = manager.get(QCNetworkRequest(url));
    QTRY_VERIFY_WITH_TIMEOUT(healthy->isFinished(), 2000);
    QCOMPARE(healthy->error(), NetworkError::NoError);
    QCOMPARE(healthy->readAll().value(), QByteArrayLiteral("ok"));
    QCOMPARE(firstDone.size(), 1);
    QCOMPARE(secondDone.size(), 1);
}

void TestQCCurlMultiDomains::idleDomainsAreBoundedAndAgeWithoutAdmission()
{
    ResolveTestServer server(QByteArrayLiteral("bounded"));
    QVERIFY(server.start(QStringLiteral("127.0.0.1")));
    QCNetworkAccessManager manager;
    auto *engine = QCCurlMultiManager::instance();
    for (int index = 0; index < 21; ++index) {
        auto request = requestFor(server, QStringLiteral("127.0.0.1"));
        auto rules   = request.resolveOverride().value();
        rules.append(QStringLiteral("unused-%1.invalid:80:127.0.0.1").arg(index));
        QCOMPARE(request.setResolveOverride(rules), QCNetworkConfigUpdateResult::Applied);
        auto *reply = manager.get(request);
        QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 2000);
        QCOMPARE(reply->error(), NetworkError::NoError);
    }
    Access::reclaimIdleDomains(engine);
    QVERIFY(Access::isolatedDomainCount(engine) <= 16);
    Access::ageIdleDomains(engine);
    // 不发送后续请求：必须由引擎自己的定时回收完成。
    QTRY_COMPARE_WITH_TIMEOUT(Access::isolatedDomainCount(engine), 0, 2000);
}

void TestQCCurlMultiDomains::requiredResourceFailureDoesNotSend_data()
{
    QTest::addColumn<QByteArray>("variable");
    QTest::addColumn<QByteArray>("value");
    QTest::newRow("multi-init") << QByteArray("QCURL_TEST_FORCE_MULTI_FAILURE")
                                << QByteArray("init");
    QTest::newRow("multi-callbacks")
        << QByteArray("QCURL_TEST_FORCE_MULTI_FAILURE") << QByteArray("callbacks");
    QTest::newRow("multi-partial-limits") << QByteArray("QCURL_TEST_FORCE_MULTI_FAILURE")
                                          << QByteArray("CURLMOPT_MAX_HOST_CONNECTIONS");
    QTest::newRow("share-init") << QByteArray("QCURL_TEST_FORCE_SHARE_INIT_ERROR")
                                << QByteArray("1");
    QTest::newRow("share-config") << QByteArray("QCURL_TEST_FORCE_SHARE_OPTION_ERROR")
                                  << QByteArray("CURLSHOPT_SHARE:CURL_LOCK_DATA_SSL_SESSION");
    QTest::newRow("share-bind") << QByteArray("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR")
                                << QByteArray("setup:CURLOPT_SHARE");
}

void TestQCCurlMultiDomains::requiredResourceFailureDoesNotSend()
{
    QFETCH(QByteArray, variable);
    QFETCH(QByteArray, value);
    ResolveTestServer server(QByteArrayLiteral("reachable"));
    QVERIFY(server.start(QStringLiteral("127.0.0.1")));
    QCNetworkAccessManager healthy;
    const auto request = requestFor(server, QStringLiteral("127.0.0.1"));
    auto *control      = healthy.get(request);
    QTRY_VERIFY_WITH_TIMEOUT(control->isFinished(), 2000);
    QCOMPARE(control->error(), NetworkError::NoError);
    QCOMPARE(server.requests().size(), 1);
    Access::ageIdleDomains(QCCurlMultiManager::instance());
    Access::reclaimIdleDomains(QCCurlMultiManager::instance());
    const auto previous = qgetenv(variable.constData());
    const auto restore  = qScopeGuard([variable, previous]() {
        if (previous.isNull()) {
            qunsetenv(variable.constData());
        } else {
            qputenv(variable.constData(), previous);
        }
    });
    qputenv(variable.constData(), value);
    QCNetworkAccessManager manager;
    manager.setShareHandleConfig(sharing(true, true));
    auto *reply = manager.get(request);
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 2000);
    QVERIFY2(reply->error() != NetworkError::NoError, qPrintable(reply->errorString()));
    QTest::qWait(20);
    QCOMPARE(server.requests().size(), 1);
    QCOMPARE(QCCurlMultiManager::instance()->runningRequestsCount(), 0);
    QCOMPARE(Access::activeShareBindings(QCCurlMultiManager::instance()), 0);
    qunsetenv(variable.constData());
    auto *recovery = healthy.get(request);
    QTRY_VERIFY_WITH_TIMEOUT(recovery->isFinished(), 2000);
    QCOMPARE(recovery->error(), NetworkError::NoError);
    QCOMPARE(recovery->readAll().value(), QByteArrayLiteral("reachable"));
    QCOMPARE(server.requests().size(), 2);
}

QTEST_MAIN(TestQCCurlMultiDomains)
