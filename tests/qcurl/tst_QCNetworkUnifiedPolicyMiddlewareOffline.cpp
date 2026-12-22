/**
 * @file tst_QCNetworkUnifiedPolicyMiddlewareOffline.cpp
 * @brief 基于 QCNetworkMiddleware 的统一策略（重试/脱敏日志/观测）纯离线门禁（MockHandler）
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkDefaultLogger.h"
#include "QCNetworkDiagnosticQueryPolicy.h"
#include "QCNetworkMiddleware.h"
#include "QCNetworkMiddlewareExtras.h"
#include "QCNetworkMockHandler.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkRetryPolicy.h"
#include "private/QCNetworkMiddlewareInternal_p.h"
#include "qcnetwork_mock_test_support.h"
#include "qcnetwork_retry_policy_test_helper.h"

#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QtTest/QtTest>

#include <chrono>

using namespace QCurl;

namespace {

class CancelOnRetry final : public QCNetworkMiddleware
{
public:
    void onReplyCreated(QCNetworkReply *reply) override
    {
        QObject::connect(reply,
                         &QCNetworkReply::retryAttempt,
                         reply,
                         &QCNetworkReply::cancel,
                         Qt::DirectConnection);
    }
};

} // namespace

class TestQCNetworkUnifiedPolicyMiddlewareOffline : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init();
    void cleanup();

    void testDefaultRetryPolicyInjected();
    void testExplicitNoRetryNotOverridden();
    void testRedactingLoggingNoLeak();
    void testReplyUsesLoggerSnapshotAfterManagerReplacement();
    void testObservabilityFieldsAndRetryCount_data();
    void testObservabilityFieldsAndRetryCount();
    void testDiagnosticQueryPolicyAcrossExtras_data();
    void testDiagnosticQueryPolicyAcrossExtras();

private:
    void verifyCancelledRetryWindow(QCNetworkReply *reply, const QSignalSpy &finished);
    static void verifyObservation(const QCNetworkDefaultLogger &logger,
                                  const QCNetworkReply &reply,
                                  const QByteArray &secret);

    QCNetworkAccessManager *m_manager = nullptr;
    QCNetworkMockHandler m_mock;
};

void TestQCNetworkUnifiedPolicyMiddlewareOffline::init()
{
    m_manager = new QCNetworkAccessManager(this);
    QCurl::TestSupport::setMockHandler(*m_manager, &m_mock);
    m_manager->setLogger({});
    m_manager->clearMiddlewares();

    m_mock.clear();
    m_mock.setGlobalDelay(0);
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::cleanup()
{
    if (m_manager) {
        m_manager->clearMiddlewares();
        m_manager->setLogger({});
        QCurl::TestSupport::setMockHandler(*m_manager, nullptr);
        m_manager->deleteLater();
        m_manager = nullptr;
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::testDefaultRetryPolicyInjected()
{
    const QUrl url("http://example.com/offline/policy/default_retry_injected");
    m_mock.enqueueResponse(HttpMethod::Get, url, QByteArray("fail"), 500);
    m_mock.enqueueResponse(HttpMethod::Get, url, QByteArray("ok"), 200);

    const QCNetworkRetryPolicy defaultPolicy
        = TestSupport::makeRetryPolicyOrFail(1,
                                             std::chrono::milliseconds(1),
                                             1.0,
                                             std::chrono::milliseconds(10));

    QCUnifiedRetryPolicyMiddleware retryMw(defaultPolicy);
    m_manager->addMiddleware(&retryMw);

    QCNetworkRequest request(url); // 未显式 setRetryPolicy
    auto *reply = m_manager->get(request);

    QSignalSpy retrySpy(reply, &QCNetworkReply::retryAttempt);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY(finishedSpy.wait(2000));

    QCOMPARE(retrySpy.count(), 1);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->readAll().value_or(QByteArray()), QByteArray("ok"));

    m_manager->clearMiddlewares();
    reply->deleteLater();
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::testExplicitNoRetryNotOverridden()
{
    const QUrl url("http://example.com/offline/policy/explicit_no_retry");
    m_mock.enqueueResponse(HttpMethod::Get, url, QByteArray("fail"), 500);
    m_mock.enqueueResponse(HttpMethod::Get, url, QByteArray("ok"), 200);

    const QCNetworkRetryPolicy defaultPolicy
        = TestSupport::makeRetryPolicyOrFail(2,
                                             std::chrono::milliseconds(1),
                                             1.0,
                                             std::chrono::milliseconds(10));

    QCUnifiedRetryPolicyMiddleware retryMw(defaultPolicy);
    m_manager->addMiddleware(&retryMw);

    QCNetworkRequest request(url);
    request.setRetryPolicy(QCNetworkRetryPolicy::noRetry()); // 显式禁用，不应被覆盖

    auto *reply = m_manager->get(request);
    QSignalSpy retrySpy(reply, &QCNetworkReply::retryAttempt);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY(finishedSpy.wait(2000));

    QCOMPARE(retrySpy.count(), 0);
    QCOMPARE(reply->error(), NetworkError::HttpInternalServerError);

    m_manager->clearMiddlewares();
    reply->deleteLater();
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::testRedactingLoggingNoLeak()
{
    QCNetworkDefaultLogger *defaultLogger = nullptr;
    const auto logger                     = QCNetworkLoggerHandle::createWithBorrow(&defaultLogger);
    defaultLogger->enableConsoleOutput(false);
    defaultLogger->setMinLogLevel(NetworkLogLevel::Debug);
    m_manager->setLogger(logger);

    QCRedactingLoggingMiddleware loggingMw;
    m_manager->addMiddleware(&loggingMw);

    const QByteArray secret("VERY_SECRET_TOKEN");
    const QUrl url(QStringLiteral("http://example.com/offline/policy/log_redaction?token=%1")
                       .arg(QString::fromLatin1(secret)));
    m_mock.mockResponse(HttpMethod::Get, url, QByteArray("ok"), 200);

    QCNetworkRequest request(url);
    request.setRawHeader("Authorization", QByteArray("Bearer ") + secret);

    auto *reply = m_manager->get(request);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY(finishedSpy.wait(2000));

    bool sawRedacted = false;
    for (const auto &entry : defaultLogger->entries()) {
        const QString msg = entry.message();
        QVERIFY2(!msg.contains(QString::fromLatin1(secret)), "日志中泄漏了敏感 token 明文");
        if (msg.contains(QStringLiteral("[REDACTED]"))) {
            sawRedacted = true;
        }
    }
    QVERIFY(sawRedacted);

    m_manager->clearMiddlewares();
    m_manager->setLogger({});
    reply->deleteLater();
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::testDiagnosticQueryPolicyAcrossExtras_data()
{
    QTest::addColumn<QCNetworkDiagnosticQueryPolicy>("policy");
    QTest::addColumn<int>("status");
    for (const auto policy :
         {QCNetworkDiagnosticQueryPolicy::Redacted, QCNetworkDiagnosticQueryPolicy::Full}) {
        for (const int status : {200, 503}) {
            QTest::newRow(qPrintable(
                QStringLiteral("policy-%1-status-%2").arg(static_cast<int>(policy)).arg(status)))
                << policy << status;
        }
    }
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::testDiagnosticQueryPolicyAcrossExtras()
{
    QFETCH(QCNetworkDiagnosticQueryPolicy, policy);
    QFETCH(int, status);
    QCNetworkDefaultLogger *capture = nullptr;
    const auto logger               = QCNetworkLoggerHandle::createWithBorrow(&capture);
    capture->enableConsoleOutput(false);
    capture->setMinLogLevel(NetworkLogLevel::Debug);
    m_manager->setLogger(logger);
    QCRedactingLoggingMiddleware logging;
    QCObservabilityMiddleware observability;
    m_manager->addMiddleware(&logging);
    m_manager->addMiddleware(&observability);
    const auto clear = qScopeGuard([this] { m_manager->clearMiddlewares(); });
    const QUrl url(QStringLiteral("http://synthetic-user:synthetic-url-secret@example.invalid/"
                                  "route?page=2&encoded=%2B#fragment-marker"));
    m_mock.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("OK"), status);
    QCNetworkRequest request(url);
    request.setDiagnosticQueryPolicy(policy);
    auto *reply = m_manager->get(request);
    request.setDiagnosticQueryPolicy(QCNetworkDiagnosticQueryPolicy::Redacted);
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    QVERIFY(finished.wait(2000));
    QCOMPARE(reply->diagnosticQueryPolicy(), policy);
    QCOMPARE(reply->url(), url);
    QCOMPARE(reply->httpStatusCode(), status);
    QCOMPARE(reply->error() == NetworkError::NoError, status == 200);
    const QString safeUrl = policy == QCNetworkDiagnosticQueryPolicy::Full
                                ? QStringLiteral("http://example.invalid/route?page=2&encoded=%2B")
                                : QStringLiteral("http://example.invalid/route?[REDACTED]");
    QSet<QString> categories;
    for (const auto &entry : capture->entries()) {
        const QString message = entry.message();
        QVERIFY(!message.contains(QStringLiteral("synthetic-url-secret")));
        QVERIFY(!message.contains(QStringLiteral("fragment-marker")));
        categories.insert(entry.category());
        if (entry.category() == QStringLiteral("Observability")) {
            const auto object = QJsonDocument::fromJson(message.toUtf8()).object();
            QCOMPARE(object.value(QStringLiteral("url")).toString(), safeUrl);
        } else if (entry.category() == QStringLiteral("Request")
                   || entry.category() == QStringLiteral("Response")) {
            QVERIFY2(message.contains(QStringLiteral("url=") + safeUrl), qPrintable(message));
        }
    }
    QVERIFY(categories.contains(QStringLiteral("Request")));
    QVERIFY(categories.contains(QStringLiteral("Response")));
    QVERIFY(categories.contains(QStringLiteral("Observability")));
    reply->deleteLater();
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::testReplyUsesLoggerSnapshotAfterManagerReplacement()
{
    m_mock.setGlobalDelay(20);
    QCNetworkDefaultLogger *originalDefaultLogger = nullptr;
    const auto originalLogger = QCNetworkLoggerHandle::createWithBorrow(&originalDefaultLogger);
    originalDefaultLogger->enableConsoleOutput(false);
    originalDefaultLogger->setMinLogLevel(NetworkLogLevel::Debug);
    m_manager->setLogger(originalLogger);

    QCRedactingLoggingMiddleware loggingMw;
    m_manager->addMiddleware(&loggingMw);

    const QUrl url(QStringLiteral("http://example.com/offline/policy/logger_snapshot"));
    m_mock.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("ok"), 200);

    auto *reply = m_manager->get(QCNetworkRequest(url));
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);

    const auto replacementLogger = QCNetworkLoggerHandle::create<QCNetworkDefaultLogger>();
    m_manager->setLogger(replacementLogger);

    QVERIFY(finishedSpy.wait(2000));
    const QCNetworkLoggerHandle retainedLogger = reply->loggerSnapshot();
    QCOMPARE(retainedLogger, originalLogger);

    bool sawResponse = false;
    for (const auto &entry : originalDefaultLogger->entries()) {
        if (entry.category() == QStringLiteral("Response")) {
            sawResponse = true;
            break;
        }
    }
    QVERIFY(sawResponse);

    m_manager->clearMiddlewares();
    reply->deleteLater();
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::testObservabilityFieldsAndRetryCount_data()
{
    QTest::addColumn<bool>("retry");
    QTest::addColumn<bool>("cancelFirst");
    QTest::addColumn<bool>("cancelLast");
    QTest::newRow("no-retry") << false << false << false;
    QTest::newRow("retry-success") << true << false << false;
    QTest::newRow("cancel-before-observer") << true << true << false;
    QTest::newRow("cancel-after-observer") << true << false << true;
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::testObservabilityFieldsAndRetryCount()
{
    QFETCH(bool, retry);
    QFETCH(bool, cancelFirst);
    QFETCH(bool, cancelLast);
    const bool cancelled = cancelFirst || cancelLast;
    m_mock.setCaptureEnabled(true);
    QCNetworkDefaultLogger *defaultLogger = nullptr;
    const auto logger                     = QCNetworkLoggerHandle::createWithBorrow(&defaultLogger);
    defaultLogger->enableConsoleOutput(false);
    defaultLogger->setMinLogLevel(NetworkLogLevel::Debug);
    m_manager->setLogger(logger);

    CancelOnRetry cancel;
    QCObservabilityMiddleware observer;
    if (cancelFirst) {
        m_manager->addMiddleware(&cancel);
    }
    m_manager->addMiddleware(&observer);
    if (cancelLast) {
        m_manager->addMiddleware(&cancel);
    }
    const auto clear = qScopeGuard([this] { m_manager->clearMiddlewares(); });

    const QByteArray secret("OBS_SECRET_TOKEN");
    const QUrl url(QStringLiteral("http://example.com/offline/policy/observability?token=%1")
                       .arg(QString::fromLatin1(secret)));

    if (retry) {
        QMap<QByteArray, QByteArray> headers;
        if (cancelled) {
            headers.insert(QByteArrayLiteral("Retry-After"), QByteArrayLiteral("3"));
        }
        m_mock.enqueueResponse(HttpMethod::Get, url, QByteArray("fail"), 503, headers);
    }
    m_mock.enqueueResponse(HttpMethod::Get, url, QByteArray("ok"), 200);
    QCNetworkRequest request(url);
    request.setRetryPolicy(TestSupport::makeRetryPolicyOrFail(1, std::chrono::milliseconds(1)));

    QPointer<QCNetworkReply> reply = m_manager->get(request);
    QVERIFY(reply);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY(finishedSpy.wait(2000));

    QCOMPARE(reply->error(), cancelled ? NetworkError::OperationCancelled : NetworkError::NoError);
    QCOMPARE(reply->retryAttemptCount(), retry ? 1 : 0);
    if (cancelled) {
        verifyCancelledRetryWindow(reply, finishedSpy);
        QVERIFY(reply);
    } else {
        QCOMPARE(reply->httpStatusCode(), 200);
        QCOMPARE(m_mock.capturedRequests().size(), retry ? 2 : 1);
    }
    verifyObservation(*defaultLogger, *reply, secret);
    reply->deleteLater();
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::verifyCancelledRetryWindow(
    QCNetworkReply *reply, const QSignalSpy &finished)
{
    const QPointer<QCNetworkReply> safeReply(reply);
    QCOMPARE(reply->cumulativeRetryDelay(), std::chrono::milliseconds(3000));
    QCOMPARE(m_mock.capturedRequests().size(), 1);
    QCOMPARE(finished.count(), 1);

    // 必须跨过退避窗口；立即为真的终态断言不能证明取消后没有延迟重发。
    constexpr int kObservationWindowMs = 3300;
    QElapsedTimer timer;
    timer.start();
    QTest::qWait(kObservationWindowMs);
    QVERIFY(timer.elapsed() >= kObservationWindowMs);
    QVERIFY(safeReply);
    QCOMPARE(safeReply->state(), ReplyState::Cancelled);
    QCOMPARE(safeReply->error(), NetworkError::OperationCancelled);
    QCOMPARE(safeReply->retryAttemptCount(), 1);
    QCOMPARE(safeReply->cumulativeRetryDelay(), std::chrono::milliseconds(3000));
    QCOMPARE(finished.count(), 1);
    QCOMPARE(m_mock.capturedRequests().size(), 1);
    qInfo() << "R-05: observedWindowMs=" << timer.elapsed()
            << "plannedDelayMs=" << safeReply->cumulativeRetryDelay().count()
            << "requests=" << m_mock.capturedRequests().size()
            << "replyAttempts=" << safeReply->retryAttemptCount();
}

void TestQCNetworkUnifiedPolicyMiddlewareOffline::verifyObservation(
    const QCNetworkDefaultLogger &logger, const QCNetworkReply &reply, const QByteArray &secret)
{
    QJsonObject obj;
    for (const auto &entry : logger.entries()) {
        if (entry.category() != QStringLiteral("Observability")) {
            continue;
        }
        QVERIFY(obj.isEmpty());
        obj = QJsonDocument::fromJson(entry.message().toUtf8()).object();
        QVERIFY(!obj.isEmpty());
    }
    QVERIFY(obj.value(QStringLiteral("url")).isString());
    QVERIFY(!obj.value(QStringLiteral("url")).toString().contains(QString::fromLatin1(secret)));
    QCOMPARE(obj.value(QStringLiteral("method")).toString(), QStringLiteral("GET"));
    QCOMPARE(obj.value(QStringLiteral("httpStatusCode")).toInt(-1), reply.httpStatusCode());
    QCOMPARE(obj.value(QStringLiteral("attemptCount")).toInt(-1), reply.retryAttemptCount());
    QCOMPARE(obj.value(QStringLiteral("error")).toInt(-1), static_cast<int>(reply.error()));
    QVERIFY(obj.value(QStringLiteral("durationMs")).toDouble(-1) >= 0.0);
    QVERIFY(obj.contains(QStringLiteral("bytesReceived")));
    QVERIFY(obj.contains(QStringLiteral("bytesTotal")));
}

QTEST_MAIN(TestQCNetworkUnifiedPolicyMiddlewareOffline)
#include "tst_QCNetworkUnifiedPolicyMiddlewareOffline.moc"
