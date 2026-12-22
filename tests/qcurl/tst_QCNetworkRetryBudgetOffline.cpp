/**
 * @file
 * @brief 离线验证重试预算与失败响应保留，不访问外部服务。
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkMockHandler.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkRetryPolicy.h"
#include "private/QCNetworkRetryPolicy_p.h"
#include "private/QCReplyRetry_p.h"
#include "qcnetwork_mock_test_support.h"
#include "qcnetwork_retry_policy_test_helper.h"

#include <QElapsedTimer>
#include <QSignalSpy>
#include <QtTest>

#include <cmath>
#include <limits>

using namespace QCurl;
using namespace std::chrono_literals;

class TestQCNetworkRetryBudgetOffline : public QObject
{
    Q_OBJECT

public:
    TestQCNetworkRetryBudgetOffline() = default;

private Q_SLOTS:
    void init();
    void cleanup();
    void budgetArithmetic_data();
    void budgetArithmetic();
    void budgetUpdatesAreTransactional();
    void decreasingBackoff_data();
    void decreasingBackoff();
    void boundedBackoffCalculation_data();
    void boundedBackoffCalculation();
    void retryAfterQuery_data();
    void retryAfterQuery();
    void cumulativeBudget_data();
    void cumulativeBudget();
    void elapsedBudgetIncludesTransferTime();
    void retryAfterCannotExceedBudget_data();
    void retryAfterCannotExceedBudget();
    void nonIdempotentRetryRequiresBothOptInAndKey_data();
    void nonIdempotentRetryRequiresBothOptInAndKey();

private:
    Q_DISABLE_COPY_MOVE(TestQCNetworkRetryBudgetOffline)

    QCNetworkAccessManager m_manager;
    QCNetworkMockHandler m_mock;
};

void TestQCNetworkRetryBudgetOffline::init()
{
    Internal::setRetryJitterFractionForTest(0.0);
    m_mock.clear();
    m_mock.setGlobalDelay(0);
    m_mock.setCaptureEnabled(true);
    m_mock.clearCapturedRequests();
    TestSupport::setMockHandler(m_manager, &m_mock);
}

void TestQCNetworkRetryBudgetOffline::cleanup()
{
    TestSupport::setMockHandler(m_manager, nullptr);
    Internal::setRetryJitterFractionForTest(std::nullopt);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

void TestQCNetworkRetryBudgetOffline::budgetArithmetic_data()
{
    QTest::addColumn<qint64>("used");
    QTest::addColumn<qint64>("limit");
    QTest::addColumn<bool>("accepted");
    const auto max = std::chrono::milliseconds::max().count();
    QTest::newRow("used-over-limit") << qint64(10) << qint64(9) << false;
    QTest::newRow("overflow-rejected") << qint64(max - 3) << qint64(max) << false;
    QTest::newRow("exact-limit") << qint64(max - 5) << qint64(max) << true;
    QTest::newRow("unlimited-saturates") << qint64(max - 3) << qint64(-1) << true;
}

void TestQCNetworkRetryBudgetOffline::budgetArithmetic()
{
    QFETCH(qint64, used);
    QFETCH(qint64, limit);
    QFETCH(bool, accepted);
    Internal::QCReplyRetry retry;
    Internal::ReplyRetryAttemptFacts facts;
    facts.error = NetworkError::HttpServiceUnavailable;
    const QCNetworkRequest request(QUrl(QStringLiteral("http://example.com/budget-arithmetic")));
    Internal::setRetryJitterFractionForTest(1.0);
    const auto initial = TestSupport::makeRetryPolicyOrFail(2,
                                                            std::chrono::milliseconds(used),
                                                            1.0,
                                                            std::chrono::milliseconds(used));
    const auto seed    = retry.evaluate(initial, HttpMethod::Get, request, facts);
    QVERIFY(seed);
    retry.commit(*seed);
    QCOMPARE(retry.cumulativeDelay(), std::chrono::milliseconds(used));

    Internal::setRetryJitterFractionForTest(0.0);
    auto policy = TestSupport::makeRetryPolicyOrFail(2, 10ms, 1.0, 10ms);
    if (limit >= 0) {
        QCOMPARE(policy.setMaxCumulativeDelay(std::chrono::milliseconds(limit)),
                 QCNetworkRetryPolicy::UpdateResult::Applied);
    }
    const auto proposal = retry.evaluate(policy, HttpMethod::Get, request, facts);
    QCOMPARE(proposal.has_value(), accepted);
    QCOMPARE(retry.attemptCount(), 1);
    QCOMPARE(retry.cumulativeDelay(), std::chrono::milliseconds(used));
    if (proposal) {
        QCOMPARE(proposal->delay, 5ms);
        retry.commit(*proposal);
    }
    QCOMPARE(retry.attemptCount(), accepted ? 2 : 1);
    QCOMPARE(retry.cumulativeDelay(),
             accepted ? std::chrono::milliseconds::max() : std::chrono::milliseconds(used));
}

void TestQCNetworkRetryBudgetOffline::decreasingBackoff_data()
{
    QTest::addColumn<double>("multiplier");
    QTest::addColumn<int>("maximum");
    QTest::newRow("zero-equal-cap") << 0.0 << 1000;
    QTest::newRow("zero-higher-cap") << 0.0 << 1001;
    QTest::newRow("half-equal-cap") << 0.5 << 1000;
    QTest::newRow("half-lower-cap") << 0.5 << 600;
}

void TestQCNetworkRetryBudgetOffline::decreasingBackoff()
{
    QFETCH(double, multiplier);
    QFETCH(int, maximum);
    auto policy = TestSupport::makeRetryPolicyOrFail(10,
                                                     1000ms,
                                                     multiplier,
                                                     std::chrono::milliseconds(maximum));
    for (const double jitter : {0.0, 1.0}) {
        Internal::setRetryJitterFractionForTest(jitter);
        qint64 value = 1000;
        for (int attempt = 0; attempt < 5; ++attempt) {
            const qint64 capped = qMin(value, qint64(maximum));
            QCOMPARE(policy.delayForAttempt(attempt).count(), jitter == 0.0 ? capped / 2 : capped);
            value = qint64(value * multiplier);
        }
        QCOMPARE(policy.delayForAttempt(1, 2000ms).count(), maximum);
    }
}

void TestQCNetworkRetryBudgetOffline::boundedBackoffCalculation_data()
{
    QTest::addColumn<qint64>("initialMs");
    QTest::addColumn<double>("multiplier");
    QTest::addColumn<qint64>("maximumMs");
    QTest::newRow("decreasing") << qint64(4096) << 0.5 << qint64(8000);
    QTest::newRow("zero-multiplier") << qint64(1000) << 0.0 << qint64(2000);
    QTest::newRow("fixed") << qint64(3000) << 1.0 << qint64(6000);
    QTest::newRow("next-representable-above-one")
        << qint64(1000) << std::nextafter(1.0, 2.0) << qint64(30000);
    QTest::newRow("slow-growth-without-saturation") << qint64(1000) << 1.000000001 << qint64(30000);
    QTest::newRow("saturating") << qint64(1000) << 2.0 << qint64(30000);
    QTest::newRow("huge-multiplier")
        << qint64(1) << std::numeric_limits<double>::max() << qint64(30000);
    const qint64 maximum = std::chrono::milliseconds::max().count();
    QTest::newRow("maximum-representation") << maximum << 1.0 << maximum;
    QTest::newRow("saturating-at-representation-limit") << qint64(1) << 2.0 << maximum;
}

void TestQCNetworkRetryBudgetOffline::boundedBackoffCalculation()
{
    QFETCH(qint64, initialMs);
    QFETCH(double, multiplier);
    QFETCH(qint64, maximumMs);
    const auto policy = TestSupport::makeRetryPolicyOrFail(10,
                                                           std::chrono::milliseconds(initialMs),
                                                           multiplier,
                                                           std::chrono::milliseconds(maximumMs));
    for (const double jitter : {0.0, 1.0}) {
        Internal::setRetryJitterFractionForTest(jitter);
        const auto expectedDelay = [maximumMs, jitter](long double value) {
            const qint64 base = !std::isfinite(value) || value >= maximumMs
                                    ? maximumMs
                                    : static_cast<qint64>(value);
            return jitter == 0.0 ? base / 2 : base;
        };
        long double reference = initialMs;
        for (int attempt = 0; attempt < 7; ++attempt) {
            QCOMPARE(policy.delayForAttempt(attempt).count(), expectedDelay(reference));
            reference *= multiplier;
        }

        for (const int attempt : {1023, 1048575, std::numeric_limits<int>::max()}) {
            QElapsedTimer timer;
            timer.start();
            const qint64 delay = policy.delayForAttempt(attempt).count();
            QVERIFY2(timer.elapsed() < 5000, "退避计算超过宽松的 5s watchdog");
            const int steps = Internal::retryBackoffCalculationStepsForTest();
            const int bound = std::ilogb(static_cast<double>(attempt)) + 1;
            QVERIFY2(steps <= bound, "退避计算步骤数超过 attempt 的二进制位数");
            if (jitter == 1.0 && multiplier == std::nextafter(1.0, 2.0)) {
                QVERIFY(steps > 0);
                qInfo() << "backoff attempt=" << attempt << "steps=" << steps
                        << "logarithmicBound=" << bound;
            }
            QVERIFY(delay >= 0);
            QVERIFY(delay <= maximumMs);

            const long double value = static_cast<long double>(initialMs)
                                      * std::pow(static_cast<long double>(multiplier), attempt);
            QVERIFY2(qAbs(delay - expectedDelay(value)) <= 1, "大次数退避偏离参考值超过 1ms");
        }
    }
}

void TestQCNetworkRetryBudgetOffline::budgetUpdatesAreTransactional()
{
    QCNetworkRetryPolicy policy;
    QVERIFY(!policy.maxCumulativeDelay());
    QVERIFY(!policy.maxElapsedTime());
    QCOMPARE(policy.setMaxCumulativeDelay(10ms), QCNetworkRetryPolicy::UpdateResult::Applied);
    QCOMPARE(policy.setMaxElapsedTime(20ms), QCNetworkRetryPolicy::UpdateResult::Applied);
    QCNetworkRetryPolicy copy = policy;
    QCOMPARE(copy.setMaxCumulativeDelay(-1ms), QCNetworkRetryPolicy::UpdateResult::InvalidArgument);
    QCOMPARE(copy.setMaxElapsedTime(-1ms), QCNetworkRetryPolicy::UpdateResult::InvalidArgument);
    QCOMPARE(copy.maxCumulativeDelay().value(), 10ms);
    QCOMPARE(copy.maxElapsedTime().value(), 20ms);
    QCOMPARE(copy.setMaxCumulativeDelay(0ms), QCNetworkRetryPolicy::UpdateResult::Applied);
    QCOMPARE(copy.setMaxElapsedTime(std::nullopt), QCNetworkRetryPolicy::UpdateResult::Applied);
    QCOMPARE(copy.maxCumulativeDelay().value(), 0ms);
    QVERIFY(!copy.maxElapsedTime());
    QCOMPARE(policy.maxCumulativeDelay().value(), 10ms);
    QCOMPARE(policy.maxElapsedTime().value(), 20ms);
}

void TestQCNetworkRetryBudgetOffline::cumulativeBudget_data()
{
    QTest::addColumn<int>("budgetMs");
    QTest::addColumn<int>("expectedRetries");
    QTest::newRow("unlimited") << -1 << 2;
    QTest::newRow("zero") << 0 << 0;
    QTest::newRow("below-first-wait") << 4 << 0;
    QTest::newRow("exact-first-wait") << 5 << 1;
    QTest::newRow("below-second-wait") << 9 << 1;
    QTest::newRow("exact-second-wait") << 10 << 2;
}

void TestQCNetworkRetryBudgetOffline::cumulativeBudget()
{
    QFETCH(int, budgetMs);
    QFETCH(int, expectedRetries);
    const QUrl url(QStringLiteral("http://example.com/retry/cumulative-budget"));
    m_mock.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("failure-body"), 503);
    auto policy = TestSupport::makeRetryPolicyOrFail(2, 10ms, 1.0, 10ms);
    if (budgetMs >= 0) {
        QCOMPARE(policy.setMaxCumulativeDelay(std::chrono::milliseconds(budgetMs)),
                 QCNetworkRetryPolicy::UpdateResult::Applied);
    }
    QCNetworkRequest request(url);
    request.setRetryPolicy(policy);
    auto *reply = m_manager.get(request);
    QSignalSpy retrySpy(reply, &QCNetworkReply::retryAttempt);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY(finishedSpy.wait(2000));
    QCOMPARE(finishedSpy.count(), 1);
    QCOMPARE(retrySpy.count(), expectedRetries);
    QCOMPARE(reply->retryAttemptCount(), expectedRetries);
    QCOMPARE(reply->cumulativeRetryDelay(), expectedRetries * 5ms);
    QCOMPARE(m_mock.capturedRequests().size(), expectedRetries + 1);
    QCOMPARE(reply->error(), NetworkError::HttpServiceUnavailable);
    QCOMPARE(reply->readAll().value(), QByteArrayLiteral("failure-body"));
    reply->deleteLater();
}

void TestQCNetworkRetryBudgetOffline::elapsedBudgetIncludesTransferTime()
{
    const QUrl url(QStringLiteral("http://example.com/retry/elapsed-budget"));
    m_mock.setGlobalDelay(30);
    m_mock.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("slow-failure"), 503);
    auto policy = TestSupport::makeRetryPolicyOrFail(2, 0ms);
    QCOMPARE(policy.setMaxElapsedTime(1ms), QCNetworkRetryPolicy::UpdateResult::Applied);
    QCNetworkRequest request(url);
    request.setRetryPolicy(policy);
    auto *reply = m_manager.get(request);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY(finishedSpy.wait(2000));
    QCOMPARE(reply->retryAttemptCount(), 0);
    QCOMPARE(reply->cumulativeRetryDelay(), 0ms);
    QCOMPARE(m_mock.capturedRequests().size(), 1);
    QCOMPARE(reply->error(), NetworkError::HttpServiceUnavailable);
    QCOMPARE(reply->readAll().value(), QByteArrayLiteral("slow-failure"));
    reply->deleteLater();
}

void TestQCNetworkRetryBudgetOffline::retryAfterCannotExceedBudget_data()
{
    QTest::addColumn<bool>("cumulative");
    QTest::newRow("cumulative") << true;
    QTest::newRow("elapsed") << false;
}

void TestQCNetworkRetryBudgetOffline::retryAfterCannotExceedBudget()
{
    QFETCH(bool, cumulative);
    const QUrl url(QStringLiteral("http://example.com/retry/retry-after-budget"));
    m_mock.mockResponse(HttpMethod::Get,
                        url,
                        QByteArrayLiteral("limited"),
                        429,
                        {{QByteArrayLiteral("Retry-After"), QByteArrayLiteral("1")}});
    auto policy = TestSupport::makeRetryPolicyOrFail(2, 0ms, 1.0, 2s);
    QCOMPARE(cumulative ? policy.setMaxCumulativeDelay(500ms) : policy.setMaxElapsedTime(500ms),
             QCNetworkRetryPolicy::UpdateResult::Applied);
    QCNetworkRequest request(url);
    request.setRetryPolicy(policy);
    auto *reply = m_manager.get(request);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY(finishedSpy.wait(2000));
    QCOMPARE(reply->retryAttemptCount(), 0);
    QCOMPARE(reply->cumulativeRetryDelay(), 0ms);
    QCOMPARE(reply->finalResponseRetryAfter().value(), 1s);
    QCOMPARE(m_mock.capturedRequests().size(), 1);
    QCOMPARE(reply->error(), NetworkError::HttpTooManyRequests);
    QCOMPARE(reply->readAll().value(), QByteArrayLiteral("limited"));
    reply->deleteLater();
}

void TestQCNetworkRetryBudgetOffline::nonIdempotentRetryRequiresBothOptInAndKey_data()
{
    QTest::addColumn<bool>("allow");
    QTest::addColumn<QByteArray>("key");
    QTest::addColumn<int>("retries");
    QTest::newRow("key-without-opt-in") << false << QByteArrayLiteral("stable") << 0;
    QTest::newRow("opt-in-without-key") << true << QByteArray() << 0;
    QTest::newRow("opt-in-with-blank-key") << true << QByteArrayLiteral("   ") << 0;
    QTest::newRow("opt-in-with-key") << true << QByteArrayLiteral("stable") << 1;
}

void TestQCNetworkRetryBudgetOffline::nonIdempotentRetryRequiresBothOptInAndKey()
{
    QFETCH(bool, allow);
    QFETCH(QByteArray, key);
    QFETCH(int, retries);
    const QUrl url(QStringLiteral("http://example.com/retry/idempotency"));
    m_mock.enqueueResponse(HttpMethod::Post, url, QByteArrayLiteral("fail"), 500);
    m_mock.enqueueResponse(HttpMethod::Post, url, QByteArrayLiteral("ok"), 200);
    auto policy = TestSupport::makeRetryPolicyOrFail(1, 0ms);
    if (allow) {
        QCOMPARE(policy.setRetryMethodPolicy(
                     QCNetworkRetryMethodPolicy::AllowExplicitIdempotencyKey),
                 QCNetworkRetryPolicy::UpdateResult::Applied);
    }
    QCNetworkRequest request(url);
    request.setRawHeader(QByteArrayLiteral("Idempotency-Key"), key);
    request.setRetryPolicy(policy);
    auto *reply = m_manager.post(request, QByteArrayLiteral("payload"));
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY(finishedSpy.wait(2000));
    QCOMPARE(reply->retryAttemptCount(), retries);
    QCOMPARE(m_mock.capturedRequests().size(), retries + 1);
    QCOMPARE(reply->error(),
             retries ? NetworkError::NoError : NetworkError::HttpInternalServerError);
    reply->deleteLater();
}

void TestQCNetworkRetryBudgetOffline::retryAfterQuery_data()
{
    QTest::addColumn<QByteArray>("value");
    QTest::addColumn<qint64>("milliseconds");
    QTest::newRow("zero") << QByteArrayLiteral("0") << qint64(0);
    QTest::newRow("seconds") << QByteArrayLiteral("2") << qint64(2000);
    QTest::newRow("past-date") << QByteArrayLiteral("Thu, 01 Jan 1970 00:00:00 GMT") << qint64(0);
    QTest::newRow("negative") << QByteArrayLiteral("-1") << qint64(-1);
    QTest::newRow("missing") << QByteArray() << qint64(-1);
    QTest::newRow("invalid") << QByteArrayLiteral("invalid") << qint64(-1);
    QTest::newRow("above-native-maximum")
        << QByteArrayLiteral("9223372036854775807") << qint64(21600000);
}

void TestQCNetworkRetryBudgetOffline::retryAfterQuery()
{
    QFETCH(QByteArray, value);
    QFETCH(qint64, milliseconds);
    const QUrl url(QStringLiteral("http://example.com/query"));
    const auto headers = QByteArrayLiteral("HTTP/1.1 100 Continue\r\nRetry-After: "
                                           "99\r\n\r\nHTTP/1.1 503 Unavailable\r\nrEtRy-AfTeR: ")
                         + value + QByteArrayLiteral("\r\n\r\n");
    m_mock.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("fail"), 503, {}, headers);
    auto *reply = m_manager.get(QCNetworkRequest(url));
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait(2000));
    if (milliseconds < 0) {
        QVERIFY(!reply->finalResponseRetryAfter());
    } else {
        QCOMPARE(reply->finalResponseRetryAfter().value().count(), milliseconds);
    }
    QCOMPARE(reply->retryAttemptCount(), 0);
    reply->deleteLater();
}

QTEST_MAIN(TestQCNetworkRetryBudgetOffline)
#include "tst_QCNetworkRetryBudgetOffline.moc"
