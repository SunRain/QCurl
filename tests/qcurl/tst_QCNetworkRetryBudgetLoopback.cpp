#include "QCNetworkAccessManager.h"
#include "QCNetworkDownloadToDeviceJob.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkResumableDownloadJob.h"
#include "QCNetworkSchedulerPolicy.h"
#include "private/QCNetworkReplyFlowControl_p.h"
#include "private/QCNetworkRetryPolicy_p.h"
#include "qcnetwork_retry_policy_test_helper.h"
#include "qcurl_http_script_server.h"

#include <QBuffer>
#include <QElapsedTimer>
#include <QFile>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <array>
#include <curl/curl.h>
#include <functional>

using namespace QCurl;
using namespace std::chrono_literals;

class TestQCNetworkRetryBudgetLoopback final : public QObject
{
    Q_OBJECT

public:
    TestQCNetworkRetryBudgetLoopback() = default;

private Q_SLOTS:
    void init() { Internal::setRetryJitterFractionForTest(0.0); }
    void cleanup() { Internal::setRetryJitterFractionForTest(std::nullopt); }
    void rollbackFailureDoesNotSend();
    void rejectedBudgetPreservesFile();
    void cumulativeBudget_data();
    void cumulativeBudget();
    void elapsedIncludesTransferAndDoesNotRestart();
    void queueTimeIsExcluded();
    void acceptedRetryHidesPreviousResponse_data();
    void acceptedRetryHidesPreviousResponse();
    void bufferedRetryBackpressureObservation();
    void userPauseSurvivesRetry_data();
    void userPauseSurvivesRetry();
    void retryResumeHonorsReentrantControl_data();
    void retryResumeHonorsReentrantControl();
    void cancelAcceptedWaitingRetry();
    void rejectedBudgetPreservesOutputDevice();
    void destroyingReplyFromRetrySignalDoesNotSendAgain();

private:
    Q_DISABLE_COPY_MOVE(TestQCNetworkRetryBudgetLoopback)
};

void TestQCNetworkRetryBudgetLoopback::rollbackFailureDoesNotSend()
{
    const auto old     = qgetenv("QCURL_TEST_FORCE_DOWNLOAD_RESTORE_ERROR");
    const auto restore = qScopeGuard([old]() {
        if (old.isNull()) {
            qunsetenv("QCURL_TEST_FORCE_DOWNLOAD_RESTORE_ERROR");
        } else {
            qputenv("QCURL_TEST_FORCE_DOWNLOAD_RESTORE_ERROR", old);
        }
    });
    qputenv("QCURL_TEST_FORCE_DOWNLOAD_RESTORE_ERROR", "1");
    HttpScriptServer server({HttpScriptServer::response(503, QByteArrayLiteral("file-body"))});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    QCNetworkRequest request(server.url());
    request.setRetryPolicy(TestSupport::makeRetryPolicyOrFail(2, 10ms));
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QCNetworkResumableDownloadJob job(&manager, request, dir.filePath(QStringLiteral("download")));
    QSignalSpy done(&job, &QCNetworkTransferJob::finished);
    job.start();
    QVERIFY(done.wait(3000));
    QCOMPARE(job.reply()->error(), NetworkError::OutputDeviceError);
    QVERIFY(job.reply()->errorString().contains(QStringLiteral("restore failure")));
    QCOMPARE(job.reply()->retryAttemptCount(), 0);
    QCOMPARE(job.reply()->cumulativeRetryDelay(), 0ms);
    QTest::qWait(30);
    QCOMPARE(server.requests().size(), 1);
    job.reply()->deleteLater();
}

void TestQCNetworkRetryBudgetLoopback::rejectedBudgetPreservesFile()
{
    auto partial = HttpScriptServer::response(200, QByteArrayLiteral("file-body"));
    partial.headers.replace("Content-Length: 9", "Content-Length: 64");
    HttpScriptServer server({partial});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    auto policy = TestSupport::makeRetryPolicyOrFail(2, 10ms);
    QCOMPARE(policy.setMaxCumulativeDelay(0ms), QCNetworkRetryPolicy::UpdateResult::Applied);
    policy.setRetryableErrors({fromCurlCode(CURLE_PARTIAL_FILE)});
    QCNetworkRequest request(server.url());
    request.setRetryPolicy(policy);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("download"));
    QCNetworkResumableDownloadJob job(&manager, request, path);
    QSignalSpy done(&job, &QCNetworkTransferJob::finished);
    job.start();
    QVERIFY(done.wait(3000));
    QCOMPARE(job.reply()->error(), fromCurlCode(CURLE_PARTIAL_FILE));
    QCOMPARE(job.reply()->retryAttemptCount(), 0);
    QFile output(path);
    QVERIFY(output.open(QIODevice::ReadOnly));
    QCOMPARE(output.readAll(), QByteArrayLiteral("file-body"));
    QCOMPARE(server.requests().size(), 1);
    job.reply()->deleteLater();
}

void TestQCNetworkRetryBudgetLoopback::cumulativeBudget_data()
{
    QTest::addColumn<int>("budget");
    QTest::addColumn<int>("retries");
    QTest::newRow("unlimited") << -1 << 2;
    QTest::newRow("zero") << 0 << 0;
    QTest::newRow("before-first") << 4 << 0;
    QTest::newRow("exact-first") << 5 << 1;
    QTest::newRow("before-second") << 9 << 1;
    QTest::newRow("exact-second") << 10 << 2;
}

void TestQCNetworkRetryBudgetLoopback::cumulativeBudget()
{
    QFETCH(int, budget);
    QFETCH(int, retries);
    HttpScriptServer server({HttpScriptServer::response(503, QByteArrayLiteral("failure-body"))});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    auto policy = TestSupport::makeRetryPolicyOrFail(2, 10ms, 1.0, 10ms);
    if (budget >= 0) {
        QCOMPARE(policy.setMaxCumulativeDelay(std::chrono::milliseconds(budget)),
                 QCNetworkRetryPolicy::UpdateResult::Applied);
    }
    QCNetworkRequest request(server.url());
    request.setRetryPolicy(policy);
    auto *reply = manager.get(request);
    QCOMPARE(reply->retryAttemptCount(), 0);
    QCOMPARE(reply->cumulativeRetryDelay(), 0ms);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait(3000));
    QCOMPARE(server.requests().size(), retries + 1);
    QCOMPARE(reply->retryAttemptCount(), retries);
    QCOMPARE(reply->cumulativeRetryDelay(), retries * 5ms);
    QCOMPARE(reply->error(), NetworkError::HttpServiceUnavailable);
    QCOMPARE(reply->readAll().value(), QByteArrayLiteral("failure-body"));
    reply->deleteLater();
}

void TestQCNetworkRetryBudgetLoopback::elapsedIncludesTransferAndDoesNotRestart()
{
    auto response    = HttpScriptServer::response(503, QByteArrayLiteral("slow-failure"));
    response.delayMs = 80;
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    auto policy = TestSupport::makeRetryPolicyOrFail(4, 0ms);
    QCOMPARE(policy.setMaxElapsedTime(120ms), QCNetworkRetryPolicy::UpdateResult::Applied);
    QCNetworkRequest request(server.url());
    request.setRetryPolicy(policy);
    auto *reply = manager.get(request);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait(3000));
    QCOMPARE(server.requests().size(), 2);
    QCOMPARE(reply->retryAttemptCount(), 1);
    QVERIFY(reply->durationMs() >= 160);
    QCOMPARE(reply->readAll().value(), QByteArrayLiteral("slow-failure"));
    reply->deleteLater();
}

void TestQCNetworkRetryBudgetLoopback::queueTimeIsExcluded()
{
    auto hold    = HttpScriptServer::response(200, QByteArrayLiteral("hold"));
    hold.delayMs = 250;
    HttpScriptServer server({hold,
                             HttpScriptServer::response(503, QByteArrayLiteral("retry")),
                             HttpScriptServer::response(200, QByteArrayLiteral("ok"))});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    auto scheduler = manager.schedulerPolicy();
    scheduler.setMaxConcurrentRequests(1);
    QVERIFY(manager.setSchedulerPolicy(scheduler));
    auto *first = manager.get(QCNetworkRequest(server.url()));
    QTRY_COMPARE_WITH_TIMEOUT(server.requests().size(), 1, 1000);
    auto policy = TestSupport::makeRetryPolicyOrFail(1, 0ms);
    QCOMPARE(policy.setMaxElapsedTime(100ms), QCNetworkRetryPolicy::UpdateResult::Applied);
    QCNetworkRequest request(server.url());
    request.setRetryPolicy(policy);
    auto *second = manager.get(request);
    QSignalSpy done(second, &QCNetworkReply::finished);
    QVERIFY(done.wait(3000));
    QCOMPARE(server.requests().size(), 3);
    QCOMPARE(second->retryAttemptCount(), 1);
    QCOMPARE(second->error(), NetworkError::NoError);
    QCOMPARE(second->readAll().value(), QByteArrayLiteral("ok"));
    first->deleteLater();
    second->deleteLater();
}

void TestQCNetworkRetryBudgetLoopback::acceptedRetryHidesPreviousResponse_data()
{
    QTest::addColumn<bool>("consumeEarly");
    QTest::newRow("wait-hides-failure") << false;
    QTest::newRow("delivered-body-prevents-retry") << true;
}

void TestQCNetworkRetryBudgetLoopback::acceptedRetryHidesPreviousResponse()
{
    QFETCH(bool, consumeEarly);
    HttpScriptServer server(
        {HttpScriptServer::response(503, "failure"), HttpScriptServer::response(200, "success")});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    QCNetworkRequest request(server.url());
    request.setRetryPolicy(TestSupport::makeRetryPolicyOrFail(1, 200ms, 1.0, 200ms));
    auto *reply = manager.get(request);
    QByteArray received;
    bool waited      = false;
    int retrySignals = 0;
    QObject callbackContext;
    connect(reply, &QCNetworkReply::retryAttempt, &callbackContext, [&] {
        ++retrySignals;
        QCOMPARE(reply->bytesAvailable(), 0);
        QCOMPARE(reply->httpStatusCode(), 0);
        received += reply->readAll().value_or(QByteArray());
        QTimer::singleShot(25, &callbackContext, [&] {
            waited = true;
            QCOMPARE(reply->bytesAvailable(), 0);
            received += reply->readAll().value_or(QByteArray());
        });
    });
    if (consumeEarly) {
        connect(reply, &QCNetworkReply::readyRead, &callbackContext, [&] {
            received += reply->readAll().value_or(QByteArray());
        });
    }
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait(3000));
    QCOMPARE(done.size(), 1);
    received += reply->readAll().value_or(QByteArray());
    QCOMPARE(server.requests().size(), consumeEarly ? 1 : 2);
    QCOMPARE(retrySignals, consumeEarly ? 0 : 1);
    QCOMPARE(waited, !consumeEarly);
    QCOMPARE(received, consumeEarly ? QByteArray("failure") : QByteArray("success"));
    reply->deleteLater();
}

void TestQCNetworkRetryBudgetLoopback::bufferedRetryBackpressureObservation()
{
    constexpr qint64 limit = 1024;
    const QByteArray busy(limit, 'b');
    const QByteArray success(48 * 1024, 's');
    HttpScriptServer server(
        {HttpScriptServer::response(503, busy), HttpScriptServer::response(200, success)});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    QCNetworkRequest request(server.url());
    QCOMPARE(request.setBackpressureLimitBytes(limit), QCNetworkConfigUpdateResult::Applied);
    // 若 libcurl 等待最后一块解除暂停再完成 503，total timeout 也允许本次 GET 重试。
    request.setTimeout(1500ms);
    request.setRetryPolicy(TestSupport::makeRetryPolicyOrFail(1, 0ms));
    auto *reply = manager.get(request);
    QVERIFY(reply);

    struct Attempt
    {
        qint64 buffered      = 0;
        qint64 peak          = 0;
        qint64 firstCrossing = 0;
        int pauses           = 0;
        int resumes          = 0;
        bool activeObserved  = false;
        bool pauseFailed     = false;
    };
    std::array<Attempt, 2> attempts{};
    QElapsedTimer clock;
    clock.start();
    static thread_local std::function<CURLcode(CURL *, int)> observePause;
    observePause = [&](CURL *easy, int mask) {
        const int index    = reply->retryAttemptCount();
        const auto started = clock.elapsed();
        // 观测钩子必须调用真实 libcurl，不注入暂停或传输错误。
        const auto result = curl_easy_pause(easy, mask);
        qInfo() << "D-018 attempt" << index << "curl_easy_pause start-ms" << started << "end-ms"
                << clock.elapsed() << "mask" << mask << "result" << int(result);
        auto &attempt = attempts.at(index);
        attempt.pauseFailed |= result != CURLE_OK;
        if (result == CURLE_OK && mask == CURLPAUSE_RECV) {
            ++attempt.pauses;
        } else if (result == CURLE_OK && mask == CURLPAUSE_CONT) {
            ++attempt.resumes;
        }
        return result;
    };
    Internal::setReplyPauseTestHook([](CURL *easy, int mask) { return observePause(easy, mask); });
    const auto reset = qScopeGuard([] {
        Internal::setReplyPauseTestHook(nullptr);
        observePause = {};
    });

    bool draining = false;
    QByteArray received;
    QObject context;
    const auto drain = [&] {
        const auto bytes = reply->readAll().value_or(QByteArray{});
        received += bytes;
        attempts[1].buffered = reply->bytesAvailable();
        qInfo() << "D-018 attempt 1 drain at-ms" << clock.elapsed() << "bytes" << bytes.size()
                << "remaining" << attempts[1].buffered;
    };
    connect(reply, &QCNetworkReply::readyRead, &context, [&] {
        const int index      = reply->retryAttemptCount();
        auto &attempt        = attempts.at(index);
        const auto available = reply->bytesAvailable();
        // 本夹具只有原生网络路径；每次追加后同步 readyRead，读取只发生在 drain 中。
        const auto chunk = available - attempt.buffered;
        attempt.buffered = available;
        attempt.peak     = qMax(attempt.peak, available);
        if (attempt.firstCrossing == 0 && available >= limit) {
            attempt.firstCrossing = available;
        }
        qInfo() << "D-018 attempt" << index << "write at-ms" << clock.elapsed() << "chunk" << chunk
                << "available" << available << "peak" << attempt.peak;
        if (draining) {
            drain();
        }
    });
    connect(reply, &QCNetworkReply::backpressureStateChanged, &context, [&](bool active) {
        const int index = reply->retryAttemptCount();
        attempts.at(index).activeObserved |= active;
        qInfo() << "D-018 attempt" << index << "backpressure at-ms" << clock.elapsed() << "active"
                << active << "available" << reply->bytesAvailable();
    });
    connect(reply, &QCNetworkReply::retryAttempt, &context, [&](int index, NetworkError error) {
        qInfo() << "D-018 accepted retry" << index << "at-ms" << clock.elapsed() << "error"
                << int(error) << "discarded unread bytes" << attempts[0].buffered;
        QCOMPARE(received.size(), 0);
        QCOMPARE(reply->bytesAvailable(), 0);
        QCOMPARE(reply->httpStatusCode(), 0);
        QVERIFY(error == NetworkError::HttpServiceUnavailable
                || error == NetworkError::ConnectionTimeout);
    });

    QSignalSpy retries(reply, &QCNetworkReply::retryAttempt);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QTRY_VERIFY_WITH_TIMEOUT(attempts[1].firstCrossing > 0 || reply->isFinished(), 5000);
    QCOMPARE(retries.size(), 1);
    QCOMPARE(reply->retryAttemptCount(), 1);
    QCOMPARE(server.requests().size(), 2);
    QCOMPARE(attempts[0].peak, busy.size());
    QVERIFY2(attempts[0].activeObserved, "D-018 requires active first-attempt backpressure");
    QVERIFY2(attempts[0].pauses > 0, "D-018 requires a successful first-attempt native pause");
    QVERIFY(attempts[1].firstCrossing > 0);
    QVERIFY(attempts[1].firstCrossing < success.size());
    QCOMPARE(received.size(), 0);

    // 给已发送的后续正文一个无人读取的窗口；允许触线的整个 callback 块。
    QTest::qWait(75);
    const auto unreadPeak  = attempts[1].peak;
    const int unreadPauses = attempts[1].pauses;
    qInfo() << "D-018 attempt 1 unread-window-end at-ms" << clock.elapsed() << "peak" << unreadPeak
            << "threshold-buffer" << attempts[1].firstCrossing << "native-recv-pauses"
            << unreadPauses << "finished" << reply->isFinished();
    draining = true;
    drain();
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 3000);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->httpStatusCode(), 200);
    QCOMPARE(received, success);
    QCOMPARE(reply->bytesAvailable(), 0);
    QCOMPARE(server.requests().size(), 2);
    QTest::qWait(30);
    QCOMPARE(done.size(), 1);
    QVERIFY(!attempts[1].pauseFailed);
    QCOMPARE(unreadPeak, attempts[1].firstCrossing);
    QVERIFY2(unreadPauses > 0, "Expected a native receive pause on the retry");
    QVERIFY2(attempts[1].resumes > 0, "Expected a native resume after draining the retry");
    reply->deleteLater();
}

namespace {

// Observe real libcurl operations, including synchronous callbacks from resume.
class NativePauseObservation final
{
public:
    NativePauseObservation()
    {
        current = this;
        Internal::setReplyPauseTestHook([](CURL *easy, int mask) {
            auto *observation = current;
            ++observation->calls;
            const auto result = curl_easy_pause(easy, mask);
            observation->failed |= result != CURLE_OK;
            if (mask == CURLPAUSE_CONT && result == CURLE_OK) {
                ++observation->resumes;
            }
            return result;
        });
    }
    ~NativePauseObservation()
    {
        Internal::setReplyPauseTestHook(nullptr);
        current = nullptr;
    }
    int calls   = 0;
    int resumes = 0;
    bool failed = false;

private:
    Q_DISABLE_COPY_MOVE(NativePauseObservation)
    static inline thread_local NativePauseObservation *current = nullptr;
};

} // namespace

void TestQCNetworkRetryBudgetLoopback::userPauseSurvivesRetry_data()
{
    QTest::addColumn<int>("mode");     // -1 is the unpaused control.
    QTest::addColumn<int>("bodyKind"); // 0: GET, 1: seekable device PUT, 2: inline PUT.
    QTest::addColumn<bool>("resumeWhileWaiting");
    QTest::newRow("no-pause") << -1 << 0 << false;
    QTest::newRow("recv-get") << int(PauseMode::Recv) << 0 << false;
    QTest::newRow("send-get-does-not-pause-recv") << int(PauseMode::Send) << 0 << false;
    for (const auto mode : {PauseMode::Recv, PauseMode::Send, PauseMode::All}) {
        const QByteArray name = mode == PauseMode::Recv   ? "recv"
                                : mode == PauseMode::Send ? "send"
                                                          : "all";
        QTest::newRow((name + "-device").constData()) << int(mode) << 1 << false;
        QTest::newRow((name + "-inline").constData()) << int(mode) << 2 << false;
        QTest::newRow((name + "-resume-in-wait").constData()) << int(mode) << 1 << true;
    }
}

void TestQCNetworkRetryBudgetLoopback::userPauseSurvivesRetry()
{
    QFETCH(int, mode);
    QFETCH(int, bodyKind);
    QFETCH(bool, resumeWhileWaiting);
    Internal::setRetryJitterFractionForTest(1.0); // Equal-jitter upper bound: exactly 200 ms.
    const QByteArray success(4096, 's');
    const QByteArray upload(8192, 'u');
    HttpScriptServer server({HttpScriptServer::response(503, QByteArray(1024, 'b')),
                             HttpScriptServer::response(200, success)});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    QCNetworkRequest request(server.url());
    request.setTimeout(1500ms);
    auto policy = TestSupport::makeRetryPolicyOrFail(1, 200ms, 1.0, 200ms);
    QCOMPARE(policy.setRetryMethodPolicy(QCNetworkRetryMethodPolicy::AllowExplicitIdempotencyKey),
             QCNetworkRetryPolicy::UpdateResult::Applied);
    request.setRetryPolicy(policy);
    request.setRawHeader("Idempotency-Key", "pause-retry");
    request.setRawHeader("Expect", "");
    QBuffer source;
    source.setData(upload);
    QVERIFY(source.open(QIODevice::ReadOnly));
    auto *reply = bodyKind == 0   ? manager.get(request)
                  : bodyKind == 1 ? manager.put(request, &source, upload.size())
                                  : manager.put(request, upload);
    NativePauseObservation native;
    QObject context;
    bool pausedFirst     = false;
    bool resumedWaiting  = false;
    bool sawPausedRetry  = false;
    bool sawRunningRetry = false;
    connect(reply, &QCNetworkReply::readyRead, &context, [&] {
        if (mode >= 0 && reply->retryAttemptCount() == 0 && !pausedFirst) {
            pausedFirst = true;
            reply->pauseTransport(static_cast<PauseMode>(mode));
            QCOMPARE(reply->state(), ReplyState::Paused);
        }
    });
    connect(reply, &QCNetworkReply::stateChanged, &context, [&](ReplyState state) {
        if (reply->retryAttemptCount() == 1) {
            sawPausedRetry |= state == ReplyState::Paused;
            sawRunningRetry |= state == ReplyState::Running;
        }
    });
    connect(reply, &QCNetworkReply::retryAttempt, &context, [&] {
        QCOMPARE(reply->bytesAvailable(), 0);
        if (resumeWhileWaiting) {
            QTimer::singleShot(25, &context, [&] {
                QCOMPARE(reply->state(), ReplyState::Paused);
                const int calls = native.calls;
                reply->resumeTransport();
                QCOMPARE(native.calls, calls); // No native resume on the detached attempt.
                QCOMPARE(reply->state(), ReplyState::Running);
                QCOMPARE(server.connectionCount(), 1);
                resumedWaiting = true;
            });
        }
    });
    QSignalSpy retries(reply, &QCNetworkReply::retryAttempt);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QTRY_COMPARE_WITH_TIMEOUT(server.connectionCount(), 2, 5000);
    const bool blocksUpload  = bodyKind != 0 && mode >= 0 && mode != int(PauseMode::Recv);
    const bool blocksReceive = mode == int(PauseMode::Recv) || mode == int(PauseMode::All);
    if (resumeWhileWaiting || mode < 0) {
        QVERIFY(sawRunningRetry);
        QVERIFY(!sawPausedRetry);
    }
    if (!resumeWhileWaiting && (blocksUpload || blocksReceive)) {
        // The server has a real connection; allow native callbacks to reach the pause boundary.
        QTest::qWait(75);
        QCOMPARE(reply->state(), ReplyState::Paused);
        QVERIFY(sawPausedRetry);
        QCOMPARE(done.size(), 0);
        QCOMPARE(reply->bytesAvailable(), 0);
        QCOMPARE(server.requests().size(), blocksUpload ? 1 : 2);
        if (bodyKind == 1) {
            QCOMPARE(source.pos(), blocksUpload ? 0 : upload.size());
        }
        const int resumes = native.resumes;
        reply->resumeTransport(); // Exactly one public resume must release this attempt.
        QVERIFY(native.resumes > resumes);
    }
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 3000);
    QCOMPARE(retries.size(), 1);
    QCOMPARE(reply->cumulativeRetryDelay(), 200ms);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->httpStatusCode(), 200);
    QCOMPARE(reply->readAll().value(), success);
    QCOMPARE(server.requests().size(), 2);
    QCOMPARE(resumedWaiting, resumeWhileWaiting);
    QVERIFY(!native.failed);
    if (bodyKind != 0) {
        for (const auto &wire : server.requests()) {
            QCOMPARE(wire.mid(wire.indexOf("\r\n\r\n") + 4), upload);
        }
    }
    QTest::qWait(30);
    QCOMPARE(done.size(), 1);
    reply->deleteLater();
}

void TestQCNetworkRetryBudgetLoopback::retryResumeHonorsReentrantControl_data()
{
    QTest::addColumn<bool>("cancelDuringResume");
    QTest::newRow("pause-again") << false;
    QTest::newRow("cancel") << true;
}

void TestQCNetworkRetryBudgetLoopback::retryResumeHonorsReentrantControl()
{
    QFETCH(bool, cancelDuringResume);
    const QByteArray success(64 * 1024, 's'); // Multiple native write callbacks.
    HttpScriptServer server({HttpScriptServer::response(503, QByteArray(1024, 'b')),
                             HttpScriptServer::response(200, success)});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    QCNetworkRequest request(server.url());
    request.setTimeout(1500ms);
    request.setRetryPolicy(TestSupport::makeRetryPolicyOrFail(1, 0ms));
    auto *reply = manager.get(request);
    NativePauseObservation native;
    QObject context;
    bool insideResume         = false;
    bool reentered            = false;
    int bodyAfterTerminal     = 0;
    int progressAfterTerminal = 0;
    QByteArray received;
    connect(reply, &QCNetworkReply::readyRead, &context, [&] {
        if (reply->isFinished()) {
            ++bodyAfterTerminal;
        }
        if (reply->retryAttemptCount() == 0) {
            reply->pauseTransport(PauseMode::Recv);
            return;
        }
        received += reply->readAll().value_or(QByteArray{});
        if (!reentered) {
            QVERIFY2(insideResume, "The control must reenter from the real native resume callback");
            reentered = true;
            if (cancelDuringResume) {
                reply->cancel();
            } else {
                reply->pauseTransport(PauseMode::Recv);
            }
        }
    });
    const auto progress = [&] {
        if (reply->isFinished()) {
            ++progressAfterTerminal;
        }
    };
    connect(reply, &QCNetworkReply::downloadProgress, &context, progress);
    connect(reply, &QCNetworkReply::uploadProgress, &context, progress);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QTRY_COMPARE_WITH_TIMEOUT(server.requests().size(), 2, 5000);
    QTest::qWait(75);
    QCOMPARE(reply->state(), ReplyState::Paused);
    QCOMPARE(reply->bytesAvailable(), 0);
    insideResume = true;
    reply->resumeTransport();
    insideResume = false;
    QVERIFY(reentered);
    if (cancelDuringResume) {
        QCOMPARE(reply->state(), ReplyState::Cancelled);
        QCOMPARE(reply->error(), NetworkError::OperationCancelled);
    } else {
        QCOMPARE(reply->state(), ReplyState::Paused);
        QVERIFY(!received.isEmpty());
        QVERIFY(received.size() < success.size());
        const auto size = received.size();
        QTest::qWait(75);
        QCOMPARE(received.size(), size);
        QCOMPARE(done.size(), 0);
        reply->resumeTransport();
    }
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 3000);
    QTest::qWait(30);
    QCOMPARE(done.size(), 1);
    QCOMPARE(bodyAfterTerminal, 0);
    QCOMPARE(progressAfterTerminal, 0);
    QVERIFY(!native.failed);
    if (!cancelDuringResume) {
        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(received, success);
    }
    reply->deleteLater();
}

void TestQCNetworkRetryBudgetLoopback::cancelAcceptedWaitingRetry()
{
    HttpScriptServer server({HttpScriptServer::response(503, QByteArrayLiteral("fail"))});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    auto policy = TestSupport::makeRetryPolicyOrFail(2, 200ms, 1.0, 200ms);
    QCNetworkRequest request(server.url());
    request.setRetryPolicy(policy);
    auto *reply = manager.get(request);
    connect(reply, &QCNetworkReply::retryAttempt, reply, [reply]() {
        QTimer::singleShot(0, reply, [reply]() { reply->cancel(); });
    });
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait(3000));
    QCOMPARE(reply->state(), ReplyState::Cancelled);
    QCOMPARE(reply->retryAttemptCount(), 1);
    QCOMPARE(reply->cumulativeRetryDelay(), 100ms);
    QTest::qWait(150);
    QCOMPARE(server.requests().size(), 1);
    reply->deleteLater();
}

void TestQCNetworkRetryBudgetLoopback::rejectedBudgetPreservesOutputDevice()
{
    HttpScriptServer server({HttpScriptServer::response(503, QByteArrayLiteral("body"))});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    auto policy = TestSupport::makeRetryPolicyOrFail(2, 10ms);
    QCOMPARE(policy.setMaxCumulativeDelay(0ms), QCNetworkRetryPolicy::UpdateResult::Applied);
    QCNetworkRequest request(server.url());
    request.setRetryPolicy(policy);
    QBuffer output;
    QVERIFY(output.open(QIODevice::ReadWrite));
    output.write("prefix-");
    QCNetworkDownloadToDeviceJob job(&manager, request, &output);
    QSignalSpy done(&job, &QCNetworkTransferJob::finished);
    job.start();
    QVERIFY(done.wait(3000));
    QCOMPARE(server.requests().size(), 1);
    QCOMPARE(output.data(), QByteArrayLiteral("prefix-body"));
    QCOMPARE(job.reply()->retryAttemptCount(), 0);
    QCOMPARE(job.reply()->cumulativeRetryDelay(), 0ms);
    QCOMPARE(job.reply()->error(), NetworkError::HttpServiceUnavailable);
    job.reply()->deleteLater();
}

void TestQCNetworkRetryBudgetLoopback::destroyingReplyFromRetrySignalDoesNotSendAgain()
{
    HttpScriptServer server({HttpScriptServer::response(503, QByteArrayLiteral("fail"))});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    QCNetworkRequest request(server.url());
    request.setRetryPolicy(TestSupport::makeRetryPolicyOrFail(2, 10ms));
    QPointer<QCNetworkReply> reply = manager.get(request);
    connect(reply, &QCNetworkReply::retryAttempt, &manager, [reply]() { delete reply.data(); });
    QTRY_VERIFY_WITH_TIMEOUT(!reply, 3000);
    QTest::qWait(30);
    QCOMPARE(server.requests().size(), 1);
}

QTEST_GUILESS_MAIN(TestQCNetworkRetryBudgetLoopback)
#include "tst_QCNetworkRetryBudgetLoopback.moc"
