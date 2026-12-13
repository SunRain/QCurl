/**
 * @file tst_QCNetworkRequestConfigCanonicalApi.cpp
 * @brief QCNetworkRequest canonical config API 语义回归测试
 */

// 此测试显式启用高级请求接口，使 C++ 编译与 AUTOMOC 使用相同的声明。
#ifndef QCURL_ENABLE_ADVANCED_REQUEST_NETWORK_PATH_API
#define QCURL_ENABLE_ADVANCED_REQUEST_NETWORK_PATH_API
#endif

#include "QCNetworkAccessManager.h"
#include "QCNetworkMockHandler.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkTimeoutConfig.h"
#include "qcnetwork_mock_test_support.h"

#include <QCoreApplication>
#include <QDebug>
#include <QEvent>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrlQuery>
#include <QtTest/QtTest>

#include <chrono>
#include <initializer_list>
#include <limits>
#include <optional>

using namespace QCurl;

static std::optional<QByteArray> findHeaderValue(const QList<QPair<QByteArray, QByteArray>> &headers,
                                                 const QByteArray &nameLower)
{
    for (const auto &kv : headers) {
        if (kv.first.trimmed().toLower() == nameLower) {
            return kv.second;
        }
    }
    return std::nullopt;
}

static QUrl withQueryItems(QUrl url,
                           std::initializer_list<std::pair<QString, QString>> items)
{
    QUrlQuery query(url);
    for (const auto &item : items) {
        query.addQueryItem(item.first, item.second);
    }
    url.setQuery(query);
    return url;
}

class TestQCNetworkRequestConfigCanonicalApi : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    void testSetUrlAndHeaders();
    void testAddQueryParamViaUrlQuery();
    void testSetTimeoutVariants();
    void testSendPostRawBody();
    void testSendPostJsonBody();
    void testSetFollowRedirects();
    void testBuildEmptyUrl();
    void testMethodChaining();
    void testComplexConfig();
    void testSendCustomDeleteWithBody();
    void testSendCustomRequestNoBodyPreservesMethodCase();
    void testDebugPreservesStreamState_data();
    void testDebugPreservesStreamState();
    void testHappyEyeballsTimeoutUpdateIsTransactional_data();
    void testHappyEyeballsTimeoutUpdateIsTransactional();
    void testLocalPortRangeUpdateIsTransactional_data();
    void testLocalPortRangeUpdateIsTransactional();

private:
    QCNetworkAccessManager *m_manager = nullptr;
    QCNetworkMockHandler m_mock;
};

void TestQCNetworkRequestConfigCanonicalApi::initTestCase()
{
    qDebug() << "初始化 QCNetworkRequest canonical config 测试套件";
}

void TestQCNetworkRequestConfigCanonicalApi::cleanupTestCase()
{
    qDebug() << "清理 QCNetworkRequest canonical config 测试套件";
}

void TestQCNetworkRequestConfigCanonicalApi::init()
{
    m_manager = new QCNetworkAccessManager(this);

    m_mock.clear();
    m_mock.clearCapturedRequests();
    m_mock.setCaptureEnabled(true);
    m_mock.setGlobalDelay(0);
    QCurl::TestSupport::setMockHandler(*m_manager, &m_mock);
}

void TestQCNetworkRequestConfigCanonicalApi::cleanup()
{
    if (m_manager) {
        m_manager->deleteLater();
        m_manager = nullptr;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
}

void TestQCNetworkRequestConfigCanonicalApi::testSetUrlAndHeaders()
{
    QCNetworkRequest request(QUrl("https://example.com/api"));
    request.setRawHeader("Authorization", "Bearer token123")
        .setRawHeader("User-Agent", "QCurl-Test/2.9.0");

    QCOMPARE(request.url().toString(), QStringLiteral("https://example.com/api"));
    QCOMPARE(request.rawHeader("Authorization"), QByteArray("Bearer token123"));
    QCOMPARE(request.rawHeader("User-Agent"), QByteArray("QCurl-Test/2.9.0"));
}

void TestQCNetworkRequestConfigCanonicalApi::testAddQueryParamViaUrlQuery()
{
    QCNetworkRequest request(withQueryItems(QUrl("https://example.com/api"),
                                            {{"page", "1"}, {"limit", "10"}}));

    const QString urlString = request.url().toString();
    QVERIFY(urlString.contains("page=1"));
    QVERIFY(urlString.contains("limit=10"));
}

void TestQCNetworkRequestConfigCanonicalApi::testSetTimeoutVariants()
{
    QCNetworkRequest request(QUrl("https://example.com"));
    request.setTimeout(std::chrono::seconds(30));

    const auto timeout = request.timeoutConfig();
    QVERIFY(timeout.totalTimeout().has_value());
    QCOMPARE(timeout.totalTimeout()->count(), std::chrono::milliseconds(30000).count());
    request.setTimeout(std::chrono::milliseconds(5000));
    const auto timeoutMs = request.timeoutConfig();
    QVERIFY(timeoutMs.totalTimeout().has_value());
    QCOMPARE(timeoutMs.totalTimeout()->count(), std::chrono::milliseconds(5000).count());
}

void TestQCNetworkRequestConfigCanonicalApi::testSendPostRawBody()
{
    const QUrl url("http://example.com/body");
    const QByteArray body("raw test data");
    m_mock.mockResponse(HttpMethod::Post, url, QByteArray("OK"));
    m_mock.clearCapturedRequests();

    QCNetworkRequest request(url);
    request.setRawHeader("Content-Type", "application/octet-stream");

    auto *reply = m_manager->post(request, body);
    QVERIFY(reply != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 2000);
    QCOMPARE(reply->error(), NetworkError::NoError);

    const auto captured = m_mock.takeCapturedRequests();
    QCOMPARE(captured.size(), 1);
    QCOMPARE(captured.first().method(), HttpMethod::Post);
    QCOMPARE(captured.first().bodySize(), body.size());
    QCOMPARE(captured.first().bodyPreview(), body);

    const auto contentType = findHeaderValue(captured.first().headers(), QByteArrayLiteral("content-type"));
    QVERIFY(contentType.has_value());
    QCOMPARE(*contentType, QByteArray("application/octet-stream"));

    reply->deleteLater();
}

void TestQCNetworkRequestConfigCanonicalApi::testSendPostJsonBody()
{
    QJsonObject json;
    json["name"] = "Alice";
    json["age"]  = 30;

    const QUrl url("http://example.com/users");
    const QByteArray expectedBody = QJsonDocument(json).toJson(QJsonDocument::Compact);
    m_mock.mockResponse(HttpMethod::Post, url, QByteArray("OK"));
    m_mock.clearCapturedRequests();

    QCNetworkRequest request(url);
    request.setRawHeader("Content-Type", "application/json");

    auto *reply = m_manager->post(request, expectedBody);
    QVERIFY(reply != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 2000);
    QCOMPARE(reply->error(), NetworkError::NoError);

    const auto captured = m_mock.takeCapturedRequests();
    QCOMPARE(captured.size(), 1);
    QCOMPARE(captured.first().method(), HttpMethod::Post);
    QCOMPARE(captured.first().bodySize(), expectedBody.size());
    QCOMPARE(captured.first().bodyPreview(), expectedBody);

    const auto contentType = findHeaderValue(captured.first().headers(), QByteArrayLiteral("content-type"));
    QVERIFY(contentType.has_value());
    QCOMPARE(*contentType, QByteArray("application/json"));

    reply->deleteLater();
}

void TestQCNetworkRequestConfigCanonicalApi::testSetFollowRedirects()
{
    QCNetworkRequest request(QUrl("https://example.com"));

    request.setFollowLocation(true);
    QVERIFY(request.followLocation());

    request.setFollowLocation(false);
    QVERIFY(!request.followLocation());
}

void TestQCNetworkRequestConfigCanonicalApi::testBuildEmptyUrl()
{
    QCNetworkRequest request;
    QVERIFY(request.url().isEmpty());
}

void TestQCNetworkRequestConfigCanonicalApi::testMethodChaining()
{
    QCNetworkRequest request(QUrl("https://api.example.com"));
    const QUrl expectedUrl = withQueryItems(request.url(), {{"version", "v1"}});

    auto &result = request.setUrl(expectedUrl)
                       .setRawHeader("Accept", "application/json")
                       .setTimeout(std::chrono::seconds(20));

    QCOMPARE(&result, &request);
    QCOMPARE(request.url().toString(), expectedUrl.toString());
    QCOMPARE(request.rawHeader("Accept"), QByteArray("application/json"));
}

void TestQCNetworkRequestConfigCanonicalApi::testComplexConfig()
{
    QCNetworkRequest request(QUrl("https://api.example.com/register"));
    request.setRawHeader("User-Agent", "QCurl/2.9.0")
        .setRawHeader("Accept", "application/json")
        .setRawHeader("Content-Type", "application/json")
        .setTimeout(std::chrono::seconds(30))
        .setFollowLocation(true);

    QCOMPARE(request.url().toString(), QStringLiteral("https://api.example.com/register"));
    QCOMPARE(request.rawHeader("User-Agent"), QByteArray("QCurl/2.9.0"));
    QCOMPARE(request.rawHeader("Accept"), QByteArray("application/json"));
    QCOMPARE(request.rawHeader("Content-Type"), QByteArray("application/json"));
    QVERIFY(request.followLocation());
}

void TestQCNetworkRequestConfigCanonicalApi::testSendCustomDeleteWithBody()
{
    const QByteArray body("test=data");
    const QUrl url1("http://example.com/delete-body-1");
    const QUrl url2("http://example.com/delete-body-2");
    m_mock.mockResponse(HttpMethod::Custom, url1, QByteArray("OK"));
    m_mock.mockResponse(HttpMethod::Custom, url2, QByteArray("OK"));
    m_mock.clearCapturedRequests();

    QCNetworkRequest request1(url1);
    auto *reply1 = m_manager->sendCustomRequest(request1, QByteArrayLiteral("DELETE"), body);
    QVERIFY(reply1 != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(reply1->isFinished(), 2000);

    QCNetworkRequest request2(url2);
    auto *reply2 = m_manager->sendCustomRequest(request2, QByteArrayLiteral("DELETE"), body);
    QVERIFY(reply2 != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(reply2->isFinished(), 2000);

    const auto captured = m_mock.takeCapturedRequests();
    QCOMPARE(captured.size(), 2);
    QCOMPARE(captured[0].method(), HttpMethod::Custom);
    QCOMPARE(captured[0].customMethod(), QByteArrayLiteral("DELETE"));
    QCOMPARE(captured[0].bodyPreview(), body);
    QCOMPARE(captured[1].method(), HttpMethod::Custom);
    QCOMPARE(captured[1].customMethod(), QByteArrayLiteral("DELETE"));
    QCOMPARE(captured[1].bodyPreview(), body);

    reply1->deleteLater();
    reply2->deleteLater();
}

void TestQCNetworkRequestConfigCanonicalApi::testSendCustomRequestNoBodyPreservesMethodCase()
{
    const QUrl url("http://example.com/no-body-custom");
    m_mock.mockResponse(HttpMethod::Custom, url, QByteArray("OK"));
    m_mock.clearCapturedRequests();

    QCNetworkRequest request(url);
    auto *reply = m_manager->sendCustomRequest(request, QByteArrayLiteral("propfind"));
    QVERIFY(reply != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 2000);
    QCOMPARE(reply->error(), NetworkError::NoError);

    const auto captured = m_mock.takeCapturedRequests();
    QCOMPARE(captured.size(), 1);
    QCOMPARE(captured.first().method(), HttpMethod::Custom);
    QCOMPARE(captured.first().customMethod(), QByteArrayLiteral("propfind"));
    QCOMPARE(captured.first().bodySize(), qsizetype(0));

    reply->deleteLater();
}

void TestQCNetworkRequestConfigCanonicalApi::testDebugPreservesStreamState_data()
{
    QTest::addColumn<bool>("autoSpacing");
    QTest::newRow("nospace") << false;
    QTest::newRow("space") << true;
}

void TestQCNetworkRequestConfigCanonicalApi::testDebugPreservesStreamState()
{
    QFETCH(bool, autoSpacing);
    QString output;
    QDebug debug(&output);
    debug.setAutoInsertSpaces(autoSpacing);
    debug.noquote();
    debug << QCNetworkRequest(QUrl(QStringLiteral("https://example.invalid/debug")));
    QCOMPARE(debug.autoInsertSpaces(), autoSpacing);
    QVERIFY(!debug.quoteStrings());
    debug << QStringLiteral("tail");
    QVERIFY(output.endsWith(autoSpacing ? QStringLiteral(" tail ") : QStringLiteral(")tail")));
}

void TestQCNetworkRequestConfigCanonicalApi::testHappyEyeballsTimeoutUpdateIsTransactional_data()
{
    QTest::addColumn<qint64>("timeoutMs");
    QTest::newRow("negative") << qint64(-1);
    QTest::newRow("minimum") << std::numeric_limits<qint64>::min();
    QTest::newRow("zero") << qint64(0);
    QTest::newRow("positive") << qint64(500);
}

void TestQCNetworkRequestConfigCanonicalApi::testHappyEyeballsTimeoutUpdateIsTransactional()
{
    QFETCH(qint64, timeoutMs);
    using Milliseconds = std::chrono::milliseconds;
    using UpdateResult = QCNetworkConfigUpdateResult;
    QCNetworkRequest request;
    QCOMPARE(request.setHappyEyeballsTimeout(Milliseconds(250)), UpdateResult::Applied);
    QCOMPARE(request.setLocalPortRange(12345, 10), UpdateResult::Applied);
    const QCNetworkRequest snapshot(request);
    QCOMPARE(request.setHappyEyeballsTimeout(Milliseconds(timeoutMs)),
             timeoutMs < 0 ? UpdateResult::InvalidArgument : UpdateResult::Applied);
    QCOMPARE(request.happyEyeballsTimeout(),
             std::optional<Milliseconds>(Milliseconds(timeoutMs < 0 ? 250 : timeoutMs)));
    QCOMPARE(&request.clearHappyEyeballsTimeout(), &request);
    QVERIFY(!request.happyEyeballsTimeout().has_value());
    QCOMPARE(&request.clearHappyEyeballsTimeout(), &request);
    QVERIFY(!request.happyEyeballsTimeout().has_value());
    QCOMPARE(request.localPort(), std::optional<int>(12345));
    QCOMPARE(request.localPortRange(), std::optional<int>(10));
    QCOMPARE(snapshot.happyEyeballsTimeout(), std::optional<Milliseconds>(Milliseconds(250)));
}

void TestQCNetworkRequestConfigCanonicalApi::testLocalPortRangeUpdateIsTransactional_data()
{
    QTest::addColumn<int>("port");
    QTest::addColumn<int>("range");
    QTest::addColumn<bool>("valid");
    QTest::newRow("zero-port") << 0 << 0 << false;
    QTest::newRow("negative-port") << -1 << 0 << false;
    QTest::newRow("port-too-large") << 65536 << 0 << false;
    QTest::newRow("negative-range") << 12345 << -1 << false;
    QTest::newRow("range-too-large") << 12345 << 65536 << false;
    QTest::newRow("lowest-port") << 1 << 0 << true;
    QTest::newRow("highest-port") << 65535 << 0 << true;
    QTest::newRow("maximum-range") << 1 << 65535 << true;
}

void TestQCNetworkRequestConfigCanonicalApi::testLocalPortRangeUpdateIsTransactional()
{
    QFETCH(int, port);
    QFETCH(int, range);
    QFETCH(bool, valid);
    using UpdateResult = QCNetworkConfigUpdateResult;
    QCNetworkRequest request;
    QCOMPARE(request.setLocalPortRange(12345, 10), UpdateResult::Applied);
    QCOMPARE(request.setHappyEyeballsTimeout(std::chrono::milliseconds(250)), UpdateResult::Applied);
    const QCNetworkRequest snapshot(request);
    QCOMPARE(request.setLocalPortRange(port, range),
             valid ? UpdateResult::Applied : UpdateResult::InvalidArgument);
    QCOMPARE(request.localPort(), std::optional<int>(valid ? port : 12345));
    QCOMPARE(request.localPortRange(), std::optional<int>(valid ? range : 10));
    QCOMPARE(&request.clearLocalPortRange(), &request);
    QVERIFY(!request.localPort().has_value());
    QVERIFY(!request.localPortRange().has_value());
    QCOMPARE(&request.clearLocalPortRange(), &request);
    QVERIFY(!request.localPort().has_value());
    QVERIFY(!request.localPortRange().has_value());
    QCOMPARE(request.happyEyeballsTimeout(),
             std::optional<std::chrono::milliseconds>(std::chrono::milliseconds(250)));
    QCOMPARE(snapshot.localPort(), std::optional<int>(12345));
    QCOMPARE(snapshot.localPortRange(), std::optional<int>(10));
}
QTEST_MAIN(TestQCNetworkRequestConfigCanonicalApi)
#include "tst_QCNetworkRequestConfigCanonicalApi.moc"
