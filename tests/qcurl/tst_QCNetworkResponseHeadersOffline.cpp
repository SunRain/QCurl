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
    void retryAfterHttpDateIsCapturedAtHeaderArrival();
    void retryAfterUsesLastFinalOrdinaryHeader();
    void exchangeTimingUsesFinalBlock();
    void nativeAcceptedWhitespaceKeepsFinalResponse();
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
    QVERIFY(!reply->finalResponseRetryAfter());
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
    QTest::newRow("numeric-date-first") << QByteArray("20000101") << qint64(0);
    QTest::newRow("zero") << QByteArray("0") << qint64(0);
    QTest::newRow("trimmed-seconds") << QByteArray(" 2 ") << qint64(2000);
    QTest::newRow("maximum-seconds") << QByteArray("21600") << qint64(21600000);
    QTest::newRow("above-native-maximum") << QByteArray("86400") << qint64(21600000);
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
    const auto result = response.finalResponseRetryAfter();
    QCOMPARE(result.has_value(), expectedMs >= 0);
    if (result) {
        QCOMPARE(result->count(), expectedMs);
    }
    response.resetForAttempt();
    QVERIFY(!response.finalResponseRetryAfter());
}

void TestQCNetworkResponseHeadersOffline::retryAfterHttpDateIsCapturedAtHeaderArrival()
{
    const auto future = QDateTime::currentDateTimeUtc()
                            .addSecs(20)
                            .toString(QStringLiteral("ddd, dd MMM yyyy HH:mm:ss 'GMT'"))
                            .toLatin1();
    Internal::QCReplyResponse response;
    QVERIFY(response.appendHeaders(QByteArrayLiteral("HTTP/1.1 429 Too Many Requests\r\n"
                                                     "Retry-After: ")
                                   + future + QByteArrayLiteral("\r\n\r\n")));
    const auto captured = response.finalResponseRetryAfter();
    QVERIFY(captured.has_value());
    QTest::qWait(1200);
    QCOMPARE(response.finalResponseRetryAfter(), captured);

    Internal::QCReplyResponse epoch;
    QVERIFY(epoch.appendHeaders(
        QByteArrayLiteral("HTTP/1.1 429 Too Many Requests\r\n"
                          "Retry-After: Thu, 01 Jan 1970 00:00:00 GMT\r\n\r\n")));
    QCOMPARE(epoch.finalResponseRetryAfter(), std::chrono::milliseconds(0));
    Internal::QCReplyResponse beforeEpoch;
    QVERIFY(beforeEpoch.appendHeaders(
        QByteArrayLiteral("HTTP/1.1 429 Too Many Requests\r\n"
                          "Retry-After: Wed, 31 Dec 1969 23:59:58 GMT\r\n\r\n")));
    QCOMPARE(beforeEpoch.finalResponseRetryAfter(), std::chrono::milliseconds(0));
}

void TestQCNetworkResponseHeadersOffline::retryAfterUsesLastFinalOrdinaryHeader()
{
    Internal::QCReplyResponse response;
    QVERIFY(response.appendHeaders(QByteArrayLiteral("HTTP/1.1 103 Early Hints\r\n"
                                                     "Retry-After: 11\r\n\r\n")));
    QVERIFY(!response.finalResponseRetryAfter());
    QVERIFY(response.appendHeaders(QByteArrayLiteral("HTTP/1.1 503 Unavailable\r\n"
                                                     "Retry-After: 1\r\n"
                                                     "Retry-After: 3\r\n\r\n")));
    QCOMPARE(response.finalResponseRetryAfter(), std::chrono::milliseconds(3000));
    response.resetForAttempt();
    QVERIFY(response.appendHeaders("HTTP/1.1 503 Unavailable\r\n"));
    QVERIFY(response.appendHeaders("Retry-After: 3\r\n"));
    QVERIFY(response.appendHeaders("\r\n"));
    QCOMPARE(response.finalResponseRetryAfter(), std::chrono::milliseconds(3000));
    QVERIFY(response.appendHeaders(QByteArrayLiteral("Retry-After: 17\r\n")));
    QCOMPARE(response.finalResponseRetryAfter(), std::chrono::milliseconds(3000));

    QVERIFY(response.appendHeaders(QByteArrayLiteral("HTTP/1.1 503 Unavailable\r\n"
                                                     "Retry-After: 3\r\n"
                                                     "Retry-After: invalid\r\n\r\n")));
    QVERIFY(!response.finalResponseRetryAfter());
    response.applyReplayHeaders(503,
                                {},
                                QByteArray("HTTP/1.1 503 Unavailable\r\n"
                                           "Retry-After: 9\r\nRetry-After: 12"));
    QVERIFY(!response.finalResponseRetryAfter());
}

void TestQCNetworkResponseHeadersOffline::nativeAcceptedWhitespaceKeepsFinalResponse()
{
    Internal::QCReplyResponse response;
    QVERIFY(response.appendHeaders("HTTP/1.1\t503 Unavailable\r\n"));
    QVERIFY(response.appendHeaders("Retry-After: 9\r\n\r\n"));
    QCOMPARE(response.status(), 503);
    QCOMPARE(response.finalResponseRetryAfter(), std::chrono::milliseconds(9000));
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
    QVERIFY(response.appendHeaders("HTTP/1.1 200 OK\r\nX-Scope: initial\r\n"));
    QVERIFY(!response.exchangeTiming());
    QVERIFY(response.appendHeaders("\r\n"));
    QVERIFY(response.exchangeTiming());
    QCOMPARE(response.rawHeader(QByteArrayLiteral("X-Scope")), QByteArrayLiteral("initial"));
    const auto timing = *response.exchangeTiming();
    QVERIFY(timing.responseTime >= before);
    QVERIFY(timing.responseTime <= QDateTime::currentDateTimeUtc());
    QVERIFY(timing.responseDelayMs >= 0);
    QVERIFY(response.appendHeaders("X-Scope: trailer\r\nX-End: tail\r\n"));
    QVERIFY(response.appendHeaders("\r\n"));
    QCOMPARE(response.rawHeader(QByteArrayLiteral("X-Scope")), QByteArrayLiteral("initial"));
    QVERIFY(!response.hasRawHeader(QByteArrayLiteral("X-End")));
    QVERIFY(response.rawHeaderData().contains("X-End: tail\r\n"));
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
    QByteArray data(8 * 1024 * 1024 - 1, 'x');
    QCOMPARE(Internal::headerReplyCurlCallback(data.data(), 1, data.size(), &state),
             static_cast<size_t>(data.size()));
    QCOMPARE(state.response.rawHeaderData().size(), data.size());
    char extra = 'x';
    QCOMPARE(Internal::headerReplyCurlCallback(&extra, 1, 1, &state), size_t(1));
    const QByteArray before = state.response.rawHeaderData();
    QCOMPARE(before.size(), qsizetype(8 * 1024 * 1024));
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
    const auto timeout = state.lifecycle.classifyNetworkResult(CURLE_OPERATION_TIMEDOUT,
                                                               200,
                                                               std::nullopt,
                                                               false,
                                                               false);
    QCOMPARE(timeout.error, NetworkError::ConnectionTimeout);
    QVERIFY(timeout.message.contains(QStringLiteral("8 MiB")));
    QCOMPARE(Internal::headerReplyCurlCallback(&extra, std::numeric_limits<size_t>::max(), 2, &state),
             size_t(0));
    QCOMPARE(state.response.rawHeaderData(), before);
    state.response.resetForAttempt();
    state.lifecycle.resetForRetry();
    QCOMPARE(Internal::headerReplyCurlCallback(&extra, 1, 1, &state), size_t(1));
    QCOMPARE(state.response.rawHeaderData(), QByteArray("x"));
    state.lifecycle.recordError(NetworkError::OperationCancelled, QStringLiteral("调用者取消"));
    QCOMPARE(Internal::headerReplyCurlCallback(data.data(), 1, data.size(), &state),
             static_cast<size_t>(data.size()));
    QCOMPARE(Internal::headerReplyCurlCallback(&extra, 1, 1, &state), size_t(0));
    QCOMPARE(state.lifecycle.error(), NetworkError::OperationCancelled);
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
                                   "Retry-After: 86400\r\n\r\n"));
    QCOMPARE(response.finalResponseRetryAfter(), std::chrono::milliseconds(21600000));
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
