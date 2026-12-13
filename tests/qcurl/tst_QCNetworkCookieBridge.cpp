/**
 * @file tst_QCNetworkCookieBridge.cpp
 * @brief Cookie bridge（share cookie store）离线门禁
 */

#include "tst_QCNetworkCookieBridge.h"

#include "QCNetworkAccessManager.h"

#include <QDateTime>
#include <QTimeZone>
#include <QtTest>

using namespace QCurl;

namespace {

QStringList *g_capturedWarnings = nullptr;

void captureWarnings(QtMsgType type, const QMessageLogContext &, const QString &message)
{
    if (type == QtWarningMsg && g_capturedWarnings) {
        g_capturedWarnings->append(message);
    }
}

class WarningCapture final
{
public:
    WarningCapture()
        : m_previous(qInstallMessageHandler(captureWarnings))
    {
        g_capturedWarnings = &messages;
    }

    ~WarningCapture()
    {
        g_capturedWarnings = nullptr;
        qInstallMessageHandler(m_previous);
    }

    QStringList messages;

private:
    QtMessageHandler m_previous;
};

bool hasCookie(const QList<QCCookie> &cookies, const QByteArray &name, const QByteArray &value)
{
    for (const QCCookie &c : cookies) {
        if (c.name() == name && c.value() == value) {
            return true;
        }
    }
    return false;
}

} // namespace

void TestQCNetworkCookieBridge::cleanup()
{
    qunsetenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR");
    qunsetenv("QCURL_TEST_FORCE_SHARE_OPTION_ERROR");
}

void TestQCNetworkCookieBridge::secureCookieExportUsesSafeSchemes_data()
{
    QTest::addColumn<QString>("scheme");
    QTest::addColumn<bool>("included");
    QTest::newRow("http") << QStringLiteral("http") << false;
    QTest::newRow("ws") << QStringLiteral("ws") << false;
    QTest::newRow("https") << QStringLiteral("https") << true;
    QTest::newRow("wss") << QStringLiteral("wss") << true;
    QTest::newRow("no-scheme") << QString() << true;
}

void TestQCNetworkCookieBridge::secureCookieExportUsesSafeSchemes()
{
    QFETCH(QString, scheme);
    QFETCH(bool, included);
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig config;
    config.setShareCookies(true);
    manager.setShareHandleConfig(config);
    QCCookie secure("secure", "value");
    secure.setDomain(QStringLiteral("example.com"));
    secure.setPath(QStringLiteral("/"));
    secure.setSecure(true);
    QString error;
    QVERIFY(manager.importCookies({secure}, QUrl(QStringLiteral("https://example.com/")), &error));
    QUrl filter;
    filter.setScheme(scheme);
    filter.setHost(QStringLiteral("example.com"));
    filter.setPath(QStringLiteral("/"));
    const auto cookies = manager.exportCookies(filter, &error);
    QVERIFY2(cookies.has_value(), qPrintable(error));
    QCOMPARE(hasCookie(*cookies, "secure", "value"), included);
}

void TestQCNetworkCookieBridge::testImportExportRoundTrip()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCCookie sid("sid", "abc");
    sid.setDomain("example.com");
    sid.setPath("/foo");
    sid.setSecure(true);
    sid.setHttpOnly(true);
    sid.setExpirationDate(QDateTime::fromSecsSinceEpoch(1893456000, QTimeZone::utc()));

    QString err;
    QVERIFY(manager.importCookies({sid}, QUrl("https://example.com/"), &err));

    const auto exported = manager.exportCookies(QUrl("https://example.com/foo/bar"), &err);
    QVERIFY2(exported.has_value(), qPrintable(err));
    QVERIFY(!exported->isEmpty());

    for (const QCCookie &c : exported.value()) {
        if (c.name() == QByteArray("sid") && c.value() == QByteArray("abc")) {
            QVERIFY(c.isSecure());
            QVERIFY(c.isHttpOnly());
            QCOMPARE(c.expirationDate().toSecsSinceEpoch(), sid.expirationDate().toSecsSinceEpoch());
            break;
        }
    }
    QVERIFY(hasCookie(exported.value(), "sid", "abc"));
}

void TestQCNetworkCookieBridge::testExportFilter_HostAndPathIsolation()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCCookie hostOnly("hostonly", "1");
    hostOnly.setDomain("example.com");
    hostOnly.setPath("/foo");

    QCCookie domainCookie("domain", "1");
    domainCookie.setDomain(".example.com");
    domainCookie.setPath("/foo");

    QString err;
    QVERIFY(manager.importCookies({hostOnly, domainCookie}, QUrl("https://example.com/"), &err));

    const auto ex1 = manager.exportCookies(QUrl("https://example.com/foo/bar"), &err);
    QVERIFY2(ex1.has_value(), qPrintable(err));
    QVERIFY(hasCookie(ex1.value(), "hostonly", "1"));
    QVERIFY(hasCookie(ex1.value(), "domain", "1"));

    const auto ex2 = manager.exportCookies(QUrl("https://sub.example.com/foo/bar"), &err);
    QVERIFY2(ex2.has_value(), qPrintable(err));
    QVERIFY(!hasCookie(ex2.value(), "hostonly", "1"));
    QVERIFY(hasCookie(ex2.value(), "domain", "1"));

    // 路径匹配要求边界正确：/foo 不应匹配 /foobar
    const auto ex3 = manager.exportCookies(QUrl("https://example.com/foobar"), &err);
    QVERIFY2(ex3.has_value(), qPrintable(err));
    QVERIFY(!hasCookie(ex3.value(), "hostonly", "1"));
    QVERIFY(!hasCookie(ex3.value(), "domain", "1"));
}

void TestQCNetworkCookieBridge::expiredImportsDeleteExisting_data()
{
    QTest::addColumn<qint64>("epoch");
    QTest::newRow("epoch") << qint64(0);
    QTest::newRow("before-epoch") << qint64(-1);
    QTest::newRow("expired") << qint64(1);
}

void TestQCNetworkCookieBridge::expiredImportsDeleteExisting()
{
    QFETCH(qint64, epoch);
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig config;
    config.setShareCookies(true);
    manager.setShareHandleConfig(config);
    const QUrl origin("https://example.com/");
    QCCookie cookie("expires", "old");
    QString error;
    QVERIFY(manager.importCookies({cookie}, origin, &error));
    cookie.setExpirationDate(QDateTime::fromSecsSinceEpoch(epoch, QTimeZone::utc()));
    QVERIFY(manager.importCookies({cookie}, origin, &error));
    auto result = manager.exportCookies(origin, &error);
    QVERIFY(result);
    QVERIFY(!hasCookie(*result, "expires", "old"));
    QCCookie session("session-test", "valid");
    cookie.setExpirationDate(QDateTime::currentDateTimeUtc().addDays(1));
    QVERIFY(manager.importCookies({cookie, session}, origin, &error));
    result = manager.exportCookies(origin, &error);
    QVERIFY(result);
    QVERIFY(hasCookie(*result, "expires", "old"));
    QVERIFY(hasCookie(*result, "session-test", "valid"));
}

void TestQCNetworkCookieBridge::testClearAllCookies()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCCookie sid("sid", "abc");
    sid.setDomain("example.com");
    sid.setPath("/");

    QString err;
    QVERIFY(manager.importCookies({sid}, QUrl("https://example.com/"), &err));
    auto exported = manager.exportCookies(QUrl("https://example.com/"), &err);
    QVERIFY2(exported.has_value(), qPrintable(err));
    QVERIFY(!exported->isEmpty());

    QVERIFY2(manager.clearAllCookies(&err), qPrintable(err));
    exported = manager.exportCookies(QUrl("https://example.com/"), &err);
    QVERIFY2(exported.has_value(), qPrintable(err));
    QVERIFY(exported->isEmpty());
}

void TestQCNetworkCookieBridge::testImportRejectsInvalidCookieBeforeMutation()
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

    QCCookie invalid("bad\tname", "secret-cookie-value");
    invalid.setDomain("example.com");
    invalid.setPath("/");
    const auto future = manager.importCookiesAsync({invalid}, QUrl("https://example.com/"));
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    const auto result = future.result();
    QCOMPARE(result.policyCode(), QStringLiteral("cookie.invalid_input"));
    QVERIFY(!result.error().contains(QStringLiteral("secret-cookie-value")));

    const auto exported = manager.exportCookies(QUrl("https://example.com/"), &error);
    QVERIFY2(exported.has_value(), qPrintable(error));
    QVERIFY(hasCookie(*exported, "baseline", "kept"));
}

void TestQCNetworkCookieBridge::testRequiredSetupOptionFailureIsStructuredAndRedacted()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);
    qputenv("QCURL_TEST_FORCE_COOKIE_OPTION_ERROR", "setup:CURLOPT_COOKIEFILE");

    QCCookie cookie("session", "top-secret");
    cookie.setDomain("example.com");
    cookie.setPath("/");
    WarningCapture warnings;
    const auto future = manager.importCookiesAsync({cookie},
                                                   QUrl("https://example.com/private/path"));
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    const auto result = future.result();
    QCOMPARE(result.policyCode(), QStringLiteral("cookie.required_option_failed"));
    QVERIFY(result.error().contains(QStringLiteral("CURLOPT_COOKIEFILE")));
    QVERIFY(!result.error().contains(QStringLiteral("top-secret")));
    QVERIFY(!result.error().contains(QStringLiteral("/private/path")));
    const QString logged = warnings.messages.join(QLatin1Char('\n'));
    QVERIFY(logged.contains(QStringLiteral("cookie.required_option_failed")));
    QVERIFY(!logged.contains(QStringLiteral("top-secret")));
    QVERIFY(!logged.contains(QStringLiteral("/private/path")));
}

QTEST_MAIN(TestQCNetworkCookieBridge)
