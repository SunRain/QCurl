#include "QCBlockingNetworkClient.h"
#include "QCNetworkAccessManager.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "private/QCNetworkRequestPolicy_p.h"
#include "qcurl_http_script_server.h"
#include "tst_QCStringContracts.h"

#include <QtTest>

#include <future>
#include <limits>

using namespace QCurl;

void TestQCStringContracts::effectiveHeaderValues_data()
{
    QTest::addColumn<bool>("encoding");
    QTest::addColumn<QByteArray>("value");
    QTest::addColumn<bool>("rawOverride");
    QTest::addColumn<QByteArray>("rawValue");
    QTest::addColumn<bool>("valid");
    for (bool encoding : {false, true}) {
        const auto category = encoding ? QByteArrayLiteral("encoding-")
                                       : QByteArrayLiteral("referer-");
        for (const auto byte : {0, 1, 9, 10, 13, 31, 127}) {
            const auto tag   = category + QByteArray::number(byte);
            const auto value = QByteArrayLiteral("safe") + static_cast<char>(byte) + "value";
            QTest::newRow(tag.constData())
                << encoding << value << false << QByteArray() << (byte == 9);
        }
        QTest::newRow((category + "legal").constData())
            << encoding << QByteArrayLiteral("identity") << false << QByteArray() << true;
        QTest::newRow((category + "raw-empty-wins").constData())
            << encoding << QByteArrayLiteral("safe\r\nX-Injected: yes") << true << QByteArray()
            << true;
        QTest::newRow((category + "raw-value-wins").constData())
            << encoding << QByteArrayLiteral("safe\r\nX-Injected: yes") << true
            << QByteArrayLiteral("identity") << true;
        QTest::newRow((category + "invalid-raw").constData())
            << encoding << QByteArrayLiteral("identity") << true
            << QByteArrayLiteral("safe\r\nX-Injected: yes") << false;
    }
}

void TestQCStringContracts::effectiveHeaderValues()
{
    QFETCH(bool, encoding);
    QFETCH(QByteArray, value);
    QFETCH(bool, rawOverride);
    QFETCH(QByteArray, rawValue);
    QFETCH(bool, valid);
    HttpScriptServer server({HttpScriptServer::response(200, "control")});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    auto *control = manager.get(QCNetworkRequest(server.url()));
    QTRY_VERIFY(control->isFinished());
    QCOMPARE(control->error(), NetworkError::NoError);
    QCOMPARE(server.requests().size(), 1);
    QCNetworkRequest request(server.url());
    const auto name = encoding ? QByteArrayLiteral("aCcEpT-EnCoDiNg")
                               : QByteArrayLiteral("rEfErEr");
    if (encoding) {
        request.setAcceptedEncodings({QString::fromUtf8(value)});
    } else {
        request.setReferer(QString::fromUtf8(value));
    }
    if (rawOverride) {
        request.setRawHeader(name, rawValue);
    }
    auto *reply = manager.get(request);
    QTRY_VERIFY(reply->isFinished());
    auto blocking = std::async(std::launch::async,
                               [request]() { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(blocking.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result   = blocking.get();
    const auto expected = valid ? NetworkError::NoError : NetworkError::InvalidRequest;
    QCOMPARE(reply->error(), expected);
    QCOMPARE(result.error(), expected);
    QCOMPARE(server.requests().size(), valid ? 3 : 1);
    QCOMPARE(server.connectionCount(), valid ? 3 : 1);
    if (!valid) {
        QVERIFY(reply->errorString().contains(QStringLiteral("control character")));
        QVERIFY(result.errorMessage().contains(QStringLiteral("control character")));
        QVERIFY(!reply->errorString().contains(QString::fromUtf8(value)));
        QVERIFY(!result.errorMessage().contains(QString::fromUtf8(value)));
    }
    for (const auto &wire : server.requests()) {
        QVERIFY(!wire.contains("X-Injected:"));
    }
}

void TestQCStringContracts::policyValidation_data()
{
    QTest::addColumn<int>("scenario");
    QTest::addColumn<QString>("failure");
    QTest::newRow("url-first") << 0 << QStringLiteral("HTTP/HTTPS");
    QTest::newRow("protocol-first") << 1 << QStringLiteral("HTTP/HTTPS");
    QTest::newRow("proxy-first") << 2 << QStringLiteral("explicit proxy");
    QTest::newRow("connect-first") << 3 << QStringLiteral("connect timeout");
    QTest::newRow("total") << 4 << QStringLiteral("total timeout");
    QTest::newRow("inactive-redirect-and-none-proxy") << 5 << QString();
    QTest::newRow("zero-timeouts") << 6 << QString();
    QTest::newRow("native-boundaries") << 7 << QString();
    if constexpr (std::numeric_limits<long>::digits
                  < std::numeric_limits<std::chrono::milliseconds::rep>::digits) {
        QTest::newRow("connect-overflow") << 8 << QStringLiteral("connect timeout");
        QTest::newRow("total-overflow") << 9 << QStringLiteral("total timeout");
    }
}

void TestQCStringContracts::policyValidation()
{
    QFETCH(int, scenario);
    QFETCH(QString, failure);
    QCNetworkRequest request(QUrl(QStringLiteral("https://example.test/?private-query")));
    QCNetworkProxyConfig proxy;
    proxy.setType(QCNetworkProxyConfig::ProxyType::Http);
    proxy.setUserName(QStringLiteral("private-user"));
    if (scenario <= 2) {
        request.setProxyConfig(proxy);
    }
    if (scenario == 0) {
        request.setUrl(QUrl(QStringLiteral("file:///private-path")));
    }
    if (scenario == 1 || scenario == 5) {
        request.setFollowLocation(scenario == 1);
        request.setAllowedRedirectProtocols(QCNetworkProtocols::fromInt(4));
    }
    if (scenario <= 3) {
        request.setConnectTimeout(std::chrono::milliseconds(-1));
    }
    if (scenario <= 4) {
        request.setTimeout(std::chrono::milliseconds(-1));
    }
    if (scenario == 5) {
        proxy.setType(QCNetworkProxyConfig::ProxyType::None);
        request.setProxyConfig(proxy);
        request.setFollowLocation(false);
    }
    if (scenario == 6) {
        request.setConnectTimeout(std::chrono::milliseconds(0));
        request.setTimeout(std::chrono::milliseconds(0));
    }
    if (scenario == 7) {
        request.setConnectTimeout(std::chrono::milliseconds(std::numeric_limits<long>::max()));
        request.setTimeout(std::chrono::milliseconds(std::numeric_limits<long>::max()));
        QCOMPARE(request.setMaxDownloadBytesPerSec(std::numeric_limits<qint64>::max()),
                 QCNetworkConfigUpdateResult::Applied);
    }
    if (scenario >= 8) {
        const auto value = std::chrono::milliseconds::max();
        if (scenario == 8) {
            request.setConnectTimeout(value);
        } else {
            request.setTimeout(value);
        }
    }
    const auto result = Internal::compileRequestPolicy(request);
    QCOMPARE(result.policy.has_value(), failure.isEmpty());
    QVERIFY2(result.failure.contains(failure), qPrintable(result.failure));
    QVERIFY(!result.failure.contains(QStringLiteral("private-")));
    if (scenario == 6) {
        QVERIFY(!result.policy->timeout.connectMilliseconds);
        QVERIFY(!result.policy->timeout.totalMilliseconds);
    }
    if (scenario == 7) {
        QCOMPARE(result.policy->timeout.totalMilliseconds.value(), std::numeric_limits<long>::max());
        QCOMPARE(result.policy->transfer.downloadBytesPerSecond.value(),
                 static_cast<curl_off_t>(std::numeric_limits<qint64>::max()));
    }
}

void TestQCStringContracts::sensitiveRedirectAuthorization_data()
{
    QTest::addColumn<QByteArray>("header");
    QTest::addColumn<bool>("follow");
    QTest::addColumn<bool>("requestConsent");
    QTest::addColumn<bool>("authConsent");
    QTest::addColumn<bool>("unrestricted");
    QTest::newRow("no-sensitive") << QByteArray() << true << true << false << false;
    QTest::newRow("effective-auth") << QByteArray() << true << false << true << true;
    QTest::newRow("raw-auth-overrides-consent")
        << QByteArray("Authorization") << true << false << true << false;
    for (const auto &name : {"Authorization", "Proxy-Authorization", "Cookie", "Set-Cookie"}) {
        QTest::newRow(name) << QByteArray(name) << true << true << false << true;
    }
    QTest::newRow("redirect-disabled") << QByteArray("Cookie") << false << true << false << false;
    QTest::newRow("consent-missing") << QByteArray("Cookie") << true << false << false << false;
}

void TestQCStringContracts::sensitiveRedirectAuthorization()
{
    QFETCH(QByteArray, header);
    QFETCH(bool, follow);
    QFETCH(bool, requestConsent);
    QFETCH(bool, authConsent);
    QFETCH(bool, unrestricted);
    QCNetworkRequest request(QUrl(QStringLiteral("https://example.test/")));
    request.setFollowLocation(follow);
    request.setAllowUnrestrictedSensitiveHeadersOnRedirect(requestConsent);
    if (!header.isEmpty()) {
        request.setRawHeader(header, {});
    }
    if (authConsent) {
        QCNetworkHttpAuthConfig auth;
        auth.setUserName(QStringLiteral("user"));
        auth.setAllowUnrestrictedAuth(true);
        request.setHttpAuth(auth);
    }
    const auto result = Internal::compileRequestPolicy(request);
    QVERIFY(result.policy);
    QCOMPARE(result.policy->headers.unrestrictedAuth, unrestricted);
    QCOMPARE(result.policy->headers.credentials.has_value(), authConsent && header.isEmpty());
}
