/**
 * @file tst_QCNetworkResponseHeadersOffline.cpp
 * @brief 响应头解析（unfold）纯离线门禁（MockHandler）
 *
 * 说明：
 * - 不启动任何本地服务端，不绑定端口。
 * - 通过 QCNetworkMockHandler 注入原始响应头块，验证折叠行（SP/HTAB）unfold 规则。
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkMockHandler.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "private/QCNetworkReplyCallbacks_p.h"
#include "private/QCNetworkReplyProperties_p.h"
#include "private/QCNetworkReplyResponse_p.h"
#include "private/QCNetworkReplyTransferState_p.h"
#include "qcnetwork_managed_reply_wait_helper.h"
#include "qcnetwork_mock_test_support.h"

#include <QBuffer>
#include <QScopedPointer>
#include <QtTest/QtTest>

#include <limits>
#include <thread>

using namespace QCurl;

class CancellingSeekBuffer final : public QBuffer
{
    Q_OBJECT

public:
    CancellingSeekBuffer() = default;

    QCNetworkReply *m_reply = nullptr;
    bool m_callbackActive   = false;

    bool seek(qint64 position) override
    {
        m_callbackActive = Internal::isInReplyCurlCallback();
        m_reply->cancel();
        return QBuffer::seek(position);
    }

private:
    Q_DISABLE_COPY_MOVE(CancellingSeekBuffer)
};

class TestQCNetworkResponseHeadersOffline final : public QObject
{
    Q_OBJECT

public:
    TestQCNetworkResponseHeadersOffline() = default;

private Q_SLOTS:
    void testHeaderUnfoldFromRawHeaderData();
    void testFinalHeaderBlockOnlyExposesLastResponseHeaders();
    void retryAfterParsing_data();
    void retryAfterParsing();
    void retryAfterHttpDateUsesQueryClock();
    void exchangeTimingUsesFinalBlock();
    void oversizedHeadersAbortWithoutGrowingBuffer();
    void seekCallbackDefersReentrantCancellation();
    void wrongThreadDestructionDoesNotMutateOwnerProperties();
    void destroyedBodySourceRejectsRetry();
    void extremeRetryAfterDatesSaturate();
    void terminalClassificationPreservesIdleTimeout();

private:
    Q_DISABLE_COPY_MOVE(TestQCNetworkResponseHeadersOffline)
};

void TestQCNetworkResponseHeadersOffline::testHeaderUnfoldFromRawHeaderData()
{
    QCNetworkAccessManager manager;
    QCNetworkMockHandler mock;
    QCurl::TestSupport::setMockHandler(manager, &mock);

    const QUrl url(QStringLiteral("https://example.com/offline/headers_unfold"));
    const QByteArray rawHeaderData = QByteArrayLiteral("HTTP/1.1 200 OK\r\n"
                                                       "X-Test:  a\r\n"
                                                       "\tb\r\n"
                                                       "  c  \r\n"
                                                       "Y: v\r\n"
                                                       "\r\n");

    mock.mockResponse(HttpMethod::Get,
                      url,
                      QByteArrayLiteral("ok"),
                      200,
                      QMap<QByteArray, QByteArray>(),
                      rawHeaderData);

    QCNetworkRequest request(url);
    QScopedPointer<QCNetworkReply> reply(TestSupport::sendWaitedAsyncTestReply(manager, request));
    QVERIFY(reply);
    QCOMPARE(reply->error(), NetworkError::NoError);

    QCOMPARE(reply->rawHeaderData(), rawHeaderData);

    QByteArray xTestValue;
    QByteArray yValue;
    const QList<RawHeaderPair> headers = reply->rawHeaders();
    for (const RawHeaderPair &h : headers) {
        if (h.first == QByteArrayLiteral("X-Test")) {
            xTestValue = h.second;
        } else if (h.first == QByteArrayLiteral("Y")) {
            yValue = h.second;
        }
    }

    QCOMPARE(xTestValue, QByteArrayLiteral("a b c"));
    QCOMPARE(yValue, QByteArrayLiteral("v"));
}

void TestQCNetworkResponseHeadersOffline::testFinalHeaderBlockOnlyExposesLastResponseHeaders()
{
    QCNetworkAccessManager manager;
    QCNetworkMockHandler mock;
    QCurl::TestSupport::setMockHandler(manager, &mock);

    const QUrl url(QStringLiteral("https://example.com/offline/final_headers"));
    const QByteArray rawHeaderData = QByteArrayLiteral("HTTP/1.1 100 Continue\r\n"
                                                       "X-Interim: warmup\r\n"
                                                       "Retry-After: 999\r\n"
                                                       "\r\n"
                                                       "HTTP/1.1 302 Found\r\n"
                                                       "Location: https://example.com/next\r\n"
                                                       "X-Redirect: hop\r\n"
                                                       "\r\n"
                                                       "HTTP/1.1 200 OK\r\n"
                                                       "Content-Type: application/json\r\n"
                                                       "X-Final: done\r\n"
                                                       "\r\n");

    mock.mockResponse(HttpMethod::Get,
                      url,
                      QByteArrayLiteral("{\"ok\":true}"),
                      200,
                      QMap<QByteArray, QByteArray>(),
                      rawHeaderData);

    QCNetworkRequest request(url);
    QScopedPointer<QCNetworkReply> reply(TestSupport::sendWaitedAsyncTestReply(manager, request));
    QVERIFY(reply);
    QCOMPARE(reply->error(), NetworkError::NoError);

    QCOMPARE(reply->rawHeaderData(), rawHeaderData);
    QCOMPARE(reply->httpStatusCode(), 200);
    QCOMPARE(reply->rawHeader(QByteArrayLiteral("Content-Type")),
             QByteArrayLiteral("application/json"));
    QCOMPARE(reply->rawHeader(QByteArrayLiteral("X-Final")), QByteArrayLiteral("done"));
    QVERIFY(reply->hasRawHeader(QByteArrayLiteral("Content-Type")));
    QVERIFY(!reply->hasRawHeader(QByteArrayLiteral("X-Interim")));
    QVERIFY(!reply->hasRawHeader(QByteArrayLiteral("Location")));
    QVERIFY(!reply->retryAfterDelay());
    QCOMPARE(reply->retryAttemptCount(), 0);
    QCOMPARE(reply->cumulativeRetryDelay().count(), 0);

    const QList<RawHeaderPair> headers = reply->rawHeaders();
    QCOMPARE(headers.size(), 2);
    QCOMPARE(headers.at(0).first, QByteArrayLiteral("Content-Type"));
    QCOMPARE(headers.at(0).second, QByteArrayLiteral("application/json"));
    QCOMPARE(headers.at(1).first, QByteArrayLiteral("X-Final"));
    QCOMPARE(headers.at(1).second, QByteArrayLiteral("done"));
}

void TestQCNetworkResponseHeadersOffline::retryAfterParsing_data()
{
    QTest::addColumn<QByteArray>("value");
    QTest::addColumn<qint64>("expectedMs");
    QTest::newRow("empty") << QByteArray() << qint64(-1);
    QTest::newRow("invalid") << QByteArray("not-a-date") << qint64(-1);
    QTest::newRow("negative") << QByteArray("-1") << qint64(-1);
    QTest::newRow("zero") << QByteArray("0") << qint64(0);
    QTest::newRow("trimmed-seconds") << QByteArray(" 2 ") << qint64(2000);
    const auto maximumSeconds = std::numeric_limits<qint64>::max() / 1000;
    QTest::newRow("maximum-seconds")
        << QByteArray::number(maximumSeconds) << qint64(maximumSeconds * 1000);
    QTest::newRow("milliseconds-overflow") << QByteArray::number(maximumSeconds + 1)
                                           << qint64(std::chrono::milliseconds::max().count());
    QTest::newRow("integer-overflow") << QByteArray("999999999999999999999999999") << qint64(-1);
}

void TestQCNetworkResponseHeadersOffline::retryAfterParsing()
{
    QFETCH(QByteArray, value);
    QFETCH(qint64, expectedMs);
    Internal::QCReplyResponse response;
    QVERIFY(
        response.appendHeaders(QByteArrayLiteral("HTTP/1.1 429 Too Many Requests\r\nrEtRy-AfTeR: ")
                               + value + QByteArrayLiteral("\r\n\r\n")));
    const auto result = response.retryAfterDelay(1700000000);
    QCOMPARE(result.has_value(), expectedMs >= 0);
    if (result) {
        QCOMPARE(result->count(), expectedMs);
    }
    response.resetForAttempt();
    QVERIFY(!response.retryAfterDelay(1700000000));
}

void TestQCNetworkResponseHeadersOffline::retryAfterHttpDateUsesQueryClock()
{
    Internal::QCReplyResponse response;
    QVERIFY(response.appendHeaders(
        QByteArrayLiteral("HTTP/1.1 429 Too Many Requests\r\n"
                          "Retry-After: Wed, 21 Oct 2015 07:28:00 GMT\r\n\r\n")));
    constexpr std::time_t kDate = 1445412480;
    QCOMPARE(response.retryAfterDelay(kDate - 3)->count(), 3000);
    QCOMPARE(response.retryAfterDelay(kDate - 1)->count(), 1000);
    QCOMPARE(response.retryAfterDelay(kDate)->count(), 0);
    QCOMPARE(response.retryAfterDelay(kDate + 1)->count(), 0);
}

void TestQCNetworkResponseHeadersOffline::exchangeTimingUsesFinalBlock()
{
    Internal::QCReplyResponse response;
    response.collectExchangeTiming(true);
    QVERIFY(response.appendHeaders("HTTP/1.1 200 Connection established\r\n"));
    QVERIFY(response.appendHeaders("\r\n"));
    QVERIFY(!response.exchangeTiming());
    response.beginExchange();
    QVERIFY(response.appendHeaders("HTTP/1.1 103 Early Hints\r\n"));
    QVERIFY(response.appendHeaders("\r\n"));
    QVERIFY(!response.exchangeTiming());
    const auto before = QDateTime::currentDateTimeUtc();
    QVERIFY(response.appendHeaders("HTTP/1.1 200 OK\r\n"));
    QVERIFY(!response.exchangeTiming());
    QVERIFY(response.appendHeaders("\r\n"));
    QVERIFY(response.exchangeTiming());
    const auto timing = *response.exchangeTiming();
    QVERIFY(timing.responseTime >= before);
    QVERIFY(timing.responseTime <= QDateTime::currentDateTimeUtc());
    QVERIFY(timing.responseDelayMs >= 0);
    QVERIFY(response.appendHeaders("X-Trailer: trailer\r\n"));
    QVERIFY(response.appendHeaders("\r\n"));
    QCOMPARE(response.exchangeTiming()->responseTime, timing.responseTime);
    QCOMPARE(response.exchangeTiming()->responseDelayMs, timing.responseDelayMs);
    response.beginExchange();
    QVERIFY(!response.exchangeTiming());
    QVERIFY(response.appendHeaders("HTTP/1.1 304 Not Modified\r\n"));
    QVERIFY(response.appendHeaders("\r\n"));
    QVERIFY(response.exchangeTiming());
    response.resetForAttempt();
    QVERIFY(!response.exchangeTiming());
    QVERIFY(!response.needsExchangeTiming());
}

void TestQCNetworkResponseHeadersOffline::oversizedHeadersAbortWithoutGrowingBuffer()
{
    Internal::CurlPlan plan;
    QCNetworkReplyTransferState state(plan);
    QByteArray data(1024 * 1024, 'x');
    QCOMPARE(Internal::headerReplyCurlCallback(data.data(), 1, data.size(), &state),
             static_cast<size_t>(data.size()));
    const QByteArray before = state.response.rawHeaderData();
    char extra              = 'x';
    QCOMPARE(Internal::headerReplyCurlCallback(&extra, 1, 1, &state), size_t(0));
    QCOMPARE(state.response.rawHeaderData(), before);
    QCOMPARE(state.lifecycle.error(), NetworkError::BodyTooLarge);
    QVERIFY(!state.lifecycle.errorMessage().isEmpty());
    const auto outcome = state.lifecycle.classifyNetworkResult(CURLE_WRITE_ERROR,
                                                               200,
                                                               std::nullopt,
                                                               false,
                                                               false);
    QCOMPARE(outcome.error, NetworkError::BodyTooLarge);
    QCOMPARE(Internal::headerReplyCurlCallback(&extra, std::numeric_limits<size_t>::max(), 2, &state),
             size_t(0));
    QCOMPARE(state.response.rawHeaderData(), before);
}

void TestQCNetworkResponseHeadersOffline::seekCallbackDefersReentrantCancellation()
{
    CancellingSeekBuffer source;
    source.setData("body");
    QVERIFY(source.open(QIODevice::ReadOnly));
    QCNetworkReply reply(QCNetworkReply::TestOnlyKey{},
                         QCNetworkRequest(QUrl(QStringLiteral("http://mock.invalid/seek"))),
                         HttpMethod::Post);
    source.m_reply = &reply;
    QCNetworkReplyTransferState state(Internal::CurlPlan{});
    QString error;
    QVERIFY(state.bodySource.prepare(Internal::makeDeviceRequestBody(&source, 4, false),
                                     HttpMethod::Post,
                                     QCNetworkHttpVersion::Http1_1,
                                     false,
                                     &error));
    QVERIFY(!Internal::isInReplyCurlCallback());
    QCOMPARE(Internal::seekReplyBodySourceCallback(&state, 0, SEEK_SET), CURL_SEEKFUNC_OK);
    QVERIFY(source.m_callbackActive);
    QVERIFY(!Internal::isInReplyCurlCallback());
    QCoreApplication::sendPostedEvents(&reply, QEvent::MetaCall);
    QCOMPARE(reply.state(), ReplyState::Cancelled);
}

void TestQCNetworkResponseHeadersOffline::wrongThreadDestructionDoesNotMutateOwnerProperties()
{
    QCNetworkAccessManager manager;
    QCNetworkMockHandler mock;
    TestSupport::setMockHandler(manager, &mock);
    const QUrl url(QStringLiteral("http://mock.invalid/wrong-thread-destruction"));
    mock.mockResponse(HttpMethod::Get, url, "unused");
    mock.setGlobalDelay(1000);
    auto *reply = manager.get(QCNetworkRequest(url));
    reply->execute();
    QCOMPARE(reply->state(), ReplyState::Running);
    reply->setParent(nullptr);
    bool ownerPropertyWritten = false;
    connect(
        reply,
        &QObject::destroyed,
        &manager,
        [&](QObject *object) {
            ownerPropertyWritten = object->property(Internal::replyproperties::kDestroying).toBool();
        },
        Qt::DirectConnection);
    // 刻意误用线程边界：析构防御不能再跨线程写属性或排队捕获 this。
    std::thread destroyer([reply] { delete reply; });
    destroyer.join();
    QVERIFY(!ownerPropertyWritten);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
}

void TestQCNetworkResponseHeadersOffline::destroyedBodySourceRejectsRetry()
{
    auto source = std::make_unique<QBuffer>();
    source->setData("body");
    QVERIFY(source->open(QIODevice::ReadOnly));
    Internal::QCReplyBodySource body;
    QString error;
    QVERIFY(body.prepare(Internal::makeDeviceRequestBody(source.get(), 4, false),
                         HttpMethod::Post,
                         QCNetworkHttpVersion::Http1_1,
                         true,
                         &error));
    QVERIFY(body.replayable());
    source.reset();
    QVERIFY(!body.replayable());
    QVERIFY(!body.rewindForRetry(&error));
    QVERIFY(!error.isEmpty());
}

void TestQCNetworkResponseHeadersOffline::extremeRetryAfterDatesSaturate()
{
    Internal::QCReplyResponse response;
    QVERIFY(response.appendHeaders("HTTP/1.1 503 Unavailable\r\n"
                                   "Retry-After: Wed, 21 Oct 2015 07:28:00 GMT\r\n\r\n"));
    const auto delay = response.retryAfterDelay(std::numeric_limits<std::time_t>::min());
    QVERIFY(delay.has_value());
    QCOMPARE(*delay, std::chrono::milliseconds::max());
}

void TestQCNetworkResponseHeadersOffline::terminalClassificationPreservesIdleTimeout()
{
    Internal::QCReplyLifecycle lifecycle;
    lifecycle.recordError(NetworkError::ConnectionTimeout, QStringLiteral("空闲超时"), true);
    QVERIFY(lifecycle.transition(ReplyState::Error));
    const auto result = lifecycle.classifyNetworkResult(CURLE_OK, 200, std::nullopt, false, false);
    QCOMPARE(result.error, NetworkError::ConnectionTimeout);
    QVERIFY(result.receiveIdleTimeout);
}

QTEST_MAIN(TestQCNetworkResponseHeadersOffline)
#include "tst_QCNetworkResponseHeadersOffline.moc"
