/**
 * @file tst_QCNetworkRequest.cpp
 * @brief QCNetworkRequest 单元测试
 */

#include "QCNetworkDiagnosticQueryPolicy.h"
#include "QCNetworkLaneKey.h"
#include "QCNetworkProxyConfig.h"
#include "QCNetworkRequest.h"
#include "QCNetworkRequestPriority.h"
#include "QCNetworkRetryPolicy.h"
#include "QCNetworkSslConfig.h"
#include "QCNetworkTimeoutConfig.h"
#include "private/QCNetworkRequestPolicy_p.h"

#include <QtTest/QtTest>

#include <chrono>
#include <limits>

using namespace QCurl;

class TestQCNetworkRequest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    // 构造函数测试
    void testConstructor();
    void testConstructorWithUrl();

    // URL 测试
    void testUrl();

    // Header 测试
    void testSetRawHeader();
    void testRawHeader();
    void testRawHeadersPreserveOrderAndDuplicates();
    void testRawHeadersCopyOnWrite();

    // Range 测试
    void testSetRange_data();
    void testSetRange();
    void testRangeStart();
    void testRangeEnd();

    // Follow Location 测试
    void testSetFollowLocation();
    void testFollowLocation();

    void testRedirectConfig();
    void testTransferConfig();
    void testRequestConfigRejectsInvalidValuesTransactionally();

    // lane 测试
    void testLaneDefaults();
    void testSetLane();
    void testSetLaneAcceptsInvalidLaneAsFailClosedSnapshot();
    void testCopyAndEqualityPreserveLane();
    void testEqualityIgnoresExecutionConfigFamily();
    void testEqualityIgnoresHeaderNameCase();
    void testDiagnosticQueryPolicyValueSemantics();

    // P1：Expect: 100-continue
    void testExpect100ContinueTimeoutDefaults();
    void testSetExpect100ContinueTimeout();
};

void TestQCNetworkRequest::initTestCase()
{
    qDebug() << "初始化 QCNetworkRequest 测试套件";
}

void TestQCNetworkRequest::cleanupTestCase()
{
    qDebug() << "清理 QCNetworkRequest 测试套件";
}

void TestQCNetworkRequest::testConstructor()
{
    QCNetworkRequest request;
    QVERIFY(request.url().isEmpty());
}

void TestQCNetworkRequest::testDiagnosticQueryPolicyValueSemantics()
{
    QCNetworkRequest request(QUrl(QStringLiteral("https://example.invalid/path?page=2#fragment")));
    QCOMPARE(request.diagnosticQueryPolicy(), QCNetworkDiagnosticQueryPolicy::Redacted);
    auto copy = request;
    QCOMPARE(&copy.setDiagnosticQueryPolicy(QCNetworkDiagnosticQueryPolicy::Full), &copy);
    QCOMPARE(copy.diagnosticQueryPolicy(), QCNetworkDiagnosticQueryPolicy::Full);
    QCOMPARE(request.diagnosticQueryPolicy(), QCNetworkDiagnosticQueryPolicy::Redacted);
    QCOMPARE(request, copy);
    QCOMPARE(request.url(), copy.url());
    QCNetworkRequest assigned;
    assigned = copy;
    copy.setDiagnosticQueryPolicy(QCNetworkDiagnosticQueryPolicy::Redacted);
    QCOMPARE(assigned.diagnosticQueryPolicy(), QCNetworkDiagnosticQueryPolicy::Full);
}

void TestQCNetworkRequest::testConstructorWithUrl()
{
    QUrl testUrl("https://example.com/api");
    QCNetworkRequest request(testUrl);
    QCOMPARE(request.url(), testUrl);
}

void TestQCNetworkRequest::testUrl()
{
    QUrl testUrl("https://httpbin.org/get");
    QCNetworkRequest request(testUrl);
    QCOMPARE(request.url(), testUrl);
    QCOMPARE(request.url().toString(), QStringLiteral("https://httpbin.org/get"));
}

void TestQCNetworkRequest::testSetRawHeader()
{
    QCNetworkRequest request;
    request.setRawHeader("User-Agent", "QCurl-Test/1.0");
    request.setRawHeader("Accept", "application/json");

    QCOMPARE(request.rawHeader("User-Agent"), QByteArray("QCurl-Test/1.0"));
    QCOMPARE(request.rawHeader("Accept"), QByteArray("application/json"));
}

void TestQCNetworkRequest::testRawHeader()
{
    QCNetworkRequest request;
    QVERIFY(request.rawHeader("NonExistent").isEmpty());

    request.setRawHeader("Content-Type", "text/html");
    QCOMPARE(request.rawHeader("Content-Type"), QByteArray("text/html"));
}

void TestQCNetworkRequest::testRawHeadersPreserveOrderAndDuplicates()
{
    QCNetworkRequest request;
    const QList<RawHeaderPair> appendedHeaders = {{"X-Before", "before"},
                                                  {"X-Z", "first"},
                                                  {"X-A", "middle"},
                                                  {"x-z", "last"},
                                                  {"X-End", "end"}};
    for (const auto &[name, value] : appendedHeaders) {
        QCOMPARE(&request.appendRawHeader(name, value), &request);
    }
    QCOMPARE(request.rawHeaders(), appendedHeaders);
    QCOMPARE(request.rawHeader("X-Z"), QByteArrayLiteral("last"));

    QCOMPARE(&request.setRawHeader("x-Z", "replacement"), &request);
    const QList<RawHeaderPair> replacedHeaders = {{"X-Before", "before"},
                                                  {"x-Z", "replacement"},
                                                  {"X-A", "middle"},
                                                  {"X-End", "end"}};
    QCOMPARE(request.rawHeaders(), replacedHeaders);
    QCOMPARE(request.rawHeader("X-Z"), QByteArrayLiteral("replacement"));

    request.setRawHeader("X-New", "new");
    QCOMPARE(request.rawHeaders().last(), RawHeaderPair("X-New", "new"));
    request.appendRawHeader("X-Z", {});
    QVERIFY(request.rawHeader("x-z").isEmpty());
    QCOMPARE(request.rawHeaders().size(), 6);
}

void TestQCNetworkRequest::testRawHeadersCopyOnWrite()
{
    QCNetworkRequest original;
    original.appendRawHeader("X-Value", "one");
    original.appendRawHeader("X-Value", "two");
    QCNetworkRequest copy(original);

    copy.setRawHeader("x-value", "changed");
    copy.appendRawHeader("X-Other", "three");

    QCOMPARE(original.rawHeaders().size(), 2);
    QCOMPARE(original.rawHeaders().at(0), RawHeaderPair("X-Value", "one"));
    QCOMPARE(original.rawHeaders().at(1), RawHeaderPair("X-Value", "two"));
    QCOMPARE(copy.rawHeaders().size(), 2);
    QCOMPARE(copy.rawHeaders().at(0), RawHeaderPair("x-value", "changed"));
    QCOMPARE(copy.rawHeaders().at(1), RawHeaderPair("X-Other", "three"));

    QCNetworkRequest assigned;
    assigned = original;
    assigned.appendRawHeader("X-Extra", "four");
    QCOMPARE(assigned.rawHeaders().size(), 3);
    QCOMPARE(original.rawHeaders().size(), 2);

    auto headerSnapshot      = original.rawHeaders();
    headerSnapshot[0].second = "snapshot-only";
    QCOMPARE(original.rawHeader("X-Value"), QByteArrayLiteral("two"));
    QCOMPARE(original.rawHeaders().at(0), RawHeaderPair("X-Value", "one"));
}

void TestQCNetworkRequest::testSetRange_data()
{
    QTest::addColumn<qint64>("start");
    QTest::addColumn<qint64>("end");
    QTest::addColumn<QByteArray>("expectedRange");
    QTest::newRow("small") << qint64(100) << qint64(500) << QByteArray("100-500");
    QTest::newRow("above-two-gib")
        << qint64(2147483648LL) << qint64(4294967296LL) << QByteArray("2147483648-4294967296");
    QTest::newRow("maximum") << std::numeric_limits<qint64>::max()
                             << std::numeric_limits<qint64>::max()
                             << QByteArray("9223372036854775807-9223372036854775807");
    QTest::newRow("unset") << qint64(-1) << qint64(-1) << QByteArray();
    QTest::newRow("reversed") << qint64(500) << qint64(100) << QByteArray();
}

void TestQCNetworkRequest::testSetRange()
{
    QFETCH(qint64, start);
    QFETCH(qint64, end);
    QFETCH(QByteArray, expectedRange);
    QCNetworkRequest request(QUrl(QStringLiteral("https://example.invalid/range")));
    request.setRange(start, end);
    QCOMPARE(request.rangeStart(), start);
    QCOMPARE(request.rangeEnd(), end);

    const auto result = Internal::compileRequestPolicy(request);
    QVERIFY2(result.policy.has_value(), qPrintable(result.failure));
    if (expectedRange.isEmpty()) {
        QVERIFY(!result.policy->transfer.range.has_value());
    } else {
        QCOMPARE(result.policy->transfer.range, std::optional<QByteArray>(expectedRange));
    }
}

void TestQCNetworkRequest::testRangeStart()
{
    QCNetworkRequest request;
    QCOMPARE(request.rangeStart(), -1); // 默认值

    request.setRange(0, 1024);
    QCOMPARE(request.rangeStart(), 0);
}

void TestQCNetworkRequest::testRangeEnd()
{
    QCNetworkRequest request;
    QCOMPARE(request.rangeEnd(), -1); // 默认值

    request.setRange(0, 1024);
    QCOMPARE(request.rangeEnd(), 1024);
}

void TestQCNetworkRequest::testSetFollowLocation()
{
    QCNetworkRequest request;
    request.setFollowLocation(true);
    QVERIFY(request.followLocation());

    request.setFollowLocation(false);
    QVERIFY(!request.followLocation());
}

void TestQCNetworkRequest::testFollowLocation()
{
    QCNetworkRequest request;
    QVERIFY(!request.followLocation());
}

void TestQCNetworkRequest::testRedirectConfig()
{
    QCNetworkRequest request;
    QVERIFY(!request.followLocation());
    QVERIFY(!request.maxRedirects().has_value());
    QCOMPARE(request.postRedirectPolicy(), QCNetworkPostRedirectPolicy::Default);
    QVERIFY(!request.autoRefererEnabled());
    QVERIFY(request.referer().isEmpty());
    QVERIFY(!request.allowUnrestrictedSensitiveHeadersOnRedirect());

    QCNetworkRedirectConfig defaultConfig;
    QVERIFY(!defaultConfig.followLocation());

    QCNetworkRedirectConfig config;
    config.setFollowLocation(false);
    QCOMPARE(config.setMaxRedirects(4), QCNetworkConfigUpdateResult::Applied);
    config.setPostRedirectPolicy(QCNetworkPostRedirectPolicy::KeepPost302);
    config.setAutoRefererEnabled(true);
    config.setReferer(QStringLiteral("https://example.com/from"));
    config.setAllowUnrestrictedSensitiveHeadersOnRedirect(true);
    request.setRedirectConfig(config);

    QCOMPARE(request.followLocation(), false);
    QCOMPARE(request.maxRedirects().value_or(-1), 4);
    QCOMPARE(request.postRedirectPolicy(), QCNetworkPostRedirectPolicy::KeepPost302);
    QVERIFY(request.autoRefererEnabled());
    QCOMPARE(request.referer(), QStringLiteral("https://example.com/from"));
    QVERIFY(request.allowUnrestrictedSensitiveHeadersOnRedirect());

    QCOMPARE(request.setMaxRedirects(-1), QCNetworkConfigUpdateResult::InvalidArgument);
    QCOMPARE(request.maxRedirects(), std::optional<int>(4));
}

void TestQCNetworkRequest::testTransferConfig()
{
    QCNetworkRequest request;
    QVERIFY(!request.autoDecompressionEnabled());
    QVERIFY(request.acceptedEncodings().isEmpty());
    QVERIFY(!request.maxDownloadBytesPerSec().has_value());
    QVERIFY(!request.maxUploadBytesPerSec().has_value());
    QVERIFY(!request.expect100ContinueTimeout().has_value());

    QCNetworkTransferConfig config;
    config.setAcceptedEncodings({QStringLiteral("gzip"), QStringLiteral("br")});
    QCOMPARE(config.setMaxDownloadBytesPerSec(4096), QCNetworkConfigUpdateResult::Applied);
    QCOMPARE(config.setMaxUploadBytesPerSec(2048), QCNetworkConfigUpdateResult::Applied);
    QCOMPARE(config.setBackpressureLimitBytes(32 * 1024), QCNetworkConfigUpdateResult::Applied);
    QCOMPARE(config.setBackpressureResumeBytes(8 * 1024), QCNetworkConfigUpdateResult::Applied);
    QCOMPARE(config.setExpect100ContinueTimeout(std::chrono::milliseconds(250)),
             QCNetworkConfigUpdateResult::Applied);
    config.setIpResolve(QCNetworkIpResolve::Ipv6);
    config.setAllowedProtocols(QCurl::QCNetworkProtocol::Http | QCurl::QCNetworkProtocol::Https);
    config.setAllowedRedirectProtocols(QCurl::QCNetworkProtocol::Https);
    config.setUnsupportedSecurityOptionPolicy(QCUnsupportedSecurityOptionPolicy::Warn);
    request.setTransferConfig(config);

    QVERIFY(request.autoDecompressionEnabled());
    QCOMPARE(request.acceptedEncodings(),
             QStringList({QStringLiteral("gzip"), QStringLiteral("br")}));
    QCOMPARE(request.maxDownloadBytesPerSec().value_or(-1), 4096);
    QCOMPARE(request.maxUploadBytesPerSec().value_or(-1), 2048);
    QCOMPARE(request.backpressureLimitBytes(), qint64(32 * 1024));
    QCOMPARE(request.backpressureResumeBytes(), qint64(8 * 1024));
    QCOMPARE(request.expect100ContinueTimeout()->count(), 250);
    QCOMPARE(request.ipResolve().value(), QCNetworkIpResolve::Ipv6);
    QCOMPARE(request.allowedProtocols().value(), QCNetworkProtocol::Http | QCNetworkProtocol::Https);
    QCOMPARE(request.allowedRedirectProtocols().value(),
             QCNetworkProtocols(QCNetworkProtocol::Https));
    QCOMPARE(request.unsupportedSecurityOptionPolicy(), QCUnsupportedSecurityOptionPolicy::Warn);

    request.setAcceptedEncodings({});
    QVERIFY(!request.autoDecompressionEnabled());
    QCOMPARE(request.setMaxDownloadBytesPerSec(-1), QCNetworkConfigUpdateResult::InvalidArgument);
    QCOMPARE(request.setMaxUploadBytesPerSec(-1), QCNetworkConfigUpdateResult::InvalidArgument);
    QCOMPARE(request.setExpect100ContinueTimeout(std::chrono::milliseconds(-1)),
             QCNetworkConfigUpdateResult::InvalidArgument);
    QCOMPARE(request.maxDownloadBytesPerSec(), std::optional<qint64>(4096));
    QCOMPARE(request.maxUploadBytesPerSec(), std::optional<qint64>(2048));
    QCOMPARE(request.expect100ContinueTimeout(),
             std::optional<std::chrono::milliseconds>(std::chrono::milliseconds(250)));
}

void TestQCNetworkRequest::testRequestConfigRejectsInvalidValuesTransactionally()
{
    using UpdateResult = QCNetworkConfigUpdateResult;

    QCNetworkRedirectConfig redirectConfig;
    QCOMPARE(redirectConfig.setMaxRedirects(4), UpdateResult::Applied);
    QCOMPARE(redirectConfig.setMaxRedirects(-1), UpdateResult::InvalidArgument);
    QCOMPARE(redirectConfig.maxRedirects(), std::optional<int>(4));

    QCNetworkTransferConfig transferConfig;
    QCOMPARE(transferConfig.setMaxDownloadBytesPerSec(4096), UpdateResult::Applied);
    QCOMPARE(transferConfig.setMaxUploadBytesPerSec(2048), UpdateResult::Applied);
    QCOMPARE(transferConfig.setBackpressureLimitBytes(32 * 1024), UpdateResult::Applied);
    QCOMPARE(transferConfig.setBackpressureResumeBytes(8 * 1024), UpdateResult::Applied);
    QCOMPARE(transferConfig.setExpect100ContinueTimeout(std::chrono::milliseconds(250)),
             UpdateResult::Applied);

    QCOMPARE(transferConfig.setMaxDownloadBytesPerSec(-1), UpdateResult::InvalidArgument);
    QCOMPARE(transferConfig.maxDownloadBytesPerSec(), std::optional<qint64>(4096));
    QCOMPARE(transferConfig.setMaxUploadBytesPerSec(-1), UpdateResult::InvalidArgument);
    QCOMPARE(transferConfig.maxUploadBytesPerSec(), std::optional<qint64>(2048));
    QCOMPARE(transferConfig.setBackpressureLimitBytes(-1), UpdateResult::InvalidArgument);
    QCOMPARE(transferConfig.backpressureLimitBytes(), qint64(32 * 1024));
    QCOMPARE(transferConfig.backpressureResumeBytes(), qint64(8 * 1024));
    QCOMPARE(transferConfig.setBackpressureResumeBytes(32 * 1024), UpdateResult::InvalidArgument);
    QCOMPARE(transferConfig.backpressureResumeBytes(), qint64(8 * 1024));
    QCOMPARE(transferConfig.setExpect100ContinueTimeout(std::chrono::milliseconds(-1)),
             UpdateResult::InvalidArgument);
    QCOMPARE(transferConfig.expect100ContinueTimeout(),
             std::optional<std::chrono::milliseconds>(std::chrono::milliseconds(250)));

    QCNetworkRequest request;
    QCOMPARE(request.setMaxRedirects(3), UpdateResult::Applied);
    QCOMPARE(request.setMaxDownloadBytesPerSec(1024), UpdateResult::Applied);
    QCOMPARE(request.setMaxUploadBytesPerSec(512), UpdateResult::Applied);
    QCOMPARE(request.setBackpressureLimitBytes(64 * 1024), UpdateResult::Applied);
    QCOMPARE(request.setBackpressureResumeBytes(16 * 1024), UpdateResult::Applied);
    QCOMPARE(request.setExpect100ContinueTimeout(std::chrono::milliseconds(500)),
             UpdateResult::Applied);

    QCOMPARE(request.setMaxRedirects(-1), UpdateResult::InvalidArgument);
    QCOMPARE(request.maxRedirects(), std::optional<int>(3));
    QCOMPARE(request.setMaxDownloadBytesPerSec(-1), UpdateResult::InvalidArgument);
    QCOMPARE(request.maxDownloadBytesPerSec(), std::optional<qint64>(1024));
    QCOMPARE(request.setMaxUploadBytesPerSec(-1), UpdateResult::InvalidArgument);
    QCOMPARE(request.maxUploadBytesPerSec(), std::optional<qint64>(512));
    QCOMPARE(request.setBackpressureLimitBytes(-1), UpdateResult::InvalidArgument);
    QCOMPARE(request.backpressureLimitBytes(), qint64(64 * 1024));
    QCOMPARE(request.setBackpressureResumeBytes(64 * 1024), UpdateResult::InvalidArgument);
    QCOMPARE(request.backpressureResumeBytes(), qint64(16 * 1024));
    QCOMPARE(request.setExpect100ContinueTimeout(std::chrono::milliseconds(-1)),
             UpdateResult::InvalidArgument);
    QCOMPARE(request.expect100ContinueTimeout(),
             std::optional<std::chrono::milliseconds>(std::chrono::milliseconds(500)));
}

void TestQCNetworkRequest::testLaneDefaults()
{
    QCNetworkRequest request;
    QVERIFY(request.lane().isDefault());
}

void TestQCNetworkRequest::testSetLane()
{
    QCNetworkRequest request;

    request.setLane(QCNetworkLaneKey::control());
    QCOMPARE(request.lane(), QCNetworkLaneKey::control());

    request.setLane(QCNetworkLaneKey::defaultLane());
    QVERIFY(request.lane().isDefault());
}

void TestQCNetworkRequest::testSetLaneAcceptsInvalidLaneAsFailClosedSnapshot()
{
    QCNetworkRequest request;
    request.setLane(QCNetworkLaneKey::control());

    request.setLane(QCNetworkLaneKey());

    QVERIFY(!request.lane().isValid());
}

void TestQCNetworkRequest::testCopyAndEqualityPreserveLane()
{
    QCNetworkRequest lhs(QUrl(QStringLiteral("https://example.com/api")));
    lhs.setFollowLocation(false);
    lhs.setLane(QCNetworkLaneKey::control());

    // lane 是请求标识的一部分：copy/equality 必须保留它，才能支撑 lane-aware scheduler contract。
    QCNetworkRequest rhs(lhs);
    QCOMPARE(rhs.lane(), QCNetworkLaneKey::control());
    QVERIFY(lhs == rhs);

    rhs.setLane(QCNetworkLaneKey::transfer());
    QVERIFY(lhs != rhs);
}

void TestQCNetworkRequest::testEqualityIgnoresExecutionConfigFamily()
{
    QCNetworkRequest lhs(QUrl(QStringLiteral("https://example.com/api")));
    lhs.setFollowLocation(false);
    lhs.setLane(QCNetworkLaneKey::control());
    lhs.setRawHeader(QByteArrayLiteral("X-Test"), QByteArrayLiteral("lhs"));

    QCNetworkRequest rhs(lhs);

    QCNetworkSslConfig sslConfig;
    sslConfig.setPinnedPublicKey(QStringLiteral("sha256//consumer"));
    rhs.setSslConfig(sslConfig);

    QCNetworkProxyConfig proxyConfig;
    proxyConfig.setType(QCNetworkProxyConfig::ProxyType::Http);
    proxyConfig.setHostName(QStringLiteral("proxy.example.com"));
    proxyConfig.setPort(8080);
    rhs.setProxyConfig(proxyConfig);

    QCNetworkTimeoutConfig timeoutConfig;
    timeoutConfig.setTotalTimeout(std::chrono::seconds(30));
    rhs.setTimeoutConfig(timeoutConfig);

    QCNetworkRetryPolicy retryPolicy;
    QCOMPARE(QCNetworkRetryPolicy::tryCreate(3, std::chrono::milliseconds(250), 2.0, &retryPolicy),
             QCNetworkRetryPolicy::UpdateResult::Applied);
    rhs.setRetryPolicy(retryPolicy);
    rhs.setPriority(QCNetworkRequestPriority::High);

    // operator== 只比较 request identity/routing 子集，不把 execution config family 纳入比较。
    QVERIFY(lhs == rhs);
}

void TestQCNetworkRequest::testEqualityIgnoresHeaderNameCase()
{
    const QUrl url(QStringLiteral("https://example.invalid/headers"));
    QCNetworkRequest lhs(url);
    lhs.setRawHeader("X-Z", "One").setRawHeader("x-a", "Two").setRawHeader("X-Empty", {});
    QCNetworkRequest rhs(url);
    rhs.setRawHeader("x-z", "One").setRawHeader("X-A", "Two").setRawHeader("x-empty", {});

    QVERIFY(lhs == lhs);
    const QCNetworkRequest shared(lhs);
    QVERIFY(lhs == shared);
    QVERIFY(lhs == rhs);
    QVERIFY(rhs == lhs);
    QVERIFY(operator==(lhs, rhs));

    rhs.appendRawHeader("x-z", "Different");
    QVERIFY(lhs != rhs);
    rhs.setRawHeader("x-z", "One");
    QVERIFY(lhs == rhs);
    rhs.setRawHeader("x-z", "one");
    QVERIFY(lhs != rhs);
    QVERIFY(operator!=(lhs, rhs));
    rhs.setRawHeader("x-z", "One").setRawHeader("X-Extra", {});
    QVERIFY(lhs != rhs);

    QCNetworkRequest different(url);
    different.setRawHeader("x-z", "One").setRawHeader("X-A", "Two").setRawHeader("X-Different", {});
    QVERIFY(lhs != different);

    QCNetworkRequest differentOrder(url);
    differentOrder.setRawHeader("X-A", "Two").setRawHeader("x-z", "One").setRawHeader("X-Empty", {});
    QVERIFY(lhs != differentOrder);

    QCNetworkRequest repeated(lhs);
    lhs.appendRawHeader("X-Z", "One");
    repeated.appendRawHeader("x-z", "One");
    QVERIFY(lhs == repeated);
    repeated.setRawHeader("X-Z", "One");
    QVERIFY(lhs != repeated);
}

void TestQCNetworkRequest::testExpect100ContinueTimeoutDefaults()
{
    QCNetworkRequest request;
    QVERIFY(!request.expect100ContinueTimeout().has_value());
}

void TestQCNetworkRequest::testSetExpect100ContinueTimeout()
{
    QCNetworkRequest request;

    QCOMPARE(request.setExpect100ContinueTimeout(std::chrono::milliseconds(0)),
             QCNetworkConfigUpdateResult::Applied);
    QVERIFY(request.expect100ContinueTimeout().has_value());
    QCOMPARE(static_cast<qint64>(request.expect100ContinueTimeout().value().count()),
             static_cast<qint64>(0));

    QCOMPARE(request.setExpect100ContinueTimeout(std::chrono::milliseconds(150)),
             QCNetworkConfigUpdateResult::Applied);
    QVERIFY(request.expect100ContinueTimeout().has_value());
    QCOMPARE(static_cast<qint64>(request.expect100ContinueTimeout().value().count()),
             static_cast<qint64>(150));

    QCOMPARE(request.setExpect100ContinueTimeout(std::chrono::milliseconds(-1)),
             QCNetworkConfigUpdateResult::InvalidArgument);
    QCOMPARE(request.expect100ContinueTimeout(),
             std::optional<std::chrono::milliseconds>(std::chrono::milliseconds(150)));
}

QTEST_MAIN(TestQCNetworkRequest)
#include "tst_QCNetworkRequest.moc"
