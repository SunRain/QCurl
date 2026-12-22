#include "QCNetworkAccessManager.h"
#include "QCNetworkLogger.h"
#include "tst_QCNetworkCookieBridge.h"

#include <QtTest>

#include <algorithm>

using namespace QCurl;

namespace {

class DispatchOnDestruction final : public QCNetworkLogger
{
public:
    DispatchOnDestruction(QObject *receiver, bool dispatch, bool &destroyed)
        : m_receiver(receiver)
        , m_dispatch(dispatch)
        , m_destroyed(destroyed)
    {}

    ~DispatchOnDestruction() override
    {
        m_destroyed = true;
        if (m_dispatch) {
            QCoreApplication::sendPostedEvents(m_receiver, QEvent::MetaCall);
        }
    }

    [[nodiscard]] QCNetworkLogResult log(const NetworkLogEntry &) override { return {}; }

private:
    QObject *m_receiver;
    bool m_dispatch;
    bool &m_destroyed;
};

bool hasCookie(const QList<QCCookie> &cookies, const QByteArray &name, const QByteArray &value)
{
    return std::any_of(cookies.cbegin(), cookies.cend(), [&](const QCCookie &cookie) {
        return cookie.name() == name && cookie.value() == value;
    });
}

} // namespace

void TestQCNetworkCookieBridge::pendingCommandsDuringDestruction_data()
{
    QTest::addColumn<bool>("dispatch");
    QTest::newRow("normal") << false;
    QTest::newRow("nested-dispatch") << true;
}

void TestQCNetworkCookieBridge::pendingCommandsDuringDestruction()
{
    QFETCH(bool, dispatch);
    bool destroyed = false;
    auto manager   = std::make_unique<QCNetworkAccessManager>();
    manager->setLogger(
        QCNetworkLoggerHandle::create<DispatchOnDestruction>(manager.get(), dispatch, destroyed));
    const auto imported = manager->importCookiesAsync({});
    const auto exported = manager->exportCookiesAsync();
    const auto cleared  = manager->clearAllCookiesAsync();
    QVERIFY(!imported.isFinished() && !exported.isFinished() && !cleared.isFinished());
    manager.reset();
    QVERIFY(destroyed);
    const auto verify = [](const auto &future) {
        QVERIFY(future.isFinished());
        QCOMPARE(future.resultCount(), 1);
        QCOMPARE(future.result().errorCode(), QCCookieAsyncError::ManagerDestroyed);
    };
    verify(imported);
    verify(exported);
    verify(cleared);
}

void TestQCNetworkCookieBridge::failureResultPolicyCode_data()
{
    QTest::addColumn<QCCookieAsyncError>("code");
    QTest::addColumn<QCCookieAsyncError>("normalized");
    QTest::addColumn<QString>("expectedPolicy");
    const auto policy = QStringLiteral("cookie.policy");
    QTest::newRow("manager-destroyed") << QCCookieAsyncError::ManagerDestroyed
                                       << QCCookieAsyncError::ManagerDestroyed << QString();
    QTest::newRow("dispatch-failed")
        << QCCookieAsyncError::DispatchFailed << QCCookieAsyncError::DispatchFailed << QString();
    QTest::newRow("cancelled") << QCCookieAsyncError::Cancelled << QCCookieAsyncError::Cancelled
                               << QString();
    QTest::newRow("business-error")
        << QCCookieAsyncError::BusinessError << QCCookieAsyncError::BusinessError << policy;
    QTest::newRow("none-is-business-error")
        << QCCookieAsyncError::None << QCCookieAsyncError::BusinessError << policy;
}

void TestQCNetworkCookieBridge::failureResultPolicyCode()
{
    QFETCH(QCCookieAsyncError, code);
    QFETCH(QCCookieAsyncError, normalized);
    QFETCH(QString, expectedPolicy);
    const auto error     = QStringLiteral("操作未完成");
    const auto policy    = QStringLiteral("cookie.policy");
    const auto operation = QCCookieOperationResult::failure(code, error, policy);
    const auto exported  = QCCookieExportResult::failure(code, error, policy);
    QVERIFY(!operation.isSuccess());
    QVERIFY(!exported.isSuccess());
    QCOMPARE(operation.errorCode(), normalized);
    QCOMPARE(exported.errorCode(), normalized);
    QCOMPARE(operation.policyCode(), expectedPolicy);
    QCOMPARE(exported.policyCode(), expectedPolicy);
    QCOMPARE(operation.error(), error);
    QCOMPARE(exported.error(), error);
    QVERIFY(exported.cookies().isEmpty());
}

void TestQCNetworkCookieBridge::testRequiredEasyShareOptionFailure()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);
    qputenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR", "setup:CURLOPT_SHARE");

    QCCookie cookie("session", "secret");
    cookie.setDomain("example.com");
    cookie.setPath("/");
    const auto future = manager.importCookiesAsync({cookie}, QUrl("https://example.com/"));
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    const auto result = future.result();
    QCOMPARE(result.policyCode(), QStringLiteral("cookie.required_option_failed"));
    QVERIFY(result.error().contains(QStringLiteral("CURLOPT_SHARE")));
    QVERIFY(!result.error().contains(QStringLiteral("secret")));
}

void TestQCNetworkCookieBridge::testRequiredShareCookieOptionFailure()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);
    qputenv("QCURL_TEST_FORCE_SHARE_OPTION_ERROR", "CURLSHOPT_SHARE:CURL_LOCK_DATA_COOKIE");

    QCCookie cookie("session", "secret");
    cookie.setDomain("example.com");
    cookie.setPath("/");
    const auto future = manager.importCookiesAsync({cookie}, QUrl("https://example.com/"));
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    const auto result = future.result();
    QCOMPARE(result.policyCode(), QStringLiteral("cookie.required_option_failed"));
    QVERIFY(result.error().contains(QStringLiteral("CURLSHOPT_SHARE")));
    QVERIFY(result.error().contains(QStringLiteral("CURL_LOCK_DATA_COOKIE")));
    QVERIFY(!result.error().contains(QStringLiteral("secret")));
}

void TestQCNetworkCookieBridge::testExportRequiredSetupOptionFailure()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCCookie baseline("baseline", "kept");
    baseline.setDomain("example.com");
    baseline.setPath("/");
    QString error;
    QVERIFY2(manager.importCookies({baseline}, QUrl("https://example.com/"), &error),
             qPrintable(error));

    qputenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR", "setup:CURLOPT_COOKIEFILE");
    const auto future = manager.exportCookiesAsync(QUrl("https://example.com/"));
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    const auto result = future.result();
    QCOMPARE(result.policyCode(), QStringLiteral("cookie.required_option_failed"));
    QVERIFY(result.error().contains(QStringLiteral("CURLOPT_COOKIEFILE")));
    QVERIFY(result.cookies().isEmpty());
}

void TestQCNetworkCookieBridge::testRequiredClearAllFailurePreservesStore()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCCookie baseline("baseline", "kept");
    baseline.setDomain("example.com");
    baseline.setPath("/");
    QString error;
    QVERIFY2(manager.importCookies({baseline}, QUrl("https://example.com/"), &error),
             qPrintable(error));

    qputenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR", "clear:CURLOPT_COOKIELIST:1");
    const auto future = manager.clearAllCookiesAsync();
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    const auto result = future.result();
    QCOMPARE(result.policyCode(), QStringLiteral("cookie.clear_failed"));
    QVERIFY(result.error().contains(QStringLiteral("CURLOPT_COOKIELIST")));

    qunsetenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR");
    const auto exported = manager.exportCookies(QUrl("https://example.com/"), &error);
    QVERIFY2(exported.has_value(), qPrintable(error));
    QVERIFY(hasCookie(*exported, "baseline", "kept"));
}

void TestQCNetworkCookieBridge::testRequiredClearFlushFailureIsPersistenceFailure()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCCookie baseline("baseline", "kept");
    baseline.setDomain("example.com");
    baseline.setPath("/");
    QString error;
    QVERIFY2(manager.importCookies({baseline}, QUrl("https://example.com/"), &error),
             qPrintable(error));

    qputenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR", "persist:CURLOPT_COOKIELIST:1");
    const auto future = manager.clearAllCookiesAsync();
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    const auto result = future.result();
    QCOMPARE(result.policyCode(), QStringLiteral("cookie.persistence_failed"));
    QVERIFY(result.error().contains(QStringLiteral("CURLOPT_COOKIELIST")));
}

void TestQCNetworkCookieBridge::testPartialImportFailureRollsBackSnapshot()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCCookie baseline("baseline", "kept");
    baseline.setDomain("example.com");
    baseline.setPath("/");
    QString error;
    QVERIFY2(manager.importCookies({baseline}, QUrl("https://example.com/"), &error),
             qPrintable(error));

    QCCookie first("first", "one");
    first.setDomain("example.com");
    first.setPath("/");
    QCCookie second("second", "two");
    second.setDomain("example.com");
    second.setPath("/");
    qputenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR", "apply:CURLOPT_COOKIELIST:2");
    const auto future = manager.importCookiesAsync({first, second}, QUrl("https://example.com/"));
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    const auto result = future.result();
    QCOMPARE(result.policyCode(), QStringLiteral("cookie.apply_failed_rolled_back"));

    qunsetenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR");
    const auto exported = manager.exportCookies(QUrl("https://example.com/"), &error);
    QVERIFY2(exported.has_value(), qPrintable(error));
    QVERIFY(hasCookie(*exported, "baseline", "kept"));
    QVERIFY(!hasCookie(*exported, "first", "one"));
    QVERIFY(!hasCookie(*exported, "second", "two"));
}

void TestQCNetworkCookieBridge::testSnapshotFailureRejectsBeforeMutation()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCCookie baseline("baseline", "kept");
    baseline.setDomain("example.com");
    baseline.setPath("/");
    QString error;
    QVERIFY2(manager.importCookies({baseline}, QUrl("https://example.com/"), &error),
             qPrintable(error));

    QCCookie candidate("candidate", "not-applied");
    candidate.setDomain("example.com");
    candidate.setPath("/");
    qputenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR", "snapshot:CURLINFO_COOKIELIST:1");
    const auto future = manager.importCookiesAsync({candidate}, QUrl("https://example.com/"));
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    QCOMPARE(future.result().policyCode(), QStringLiteral("cookie.snapshot_failed"));

    qunsetenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR");
    const auto exported = manager.exportCookies(QUrl("https://example.com/"), &error);
    QVERIFY2(exported.has_value(), qPrintable(error));
    QVERIFY(hasCookie(*exported, "baseline", "kept"));
    QVERIFY(!hasCookie(*exported, "candidate", "not-applied"));
}

void TestQCNetworkCookieBridge::testRollbackFailurePoisonsCookieStore()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCCookie first("first", "one");
    first.setDomain("example.com");
    first.setPath("/");
    QCCookie second("second", "two");
    second.setDomain("example.com");
    second.setPath("/");
    qputenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR",
            "apply:CURLOPT_COOKIELIST:2,rollback:CURLOPT_COOKIELIST:1");
    const auto future = manager.importCookiesAsync({first, second}, QUrl("https://example.com/"));
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    const auto result = future.result();
    QCOMPARE(result.policyCode(), QStringLiteral("cookie.rollback_failed"));

    qunsetenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR");
    const auto exportFuture = manager.exportCookiesAsync(QUrl("https://example.com/"));
    QTRY_VERIFY_WITH_TIMEOUT(exportFuture.isFinished(), 1000);
    QCOMPARE(exportFuture.result().policyCode(), QStringLiteral("cookie.store_poisoned"));
}

void TestQCNetworkCookieBridge::testFlushFailureIsPersistenceFailure()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);
    qputenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR", "persist:CURLOPT_COOKIELIST:1");

    QCCookie cookie("session", "secret");
    cookie.setDomain("example.com");
    cookie.setPath("/");
    const auto future = manager.importCookiesAsync({cookie}, QUrl("https://example.com/"));
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    const auto result = future.result();
    QCOMPARE(result.policyCode(), QStringLiteral("cookie.persistence_failed"));
    QVERIFY(result.error().contains(QStringLiteral("CURLOPT_COOKIELIST")));
    QVERIFY(!result.error().contains(QStringLiteral("secret")));
    qunsetenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR");
    const auto exported = manager.exportCookies();
    QVERIFY(exported.has_value());
    QVERIFY(hasCookie(*exported, cookie.name(), cookie.value()));
}
