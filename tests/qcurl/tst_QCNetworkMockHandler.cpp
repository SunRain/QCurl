// SPDX-License-Identifier: MIT
// Copyright (c) 2025 QCurl Project

#include "QCNetworkAccessManager.h"
#include "QCNetworkDownloadToDeviceJob.h"
#include "QCNetworkError.h"
#include "QCNetworkMockHandler.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkRetryPolicy.h"
#include "QCNetworkTimeoutConfig.h"
#include "qcnetwork_mock_test_support.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEvent>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTimer>
#include <QUrl>
#include <QtTest>

#include <cstddef>
#include <limits>
#include <new>

using namespace QCurl;

namespace {

[[nodiscard]] auto restoreMockChaosOnExit()
{
    return qScopeGuard([previous = qgetenv("QCURL_TEST_MOCK_CHAOS")] {
        if (previous.isNull()) {
            qunsetenv("QCURL_TEST_MOCK_CHAOS");
        } else {
            qputenv("QCURL_TEST_MOCK_CHAOS", previous);
        }
    });
}

} // namespace

/**
 * @brief MockHandler 单元测试
 *
 * 测试 Mock 处理器的响应模拟、错误模拟和延迟设置。
 *
 */
class TestQCNetworkMockHandler : public QObject
{
    Q_OBJECT

public:
    TestQCNetworkMockHandler() = default;

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    // Mock 功能测试
    void testMockResponse();
    void testMockError();
    void testMockHandlerIntegration();
    void testSequenceConsumption();
    void appendedSequenceBecomesNext();
    void readyReadHasResponseMetadata_data();
    void readyReadHasResponseMetadata();
    void testGlobalDelayApplied();
    void testRequestCapture();
    void refusedMockBodyLimit_data();
    void refusedMockBodyLimit();
    void testRetryAfterMetadata_data();
    void testRetryAfterMetadata();
    void testCapturedRequestAccessorsAndTimeoutClearing();
    void testCapturedRequestSharedDataDetachesOnWrite();
    void testNullClearDoesNotPoisonReusedManagerAddress();
    void testStaleResumeDoesNotResumeRetry();
    void runningCancellationDoesNotArmReceiveTimer();

private:
    Q_DISABLE_COPY_MOVE(TestQCNetworkMockHandler)

    QCNetworkAccessManager *m_manager = nullptr;
    QCNetworkMockHandler m_mockHandler;
};

void TestQCNetworkMockHandler::testStaleResumeDoesNotResumeRetry()
{
    using namespace std::chrono_literals;
    const auto restore = restoreMockChaosOnExit();
    QVERIFY(qputenv("QCURL_TEST_MOCK_CHAOS",
                    "action=pause_recv;action_point=before_finish;resume_delay_ms=1000"));
    TestSupport::setMockHandler(*m_manager, &m_mockHandler);
    const QUrl url(QStringLiteral("http://mock.invalid/stale-resume"));
    m_mockHandler.enqueueResponse(HttpMethod::Get, url, {}, 503);
    m_mockHandler.enqueueResponse(HttpMethod::Get, url, {}, 200);
    QCNetworkRequest request(url);
    QCNetworkTimeoutConfig timeout;
    timeout.setReceiveIdleTimeout(200ms);
    request.setTimeoutConfig(timeout);
    QCNetworkRetryPolicy retry;
    QCOMPARE(retry.setMaxRetries(1), QCNetworkRetryPolicy::UpdateResult::Applied);
    QCOMPARE(retry.setInitialDelay(500ms), QCNetworkRetryPolicy::UpdateResult::Applied);
    request.setRetryPolicy(retry);
    auto *reply = m_manager->get(request);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    int pauses = 0;
    connect(reply, &QCNetworkReply::stateChanged, reply, [&](ReplyState state) {
        if (state == ReplyState::Paused && ++pauses == 1) {
            QTimer::singleShot(50, reply, [reply] { reply->resumeTransport(); });
        }
    });
    QTRY_COMPARE_WITH_TIMEOUT(pauses, 2, 2000);
    // 旧 attempt 的 1s 自动恢复已到期，新 attempt 的恢复尚未到期。
    QTest::qWait(600);
    QVERIFY(reply->isPaused());
    QCOMPARE(reply->retryAttemptCount(), 1);
    QCOMPARE(done.size(), 0);
    reply->cancel();
    QTRY_COMPARE(done.size(), 1);
    QVERIFY(!reply->isReceiveIdleTimeout());
}

void TestQCNetworkMockHandler::runningCancellationDoesNotArmReceiveTimer()
{
    using namespace std::chrono_literals;
    TestSupport::setMockHandler(*m_manager, &m_mockHandler);
    const QUrl url(QStringLiteral("http://mock.invalid/cancel-running"));
    m_mockHandler.mockResponse(HttpMethod::Get, url, "unused");
    m_mockHandler.setGlobalDelay(50);
    QCNetworkRequest request(url);
    QCNetworkTimeoutConfig timeout;
    timeout.setReceiveIdleTimeout(20ms);
    request.setTimeoutConfig(timeout);
    auto *reply = m_manager->get(request);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QSignalSpy ready(reply, &QCNetworkReply::readyRead);
    connect(reply, &QCNetworkReply::stateChanged, reply, [reply](ReplyState state) {
        if (state == ReplyState::Running) {
            reply->cancel();
        }
    });
    reply->execute();
    QCOMPARE(reply->state(), ReplyState::Cancelled);
    for (const auto *timer : reply->findChildren<QTimer *>()) {
        QVERIFY(!timer->isActive());
    }
    QTest::qWait(80);
    QCOMPARE(done.size(), 1);
    QCOMPARE(ready.size(), 0);
    QVERIFY(!reply->isReceiveIdleTimeout());
}

void TestQCNetworkMockHandler::appendedSequenceBecomesNext()
{
    TestSupport::setMockHandler(*m_manager, &m_mockHandler);
    const QUrl url("http://mock.invalid/append");
    m_mockHandler.enqueueResponse(HttpMethod::Get, url, "A");
    const QList<QByteArray> expected{"A", "A", "B", "B", "C"};
    for (int i = 0; i < expected.size(); ++i) {
        if (i == 2)
            m_mockHandler.enqueueResponse(HttpMethod::Get, url, "B");
        if (i == 4)
            m_mockHandler.mockResponse(HttpMethod::Get, url, "C");
        auto *reply = m_manager->get(QCNetworkRequest(url));
        QSignalSpy done(reply, &QCNetworkReply::finished);
        QVERIFY(done.wait(2000));
        QCOMPARE(reply->readAll().value(), expected[i]);
        reply->deleteLater();
    }
}

void TestQCNetworkMockHandler::readyReadHasResponseMetadata_data()
{
    QTest::addColumn<bool>("chaos");
    QTest::addColumn<bool>("cancel");
    QTest::addColumn<bool>("rawHeaders");
    for (const bool rawHeaders : {false, true}) {
        const QByteArray suffix = rawHeaders ? "-raw-headers" : "-header-map";
        QTest::newRow(("ordinary-finish" + suffix).constData()) << false << false << rawHeaders;
        QTest::newRow(("ordinary-cancel" + suffix).constData()) << false << true << rawHeaders;
        QTest::newRow(("chaos-finish" + suffix).constData()) << true << false << rawHeaders;
        QTest::newRow(("chaos-cancel" + suffix).constData()) << true << true << rawHeaders;
    }
}

void TestQCNetworkMockHandler::readyReadHasResponseMetadata()
{
    QFETCH(bool, chaos);
    QFETCH(bool, cancel);
    QFETCH(bool, rawHeaders);
    const auto restore = restoreMockChaosOnExit();
    QVERIFY(qputenv("QCURL_TEST_MOCK_CHAOS",
                    chaos
                        ? QByteArrayLiteral("seed=7;max_chunk_bytes=1;chunk_delay_ms=1;action=none")
                        : QByteArrayLiteral("0")));
    TestSupport::setMockHandler(*m_manager, &m_mockHandler);
    const QUrl url(QStringLiteral("http://mock.invalid/headers"));
    const QByteArray payload("partial");
    const QByteArray headerData("HTTP/1.1 100 Continue\r\nX-Mock: interim\r\n\r\n"
                                "HTTP/1.1 206 Partial Content\r\nx-MoCk: yes\r\n\r\n");
    if (rawHeaders) {
        m_mockHandler.mockResponse(HttpMethod::Get, url, payload, 206, {}, headerData);
    } else {
        m_mockHandler.mockResponse(HttpMethod::Get, url, payload, 206, {{"X-Mock", "yes"}});
    }
    auto *reply               = m_manager->get(QCNetworkRequest(url));
    qsizetype ready           = 0;
    int readyAfterFinished    = 0;
    int progressAfterFinished = 0;
    int firstStatus           = 0;
    QByteArray firstHeader;
    QByteArray received;
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QSignalSpy progress(reply, &QCNetworkReply::downloadProgress);
    QObject context;
    connect(reply, &QCNetworkReply::readyRead, &context, [&] {
        if (!done.isEmpty()) {
            ++readyAfterFinished;
        }
        if (++ready == 1) {
            firstStatus = reply->httpStatusCode();
            firstHeader = reply->rawHeader("X-Mock");
        }
        received += reply->readAll().value_or(QByteArray());
        if (cancel && ready == 1) {
            reply->cancel();
        }
    });
    connect(reply, &QCNetworkReply::downloadProgress, &context, [&] {
        if (!done.isEmpty()) {
            ++progressAfterFinished;
        }
    });
    QVERIFY(done.wait(2000));
    if (cancel) {
        QTest::qWait(30);
    }
    QCOMPARE(done.size(), 1);
    QCOMPARE(firstStatus, 206);
    QCOMPARE(firstHeader, QByteArray("yes"));
    QCOMPARE(ready, chaos && !cancel ? payload.size() : 1);
    QCOMPARE(readyAfterFinished, 0);
    QCOMPARE(progressAfterFinished, 0);
    QCOMPARE(received, chaos && cancel ? payload.first(1) : payload);
    QCOMPARE(reply->state(), cancel ? ReplyState::Cancelled : ReplyState::Finished);
    QCOMPARE(reply->httpStatusCode(), 206);
    QCOMPARE(reply->rawHeader("X-Mock"), QByteArray("yes"));
    if (chaos && !cancel) {
        QCOMPARE(progress.size(), payload.size());
        QCOMPARE(progress.last().at(0).toLongLong(), qint64(payload.size()));
        QCOMPARE(progress.last().at(1).toLongLong(), qint64(payload.size()));
    } else if (cancel) {
        QCOMPARE(progress.size(), 0);
    }
}

void TestQCNetworkMockHandler::initTestCase() {}

void TestQCNetworkMockHandler::cleanupTestCase() {}

void TestQCNetworkMockHandler::init()
{
    m_manager = new QCNetworkAccessManager(this);
    m_mockHandler.clear();
}

void TestQCNetworkMockHandler::cleanup()
{
    if (m_manager) {
        QCurl::TestSupport::setMockHandler(*m_manager, nullptr);
        m_manager->deleteLater();
        m_manager = nullptr;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
}

/**
 * @brief 测试模拟成功响应
 */
void TestQCNetworkMockHandler::testMockResponse()
{
    // Arrange
    QUrl url("http://example.com/api/test");
    QByteArray mockData = "{\"status\":\"success\"}";
    int statusCode      = 200;

    // Act
    m_mockHandler.mockResponse(HttpMethod::Get, url, mockData, statusCode);

    // Assert
    QVERIFY(m_mockHandler.hasMock(HttpMethod::Get, url));

    int retrievedStatus      = 0;
    QByteArray retrievedData = m_mockHandler.getMockResponse(HttpMethod::Get, url, retrievedStatus);

    QCOMPARE(retrievedData, mockData);
    QCOMPARE(retrievedStatus, statusCode);

    // Test clearing
    m_mockHandler.clear();
    QVERIFY(!m_mockHandler.hasMock(HttpMethod::Get, url));
}

/**
 * @brief 测试模拟错误响应
 */
void TestQCNetworkMockHandler::testMockError()
{
    // Arrange
    QUrl url("http://example.com/api/error");
    NetworkError error = NetworkError::ConnectionRefused;

    // Act
    m_mockHandler.mockError(HttpMethod::Get, url, error);

    // Assert
    QVERIFY(m_mockHandler.hasMock(HttpMethod::Get, url));

    NetworkError retrievedError = m_mockHandler.getMockError(HttpMethod::Get, url);
    QCOMPARE(retrievedError, error);

    m_mockHandler.enqueueError(HttpMethod::Get, url, NetworkError::ConnectionTimeout);
    m_mockHandler.enqueueResponse(HttpMethod::Get, url, {}, 503);
    TestSupport::setMockHandler(*m_manager, &m_mockHandler);
    const auto checkReply = [&](NetworkError expected, int status) {
        auto *reply = m_manager->get(QCNetworkRequest(url));
        QVERIFY(QSignalSpy(reply, &QCNetworkReply::finished).wait(1000));
        QCOMPARE(reply->error(), expected);
        QCOMPARE(reply->httpStatusCode(), status);
        reply->deleteLater();
    };
    checkReply(error, 0);
    checkReply(NetworkError::ConnectionTimeout, 0);
    checkReply(NetworkError::HttpServiceUnavailable, 503);
}

/**
 * @brief 测试 MockHandler 与 Manager 集成
 */
void TestQCNetworkMockHandler::testMockHandlerIntegration()
{
    // Arrange
    QCNetworkMockHandler handler;
    const QUrl mockUrl("http://example.com/mock/test");
    const QByteArray mockResponse = "Mock Response Data";

    handler.mockResponse(HttpMethod::Get, mockUrl, mockResponse, 200);
    QCurl::TestSupport::setMockHandler(*m_manager, &handler);

    // Act
    QCNetworkRequest request(mockUrl);
    auto *reply = m_manager->get(request);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);

    // Assert
    QVERIFY(finishedSpy.wait(1000));
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->readAll().value_or(QByteArray()), mockResponse);

    reply->deleteLater();

    // method+url 是唯一匹配合同，不同方法互不回退。
    handler.clear();
    handler.mockResponse(HttpMethod::Get, mockUrl, QByteArray("any"), 200);
    handler.mockResponse(HttpMethod::Post, mockUrl, QByteArray("post"), 200);

    QCNetworkRequest postReq(mockUrl);
    auto *postReply = m_manager->post(postReq, QByteArray("x"));
    QSignalSpy postFinishedSpy(postReply, &QCNetworkReply::finished);
    QVERIFY(postFinishedSpy.wait(1000));
    QCOMPARE(postReply->error(), NetworkError::NoError);
    QCOMPARE(postReply->readAll().value_or(QByteArray()), QByteArray("post"));
    postReply->deleteLater();
}

void TestQCNetworkMockHandler::testSequenceConsumption()
{
    QCNetworkMockHandler handler;
    const QUrl url("http://example.com/mock/seq");
    handler.enqueueResponse(HttpMethod::Get, url, QByteArray("v1"), 200);
    handler.enqueueResponse(HttpMethod::Get, url, QByteArray("v2"), 200);

    QCurl::TestSupport::setMockHandler(*m_manager, &handler);

    QCNetworkRequest request(url);

    auto *r1 = m_manager->get(request);
    QVERIFY(QSignalSpy(r1, &QCNetworkReply::finished).wait(1000));
    QCOMPARE(r1->readAll().value_or(QByteArray()), QByteArray("v1"));
    r1->deleteLater();

    auto *r2 = m_manager->get(request);
    QVERIFY(QSignalSpy(r2, &QCNetworkReply::finished).wait(1000));
    QCOMPARE(r2->readAll().value_or(QByteArray()), QByteArray("v2"));
    r2->deleteLater();

    // 队列耗尽后复用最后一条
    auto *r3 = m_manager->get(request);
    QVERIFY(QSignalSpy(r3, &QCNetworkReply::finished).wait(1000));
    QCOMPARE(r3->readAll().value_or(QByteArray()), QByteArray("v2"));
    r3->deleteLater();
}

void TestQCNetworkMockHandler::testGlobalDelayApplied()
{
    QCNetworkMockHandler handler;
    const QUrl url("http://example.com/mock/delay");
    handler.setGlobalDelay(50);
    handler.mockResponse(HttpMethod::Get, url, QByteArray("ok"), 200);

    QCurl::TestSupport::setMockHandler(*m_manager, &handler);

    QCNetworkRequest request(url);
    QElapsedTimer timer;
    timer.start();

    auto *reply = m_manager->get(request);
    QVERIFY(QSignalSpy(reply, &QCNetworkReply::finished).wait(2000));

    QVERIFY(timer.elapsed() >= 30);
    reply->deleteLater();

    handler.setGlobalDelay(-1);
    QCOMPARE(handler.globalDelay(), 0);
}

void TestQCNetworkMockHandler::testNullClearDoesNotPoisonReusedManagerAddress()
{
    alignas(QCNetworkAccessManager) std::byte storage[sizeof(QCNetworkAccessManager)];
    auto createManager = [&storage]() { return new (storage) QCNetworkAccessManager; };

    auto *first = createManager();
    QCurl::TestSupport::setMockHandler(first, nullptr);
    first->~QCNetworkAccessManager();

    QCNetworkMockHandler handler;
    auto *second = createManager();
    QCurl::TestSupport::setMockHandler(second, &handler);
    QCOMPARE(QCurl::TestSupport::mockHandler(second), &handler);
    second->~QCNetworkAccessManager();

    auto *third      = createManager();
    auto *unexpected = QCurl::TestSupport::mockHandler(third);
    QCurl::TestSupport::setMockHandler(third, nullptr);
    third->~QCNetworkAccessManager();

    QCOMPARE(unexpected, nullptr);
}

void TestQCNetworkMockHandler::testRequestCapture()
{
    QCNetworkMockHandler handler;
    handler.setCaptureEnabled(true);
    handler.setCaptureBodyPreviewLimit(3);

    const QUrl url("http://example.com/mock/capture");
    handler.mockResponse(HttpMethod::Post, url, QByteArray("ok"), 200);
    QCurl::TestSupport::setMockHandler(*m_manager, &handler);

    QCNetworkRequest request(url);
    request.appendRawHeader("X-Z", "a").appendRawHeader("X-A", "b").appendRawHeader("x-z", "c");
    request.setRawHeader("X-Test", "1234");
    auto *reply = m_manager->post(request, QByteArray("abcdef"));
    QVERIFY(QSignalSpy(reply, &QCNetworkReply::finished).wait(1000));

    const auto captured = handler.takeCapturedRequests();
    QCOMPARE(captured.size(), 1);
    QCOMPARE(captured[0].url(), url);
    QCOMPARE(captured[0].method(), HttpMethod::Post);
    QCOMPARE(captured[0].bodySize(), 6);
    QCOMPARE(captured[0].bodyPreview(), QByteArray("abc"));

    const QList<RawHeaderPair> expectedHeaders{{"X-Z", "a"},
                                               {"X-A", "b"},
                                               {"x-z", "c"},
                                               {"X-Test", "1234"}};
    QCOMPARE(captured[0].headers(), expectedHeaders);

    reply->deleteLater();
}

void TestQCNetworkMockHandler::testCapturedRequestAccessorsAndTimeoutClearing()
{
    QCNetworkCapturedRequest request;
    const QUrl url(QStringLiteral("http://example.com/mock/value"));
    QVERIFY(!request.followLocation());
    QVERIFY(!request.connectTimeoutMs().has_value());
    QVERIFY(!request.totalTimeoutMs().has_value());

    request.setUrl(url);
    request.setMethod(HttpMethod::Put);
    request.addHeader(QByteArrayLiteral("X-One"), QByteArrayLiteral("1"));
    request.addHeader(QByteArrayLiteral("X-Two"), QByteArrayLiteral("2"));
    request.setBodyPreview(QByteArrayLiteral("abcdef"));
    request.setBodySize(12);
    request.setFollowLocation(false);
    request.setConnectTimeoutMs(250);
    request.setReceiveIdleTimeoutMs(500);
    request.setTotalTimeoutMs(1000);

    QCOMPARE(request.url(), url);
    QCOMPARE(request.method(), HttpMethod::Put);
    QCOMPARE(request.headers().size(), 2);
    QCOMPARE(request.bodyPreview(), QByteArrayLiteral("abcdef"));
    QCOMPARE(request.bodySize(), qsizetype(12));
    QVERIFY(!request.followLocation());
    QVERIFY(request.connectTimeoutMs().has_value());
    QCOMPARE(request.connectTimeoutMs().value(), qint64(250));
    QCOMPARE(request.receiveIdleTimeoutMs().value(), qint64(500));
    QVERIFY(request.totalTimeoutMs().has_value());
    QCOMPARE(request.totalTimeoutMs().value(), qint64(1000));

    request.clearConnectTimeoutMs();
    request.clearReceiveIdleTimeoutMs();
    request.clearTotalTimeoutMs();
    QVERIFY(!request.connectTimeoutMs().has_value());
    QVERIFY(!request.receiveIdleTimeoutMs().has_value());
    QVERIFY(!request.totalTimeoutMs().has_value());
}

void TestQCNetworkMockHandler::testCapturedRequestSharedDataDetachesOnWrite()
{
    QCNetworkCapturedRequest original;
    const QUrl url(QStringLiteral("http://example.com/mock/value"));
    original.setUrl(url);
    original.setMethod(HttpMethod::Put);
    original.addHeader(QByteArrayLiteral("X-One"), QByteArrayLiteral("1"));
    original.addHeader(QByteArrayLiteral("X-Two"), QByteArrayLiteral("2"));
    original.setBodyPreview(QByteArrayLiteral("abcdef"));
    original.setBodySize(12);
    original.setFollowLocation(false);
    original.setConnectTimeoutMs(250);
    original.setTotalTimeoutMs(1000);

    QCNetworkCapturedRequest copy = original;
    copy.setUrl(QUrl(QStringLiteral("http://example.com/mock/copy")));
    copy.addHeader(QByteArrayLiteral("X-Copy"), QByteArrayLiteral("yes"));
    copy.setBodyPreview(QByteArrayLiteral("z"));
    copy.setBodySize(1);
    copy.setFollowLocation(true);
    copy.clearConnectTimeoutMs();
    copy.setTotalTimeoutMs(2000);

    QCOMPARE(original.url(), url);
    QCOMPARE(original.headers().size(), 2);
    QCOMPARE(original.bodyPreview(), QByteArrayLiteral("abcdef"));
    QCOMPARE(original.bodySize(), qsizetype(12));
    QVERIFY(!original.followLocation());
    QCOMPARE(original.connectTimeoutMs().value(), qint64(250));
    QCOMPARE(original.totalTimeoutMs().value(), qint64(1000));

    QCOMPARE(copy.headers().size(), 3);
    QCOMPARE(copy.bodyPreview(), QByteArrayLiteral("z"));
    QCOMPARE(copy.bodySize(), qsizetype(1));
    QVERIFY(copy.followLocation());
    QVERIFY(!copy.connectTimeoutMs().has_value());
    QCOMPARE(copy.totalTimeoutMs().value(), qint64(2000));

    copy.clearTotalTimeoutMs();
    QVERIFY(!copy.totalTimeoutMs().has_value());
}

void TestQCNetworkMockHandler::testRetryAfterMetadata_data()
{
    QTest::addColumn<QByteArray>("value");
    QTest::addColumn<bool>("present");
    QTest::addColumn<qint64>("minimumMs");
    QTest::addColumn<qint64>("maximumMs");
    const auto date = QDateTime::currentDateTimeUtc().addSecs(120).toString(Qt::RFC2822Date).toUtf8();
    QTest::newRow("seconds") << QByteArrayLiteral("7") << true << qint64(7000) << qint64(7000);
    QTest::newRow("zero") << QByteArrayLiteral("0") << true << qint64(0) << qint64(0);
    QTest::newRow("date") << date << true << qint64(118000) << qint64(121000);
    QTest::newRow("invalid") << QByteArrayLiteral("not-a-delay") << true << qint64(-1)
                             << qint64(-1);
    QTest::newRow("negative") << QByteArrayLiteral("-1") << true << qint64(-1) << qint64(-1);
    QTest::newRow("above-bundled-limit-caps-at-six-hours")
        << QByteArrayLiteral("9223372036854775807") << true << qint64(21600000) << qint64(21600000);
    QTest::newRow("missing") << QByteArray() << false << qint64(-1) << qint64(-1);
}

void TestQCNetworkMockHandler::testRetryAfterMetadata()
{
    QFETCH(QByteArray, value);
    QFETCH(bool, present);
    QFETCH(qint64, minimumMs);
    QFETCH(qint64, maximumMs);
    const QUrl url(QStringLiteral("http://example.com/mock/retry-after"));
    QMap<QByteArray, QByteArray> headers;
    if (present) {
        headers.insert(QByteArrayLiteral("rEtRy-AfTeR"), value);
    }
    m_mockHandler.mockResponse(HttpMethod::Get, url, {}, 429, headers);
    TestSupport::setMockHandler(m_manager, &m_mockHandler);
    auto *reply = m_manager->get(QCNetworkRequest(url));
    QVERIFY(QSignalSpy(reply, &QCNetworkReply::finished).wait(1000));
    QCOMPARE(reply->error(), NetworkError::HttpTooManyRequests);
    const auto delay = reply->finalResponseRetryAfter();
    QCOMPARE(delay.has_value(), minimumMs >= 0);
    if (delay) {
        QVERIFY(delay->count() >= minimumMs);
        QVERIFY(delay->count() <= maximumMs);
    }
    QCOMPARE(reply->retryAttemptCount(), 0);
    QCOMPARE(reply->cumulativeRetryDelay(), std::chrono::milliseconds(0));
    reply->deleteLater();
}

void TestQCNetworkMockHandler::refusedMockBodyLimit_data()
{
    QTest::addColumn<bool>("chaos");
    QTest::addColumn<int>("status");
    for (const bool chaos : {false, true}) {
        for (const int status : {302, 404, 503}) {
            const auto name = QByteArray(chaos ? "chunks-" : "whole-") + QByteArray::number(status);
            QTest::newRow(name.constData()) << chaos << status;
        }
    }
}

void TestQCNetworkMockHandler::refusedMockBodyLimit()
{
    QFETCH(bool, chaos);
    QFETCH(int, status);
    const auto restore = restoreMockChaosOnExit();
    qputenv("QCURL_TEST_MOCK_CHAOS", chaos ? "seed=7;max_chunk_bytes=65536;action=none" : "0");
    const QUrl url(QStringLiteral("http://mock.invalid/body-limit"));
    const QByteArray body(1024 * 1024 + 1, 'x');
    m_mockHandler.enqueueResponse(HttpMethod::Get, url, body, status);
    m_mockHandler.enqueueResponse(HttpMethod::Get, url, "success", 200);
    TestSupport::setMockHandler(*m_manager, &m_mockHandler);
    QCNetworkRequest request(url);
    if (status == 503) {
        auto retry = QCNetworkRetryPolicy::standardRetry();
        QCOMPARE(retry.setMaxRetries(1), QCNetworkRetryPolicy::UpdateResult::Applied);
        QCOMPARE(retry.setInitialDelay(std::chrono::milliseconds(1)),
                 QCNetworkRetryPolicy::UpdateResult::Applied);
        request.setRetryPolicy(retry);
    }
    QBuffer output;
    QVERIFY(output.open(QIODevice::WriteOnly));
    QCNetworkDownloadToDeviceJob job(m_manager, request, &output);
    QSignalSpy done(&job, &QCNetworkTransferJob::finished);
    job.start();
    QVERIFY(done.wait(3000));
    const auto *reply = job.reply();
    QVERIFY(reply);
    QVERIFY(!reply->diagnosticCurlCode());
    QVERIFY(!reply->libcurlRetryAfterSeconds());
    if (status == 503) {
        QCOMPARE(job.error(), NetworkError::NoError);
        QCOMPARE(reply->retryAttemptCount(), 1);
        QCOMPARE(output.data(), QByteArray("success"));
    } else {
        QCOMPARE(job.error(),
                 status == 404 ? NetworkError::HttpNotFound : NetworkError::BodyTooLarge);
        QVERIFY(output.data().isEmpty());
        QVERIFY(reply->bytesAvailable() <= 1024 * 1024);
        QVERIFY(reply->errorString().contains(QStringLiteral("bounded retention is incomplete")));
    }
}

QTEST_MAIN(TestQCNetworkMockHandler)
#include "tst_QCNetworkMockHandler.moc"
