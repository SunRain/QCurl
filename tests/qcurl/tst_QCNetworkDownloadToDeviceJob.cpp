/**
 * @file
 * @brief 验证设备下载的显式启动、交付边界和创建收尾。
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkDownloadToDeviceJob.h"
#include "QCNetworkError.h"
#include "QCNetworkMiddleware.h"
#include "QCNetworkMockHandler.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkRequestPriority.h"
#include "QCNetworkTimeoutConfig.h"
#include "middleware_lifetime_test_support.h"
#include "qcnetwork_mock_test_support.h"
#include "qcurl_http_script_server.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QEventLoop>
#include <QMetaType>
#include <QSignalBlocker>
#include <QSignalSpy>
#include <QThread>
#include <QTimer>
#include <QtTest/QtTest>

#include <curl/curl.h>
#include <optional>
#include <zlib.h>

using namespace QCurl;

namespace {

class CountingMiddleware final : public QCNetworkMiddleware
{
public:
    void onRequestPreSend(QCNetworkRequest &request) override
    {
        Q_UNUSED(request);
        ++requestPreSendCount;
    }

    void onReplyCreated(QCNetworkReply *reply) override
    {
        Q_UNUSED(reply);
        ++replyCreatedCount;
    }

    void onResponseReceived(QCNetworkReply *reply) override
    {
        Q_UNUSED(reply);
        ++responseReceivedCount;
    }

    int requestPreSendCount   = 0;
    int replyCreatedCount     = 0;
    int responseReceivedCount = 0;
};

class FinishReplyOnCreatedMiddleware final : public QCNetworkMiddleware
{
public:
    void onReplyCreated(QCNetworkReply *reply) override
    {
        ++replyCreatedCount;
        reply->abortWithError(NetworkError::OperationCancelled,
                              QStringLiteral("middleware already finished reply"));
    }

    int replyCreatedCount = 0;
};

class DownloadMiddleware final : public QCNetworkMiddleware
{
public:
    void onReplyCreated(QCNetworkReply *reply) override
    {
        ++calls;
        if (bufferUntilFinished) {
            // 故意只保留 finished 消费尾部，和传输期间写入作对照。
            QObject::disconnect(reply, &QCNetworkReply::readyRead, nullptr, nullptr);
        }
        if (!startEarly) {
            return;
        }
        if (waitForReply) {
            QSignalSpy finished(reply, &QCNetworkReply::finished);
            reply->execute();
            QVERIFY(reply->isFinished() || finished.wait(1000));
        } else {
            reply->execute();
        }
    }

    void onResponseReceived(QCNetworkReply *reply) override
    {
        if (reply->error() == NetworkError::NoError) {
            static_cast<void>(reply->readAll());
        }
    }

    bool startEarly          = true;
    bool bufferUntilFinished = false;
    bool waitForReply        = false;
    int calls                = 0;
};

constexpr int kUnreadBodyLimit = 1024 * 1024;

QByteArray gzipBody(const QByteArray &body)
{
    z_stream stream{};
    if (deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED, MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY)
        != Z_OK) {
        return {};
    }
    QByteArray encoded(qsizetype(deflateBound(&stream, uLong(body.size()))), Qt::Uninitialized);
    stream.next_in          = reinterpret_cast<Bytef *>(const_cast<char *>(body.constData()));
    stream.avail_in         = uInt(body.size());
    stream.next_out         = reinterpret_cast<Bytef *>(encoded.data());
    stream.avail_out        = uInt(encoded.size());
    const int result        = deflate(&stream, Z_FINISH);
    const auto encodedSize  = qsizetype(stream.total_out);
    const int cleanupResult = deflateEnd(&stream);
    if (result != Z_STREAM_END || cleanupResult != Z_OK) {
        return {};
    }
    encoded.resize(encodedSize);
    return encoded;
}

HttpScriptServer::Response rejectedResponse(int status, const QByteArray &body, int framing)
{
    const QByteArray fields = QByteArrayLiteral("Location: /target\r\n");
    if (framing == 2) {
        return HttpScriptServer::response(status,
                                          gzipBody(body),
                                          fields + QByteArrayLiteral("Content-Encoding: gzip\r\n"));
    }
    if (framing == 1) {
        QByteArray chunks;
        constexpr qsizetype kChunkSize = 16384;
        for (qsizetype offset = 0; offset < body.size(); offset += kChunkSize) {
            const auto chunk = body.mid(offset, kChunkSize);
            chunks += QByteArray::number(chunk.size(), 16) + "\r\n" + chunk + "\r\n";
        }
        chunks += "0\r\n\r\n";
        return {"HTTP/1.1 " + QByteArray::number(status) + " Test\r\nTransfer-Encoding: chunked\r\n"
                    + fields + "Connection: close\r\n\r\n",
                chunks};
    }
    return HttpScriptServer::response(status, body, fields);
}

void verifyRetainedResponse(QCNetworkReply *reply, const QByteArray &body, int status)
{
    QVERIFY(reply);
    const bool overflow      = body.size() > kUnreadBodyLimit;
    const auto httpError     = status == 404 ? NetworkError::HttpNotFound
                                             : NetworkError::HttpServiceUnavailable;
    const auto expectedError = status >= 400 ? httpError
                               : overflow    ? NetworkError::BodyTooLarge
                                             : NetworkError::NoError;
    QCOMPARE(reply->httpStatusCode(), status);
    QCOMPARE(reply->error(), expectedError);
    QCOMPARE(reply->diagnosticCurlCode(),
             std::optional<int>(overflow ? CURLE_WRITE_ERROR : CURLE_OK));
    const auto retained = reply->bytesAvailable();
    QVERIFY(retained <= kUnreadBodyLimit);
    if (overflow) {
        QVERIFY(retained > 0);
    } else {
        QCOMPARE(retained, body.size());
    }
    QCOMPARE(reply->readAll().value_or(QByteArray()), body.first(retained));
}

class LimitedWriteBuffer final : public QBuffer
{
    Q_OBJECT

public:
    explicit LimitedWriteBuffer(qint64 writeLimit)
        : m_writeLimit(writeLimit)
    {}

    const QCNetworkDownloadToDeviceJob *job = nullptr;
    int writes                              = 0;
    bool wroteAfterFinish                   = false;

protected:
    qint64 writeData(const char *data, qint64 size) override
    {
        ++writes;
        wroteAfterFinish = job && job->reply() && job->reply()->isFinished();
        if (m_writeLimit <= 0) {
            setErrorString(QStringLiteral("device refused buffered body"));
            return m_writeLimit;
        }
        return QBuffer::writeData(data, qMin(size, m_writeLimit));
    }

private:
    Q_DISABLE_COPY_MOVE(LimitedWriteBuffer)

    qint64 m_writeLimit;
};

QUrl testUrl(const QString &path)
{
    return QUrl(QStringLiteral("http://download-job.test/%1").arg(path));
}

void processQueuedEvents()
{
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

void verifyNoSideEffects(const QCNetworkMockHandler &mock,
                         const CountingMiddleware &middleware,
                         const QSignalSpy &queuedSpy,
                         const QSignalSpy &startedSpy)
{
    QCOMPARE(mock.capturedRequests().size(), 0);
    QCOMPARE(middleware.requestPreSendCount, 0);
    QCOMPARE(middleware.replyCreatedCount, 0);
    QCOMPARE(middleware.responseReceivedCount, 0);
    QCOMPARE(queuedSpy.count(), 0);
    QCOMPARE(startedSpy.count(), 0);
}

void configureOneShotMock(QCNetworkMockHandler &mock, const QUrl &url, const QByteArray &body)
{
    mock.clear();
    mock.setCaptureEnabled(true);
    mock.setCaptureBodyPreviewLimit(128);
    mock.mockResponse(HttpMethod::Get, url, body, 200);
}

struct SideEffectHarness
{
    CountingMiddleware middleware;
    QCNetworkMockHandler mock;
    QCNetworkAccessManager manager;
    QSignalSpy queuedSpy;
    QSignalSpy startedSpy;

    SideEffectHarness()
        : queuedSpy(&manager, &QCNetworkAccessManager::schedulerRequestQueued)
        , startedSpy(&manager, &QCNetworkAccessManager::schedulerRequestStarted)
    {
        manager.addMiddleware(&middleware);
        QCurl::TestSupport::setMockHandler(manager, &mock);
    }

    void verifyNoSideEffectsSeen() const
    {
        verifyNoSideEffects(mock, middleware, queuedSpy, startedSpy);
    }
};

} // namespace

class tst_QCNetworkDownloadToDeviceJob : public QObject
{
    Q_OBJECT

public:
    tst_QCNetworkDownloadToDeviceJob() = default;

private:
    Q_DISABLE_COPY_MOVE(tst_QCNetworkDownloadToDeviceJob)

private Q_SLOTS:
    void initTestCase();

    void constructorDoesNotStartRequest();
    void startQueuesDoStartAndStartsOnlyOnce();
    void nullDeviceFailsBeforeReplyCreation();
    void notWritableDeviceFailsBeforeReplyCreation();
    void crossThreadDeviceFailsBeforeReplyCreation();
    void crossThreadNotWritableDeviceReportsThreadErrorBeforeWritableProbe();
    void managerThreadMismatchFailsBeforeReplyCreation();
    void noEventDispatcherFailsSynchronously();
    void schedulerDoesNotQueueInvalidInput();
    void middlewareCannotBypassScheduler();
    void mockFastPathDoesNotOverrideInvalidInput();
    void bufferedReplyCompletion_data();
    void bufferedReplyCompletion();
    void redirectResponseRejected_data();
    void redirectResponseRejected();
    void explicitRedirectStillWritesFinalBody();
    void redirectTransportErrorTakesPrecedence();
    void rejectedBodyIsBounded_data();
    void rejectedBodyIsBounded();
    void rejectedBodyControls_data();
    void rejectedBodyControls();
    void alreadyFinishedReplyFromMiddlewareStillFinishesJobOnce();
    void destroyedReplyBeforeJobFinishedFailsJobOnce();
    void destroyedReplyAfterJobFinishedDoesNotEmitSecondTerminalSignal();
};

void tst_QCNetworkDownloadToDeviceJob::initTestCase()
{
    qRegisterMetaType<QCNetworkReply *>("QCNetworkReply*");
    qRegisterMetaType<QCNetworkRequestPriority>("QCurl::QCNetworkRequestPriority");
}

void tst_QCNetworkDownloadToDeviceJob::constructorDoesNotStartRequest()
{
    SideEffectHarness harness;
    const QUrl url = testUrl(QStringLiteral("constructor"));
    configureOneShotMock(harness.mock, url, QByteArrayLiteral("body"));

    QBuffer device;
    QVERIFY(device.open(QIODevice::ReadWrite));

    QCNetworkDownloadToDeviceJob job(&harness.manager, url, &device);

    QCOMPARE(job.reply(), nullptr);
    QVERIFY(!job.isFinished());
    harness.verifyNoSideEffectsSeen();

    processQueuedEvents();
    QCOMPARE(job.reply(), nullptr);
    QVERIFY(!job.isFinished());
    harness.verifyNoSideEffectsSeen();
}

void tst_QCNetworkDownloadToDeviceJob::startQueuesDoStartAndStartsOnlyOnce()
{
    SideEffectHarness harness;
    const QUrl url           = testUrl(QStringLiteral("valid"));
    const QByteArray payload = QByteArrayLiteral("download-body");
    configureOneShotMock(harness.mock, url, payload);

    QBuffer device;
    QVERIFY(device.open(QIODevice::ReadWrite));

    QCNetworkDownloadToDeviceJob job(&harness.manager, url, &device);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();
    job.start();

    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(job.reply(), nullptr);
    QVERIFY(!job.isFinished());
    harness.verifyNoSideEffectsSeen();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(job.error(), NetworkError::NoError);
    QVERIFY(job.reply() != nullptr);
    QCOMPARE(harness.middleware.requestPreSendCount, 1);
    QCOMPARE(harness.middleware.replyCreatedCount, 1);
    QCOMPARE(harness.middleware.responseReceivedCount, 1);
    QCOMPARE(harness.mock.capturedRequests().size(), 1);
    QCOMPARE(device.data(), payload);

    job.reply()->deleteLater();
}

void tst_QCNetworkDownloadToDeviceJob::nullDeviceFailsBeforeReplyCreation()
{
    SideEffectHarness harness;
    const QUrl url = testUrl(QStringLiteral("null-device"));
    configureOneShotMock(harness.mock, url, QByteArrayLiteral("should-not-run"));

    QCNetworkDownloadToDeviceJob job(&harness.manager, url, nullptr);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();

    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(job.reply(), nullptr);
    harness.verifyNoSideEffectsSeen();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QCOMPARE(job.reply(), nullptr);
    harness.verifyNoSideEffectsSeen();
}

void tst_QCNetworkDownloadToDeviceJob::notWritableDeviceFailsBeforeReplyCreation()
{
    SideEffectHarness harness;
    const QUrl url = testUrl(QStringLiteral("not-writable"));
    configureOneShotMock(harness.mock, url, QByteArrayLiteral("should-not-run"));

    QBuffer device;
    QVERIFY(device.open(QIODevice::ReadOnly));

    QCNetworkDownloadToDeviceJob job(&harness.manager, url, &device);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();

    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(job.reply(), nullptr);
    harness.verifyNoSideEffectsSeen();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QCOMPARE(job.reply(), nullptr);
    harness.verifyNoSideEffectsSeen();
}

void tst_QCNetworkDownloadToDeviceJob::crossThreadDeviceFailsBeforeReplyCreation()
{
    SideEffectHarness harness;
    const QUrl url = testUrl(QStringLiteral("cross-thread-device"));
    configureOneShotMock(harness.mock, url, QByteArrayLiteral("should-not-run"));

    QThread workerThread;
    workerThread.start();
    auto *device = new QBuffer;
    QVERIFY(device->open(QIODevice::ReadWrite));
    device->moveToThread(&workerThread);

    QCNetworkDownloadToDeviceJob job(&harness.manager, url, device);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();

    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(job.reply(), nullptr);
    harness.verifyNoSideEffectsSeen();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QCOMPARE(job.reply(), nullptr);
    harness.verifyNoSideEffectsSeen();

    device->deleteLater();
    workerThread.quit();
    QVERIFY(workerThread.wait(1000));
}

void tst_QCNetworkDownloadToDeviceJob::
    crossThreadNotWritableDeviceReportsThreadErrorBeforeWritableProbe()
{
    SideEffectHarness harness;
    const QUrl url = testUrl(QStringLiteral("cross-thread-not-writable-device"));
    configureOneShotMock(harness.mock, url, QByteArrayLiteral("should-not-run"));

    QThread workerThread;
    workerThread.start();
    auto *device = new QBuffer;
    QVERIFY(device->open(QIODevice::ReadOnly));
    device->moveToThread(&workerThread);

    QCNetworkDownloadToDeviceJob job(&harness.manager, url, device);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QVERIFY(job.errorString().contains(QStringLiteral("different threads")));
    QVERIFY(!job.errorString().contains(QStringLiteral("not writable")));
    QCOMPARE(job.reply(), nullptr);
    harness.verifyNoSideEffectsSeen();

    device->deleteLater();
    workerThread.quit();
    QVERIFY(workerThread.wait(1000));
}

void tst_QCNetworkDownloadToDeviceJob::managerThreadMismatchFailsBeforeReplyCreation()
{
    QThread workerThread;
    workerThread.start();

    auto *manager = new QCNetworkAccessManager;
    CountingMiddleware middleware;
    QCNetworkMockHandler mock;
    manager->addMiddleware(&middleware);
    QCurl::TestSupport::setMockHandler(*manager, &mock);
    manager->moveToThread(&workerThread);

    const QUrl url = testUrl(QStringLiteral("manager-thread"));
    configureOneShotMock(mock, url, QByteArrayLiteral("should-not-run"));

    QBuffer device;
    QVERIFY(device.open(QIODevice::ReadWrite));

    QCNetworkDownloadToDeviceJob job(manager, url, &device);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();

    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(job.reply(), nullptr);
    QCOMPARE(mock.capturedRequests().size(), 0);
    QCOMPARE(middleware.requestPreSendCount, 0);
    QCOMPARE(middleware.replyCreatedCount, 0);
    QCOMPARE(middleware.responseReceivedCount, 0);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QCOMPARE(job.reply(), nullptr);
    QCOMPARE(mock.capturedRequests().size(), 0);
    QCOMPARE(middleware.requestPreSendCount, 0);
    QCOMPARE(middleware.replyCreatedCount, 0);
    QCOMPARE(middleware.responseReceivedCount, 0);

    manager->deleteLater();
    workerThread.quit();
    QVERIFY(workerThread.wait(1000));
}

void tst_QCNetworkDownloadToDeviceJob::noEventDispatcherFailsSynchronously()
{
    SideEffectHarness harness;
    const QUrl url = testUrl(QStringLiteral("no-event-dispatcher"));
    configureOneShotMock(harness.mock, url, QByteArrayLiteral("should-not-run"));

    QThread noLoopThread;
    QBuffer device;
    QVERIFY(device.open(QIODevice::ReadWrite));

    QCNetworkDownloadToDeviceJob job(&harness.manager, url, &device);
    job.moveToThread(&noLoopThread);

    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();

    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(finishedSpy.count(), 1);
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QVERIFY(job.errorString().contains(QStringLiteral("event loop")));
    QCOMPARE(job.reply(), nullptr);
    harness.verifyNoSideEffectsSeen();
}

void tst_QCNetworkDownloadToDeviceJob::schedulerDoesNotQueueInvalidInput()
{
    SideEffectHarness harness;
    harness.manager.enableRequestScheduler(true);

    const QUrl invalidUrl = testUrl(QStringLiteral("scheduler-invalid"));
    configureOneShotMock(harness.mock, invalidUrl, QByteArrayLiteral("should-not-run"));

    QCNetworkDownloadToDeviceJob invalidJob(&harness.manager, invalidUrl, nullptr);
    QSignalSpy invalidFinishedSpy(&invalidJob, &QCNetworkTransferJob::finished);
    invalidJob.start();

    QCOMPARE(invalidFinishedSpy.count(), 0);
    harness.verifyNoSideEffectsSeen();
    QTRY_COMPARE_WITH_TIMEOUT(invalidFinishedSpy.count(), 1, 1000);
    QCOMPARE(invalidJob.error(), NetworkError::InvalidRequest);
    harness.verifyNoSideEffectsSeen();

    const QUrl validUrl = testUrl(QStringLiteral("scheduler-valid"));
    configureOneShotMock(harness.mock, validUrl, QByteArrayLiteral("ok"));
    QBuffer validDevice;
    QVERIFY(validDevice.open(QIODevice::ReadWrite));
    QCNetworkDownloadToDeviceJob validJob(&harness.manager, validUrl, &validDevice);
    QSignalSpy validFinishedSpy(&validJob, &QCNetworkTransferJob::finished);
    validJob.start();

    QTRY_COMPARE_WITH_TIMEOUT(harness.queuedSpy.count(), 1, 1000);
    QTRY_COMPARE_WITH_TIMEOUT(validFinishedSpy.count(), 1, 1000);
    QCOMPARE(validJob.error(), NetworkError::NoError);
    QCOMPARE(harness.mock.capturedRequests().size(), 1);
    QCOMPARE(harness.middleware.requestPreSendCount, 1);

    validJob.reply()->deleteLater();
}

void tst_QCNetworkDownloadToDeviceJob::middlewareCannotBypassScheduler()
{
    DownloadMiddleware middleware;
    SideEffectHarness h;
    h.manager.enableRequestScheduler(true);
    auto policy = h.manager.schedulerPolicy();
    policy.setMaxConcurrentRequests(1);
    QVERIFY(h.manager.setSchedulerPolicy(policy));
    const QUrl url = testUrl(QStringLiteral("admitted"));
    configureOneShotMock(h.mock, url, QByteArrayLiteral("abc"));
    h.manager.addMiddleware(&middleware);
    QBuffer device;
    QVERIFY(device.open(QIODevice::WriteOnly));
    QCNetworkLaneKey missing;
    QVERIFY(QCNetworkLaneKey::fromName(QStringLiteral("Missing"), &missing));
    QCNetworkRequest request(url);
    request.setLane(missing);
    QCNetworkDownloadToDeviceJob rejected(&h.manager, request, &device);
    QSignalSpy rejectedFinished(&rejected, &QCNetworkTransferJob::finished);
    rejected.start();
    QTRY_COMPARE(rejectedFinished.size(), 1);
    QCOMPARE(middleware.calls, 1);
    QCOMPARE(rejected.error(), NetworkError::InvalidRequest);
    QCOMPARE(h.queuedSpy.size(), 0);
    QVERIFY(h.mock.capturedRequests().isEmpty());
    QVERIFY(device.data().isEmpty());

    const QUrl blockerUrl = testUrl(QStringLiteral("blocker"));
    h.mock.mockResponse(HttpMethod::Get, blockerUrl, QByteArrayLiteral("busy"));
    h.mock.setGlobalDelay(5000);
    auto *blocker = h.manager.get(QCNetworkRequest(blockerUrl));
    QTRY_COMPARE(h.mock.capturedRequests().size(), 1);
    QCOMPARE(h.mock.capturedRequests().first().url(), blockerUrl);
    h.mock.setGlobalDelay(0);
    QCNetworkDownloadToDeviceJob pending(&h.manager, url, &device);
    QSignalSpy finished(&pending, &QCNetworkTransferJob::finished);
    pending.start();
    QTRY_COMPARE(h.manager.schedulerStatistics().pendingRequests(), 1);
    QCOMPARE(middleware.calls, 3);
    QCOMPARE(h.mock.capturedRequests().size(), 1);
    QVERIFY(device.data().isEmpty());
    blocker->cancel();
    QTRY_COMPARE(finished.size(), 1);
    QCOMPARE(pending.error(), NetworkError::NoError);
    QCOMPARE(h.mock.capturedRequests().size(), 2);
    QCOMPARE(h.mock.capturedRequests().last().url(), url);
    QCOMPARE(device.data(), QByteArrayLiteral("abc"));
}

void tst_QCNetworkDownloadToDeviceJob::mockFastPathDoesNotOverrideInvalidInput()
{
    SideEffectHarness harness;
    const QUrl url = testUrl(QStringLiteral("mock-fast-path"));
    configureOneShotMock(harness.mock, url, QByteArrayLiteral("mock-success"));

    QBuffer device;
    QVERIFY(device.open(QIODevice::ReadOnly));

    QCNetworkDownloadToDeviceJob job(&harness.manager, url, &device);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();

    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(finishedSpy.count(), 0);
    harness.verifyNoSideEffectsSeen();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QCOMPARE(job.reply(), nullptr);
    harness.verifyNoSideEffectsSeen();
}

void tst_QCNetworkDownloadToDeviceJob::bufferedReplyCompletion_data()
{
    QTest::addColumn<bool>("startEarly");
    QTest::addColumn<bool>("bufferUntilFinished");
    QTest::addColumn<int>("writeLimit");
    QTest::addColumn<int>("status");
    QTest::addColumn<NetworkError>("expectedError");

    for (bool early : {false, true}) {
        const char *start = early ? "early" : "normal";
        for (bool tail : {false, true}) {
            const char *entry = tail ? "finished" : "ready-read";
            QTest::addRow("%s-%s-short-write", start, entry)
                << early << tail << 1 << 200 << NetworkError::NoError;
            QTest::addRow("%s-%s-zero-write", start, entry)
                << early << tail << 0 << 200 << NetworkError::InvalidRequest;
            QTest::addRow("%s-%s-write-error", start, entry)
                << early << tail << -1 << 200 << NetworkError::InvalidRequest;
        }
        QTest::addRow("%s-reply-error", start)
            << early << false << -1 << 404 << NetworkError::HttpNotFound;
        QTest::addRow("%s-error-page", start)
            << early << false << 3 << 404 << NetworkError::HttpNotFound;
    }
}

void tst_QCNetworkDownloadToDeviceJob::bufferedReplyCompletion()
{
    QFETCH(bool, startEarly);
    QFETCH(bool, bufferUntilFinished);
    QFETCH(int, writeLimit);
    QFETCH(int, status);
    QFETCH(NetworkError, expectedError);

    DownloadMiddleware middleware;
    middleware.startEarly = startEarly;
    // 创建钩子内执行的请求要等钩子返回后才发布终态通知，不能在钩子中阻塞等待。
    middleware.waitForReply        = false;
    middleware.bufferUntilFinished = bufferUntilFinished;
    SideEffectHarness harness;
    harness.manager.addMiddleware(&middleware);
    const QUrl url           = testUrl(QStringLiteral("buffered"));
    const QByteArray payload = QByteArrayLiteral("abc");
    harness.mock.mockResponse(HttpMethod::Get, url, payload, status);

    LimitedWriteBuffer device(writeLimit);
    QVERIFY(device.open(QIODevice::WriteOnly));
    QCNetworkDownloadToDeviceJob job(&harness.manager, url, &device);
    device.job = &job;
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);
    const auto expectedBody = expectedError == NetworkError::NoError ? payload : QByteArray();
    connect(&job, &QCNetworkTransferJob::finished, this, [&]() {
        QCOMPARE(device.data(), expectedBody);
        QCOMPARE(failedSpy.count(), expectedError == NetworkError::NoError ? 0 : 1);
    });

    job.start();
    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    processQueuedEvents();
    QCOMPARE(finishedSpy.count(), 1);
    QCOMPARE(job.error(), expectedError);
    QCOMPARE(device.data(), expectedBody);
    QVERIFY(job.reply());
    QCOMPARE(harness.middleware.responseReceivedCount, 1);
    if (expectedError == NetworkError::HttpNotFound) {
        QCOMPARE(device.writes, 0);
        QCOMPARE(job.reply()->error(), NetworkError::HttpNotFound);
        QCOMPARE(job.errorString(), job.reply()->errorString());
        QCOMPARE(job.reply()->bytesAvailable(), payload.size());
    } else {
        QVERIFY(device.writes > 0);
        QCOMPARE(device.wroteAfterFinish, bufferUntilFinished);
        QCOMPARE(job.reply()->error(), bufferUntilFinished ? NetworkError::NoError : expectedError);
        if (expectedError == NetworkError::InvalidRequest) {
            QVERIFY(job.errorString().contains(QStringLiteral("device refused buffered body")));
        }
    }
    job.reply()->deleteLater();
}

void tst_QCNetworkDownloadToDeviceJob::redirectResponseRejected_data()
{
    QTest::addColumn<int>("status");
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<bool>("tabSeparator");
    QTest::addColumn<bool>("followWithoutLocation");
    for (const int status : {301, 302, 303, 307, 308}) {
        QTest::addRow("%d-with-body", status)
            << status << QByteArrayLiteral("redirect-page") << false << false;
        QTest::addRow("%d-empty", status) << status << QByteArray() << false << false;
    }
    QTest::newRow("302-tab-body") << 302 << QByteArrayLiteral("redirect-page") << true << false;
    QTest::newRow("302-tab-empty") << 302 << QByteArray() << true << false;
    QTest::newRow("302-follow-without-location")
        << 302 << QByteArrayLiteral("redirect-page") << false << true;
}

void tst_QCNetworkDownloadToDeviceJob::redirectResponseRejected()
{
    QFETCH(int, status);
    QFETCH(QByteArray, body);
    QFETCH(bool, tabSeparator);
    QFETCH(bool, followWithoutLocation);
    const QByteArray fields = followWithoutLocation ? QByteArray()
                                                    : QByteArrayLiteral("Location: /target\r\n");
    auto response           = HttpScriptServer::response(status, body, fields);
    if (tabSeparator) {
        response.headers.replace("HTTP/1.1 ", "HTTP/1.1\t");
    }
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    LimitedWriteBuffer device(16384);
    device.setData(QByteArrayLiteral("existing-target"));
    QVERIFY(device.open(QIODevice::ReadWrite));
    QCNetworkRequest request(server.url());
    request.setFollowLocation(followWithoutLocation);
    QCNetworkDownloadToDeviceJob job(&manager, request, &device);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);

    QCOMPARE(server.requests().size(), 1);
    QVERIFY(job.reply());
    QCOMPARE(job.reply()->httpStatusCode(), status);
    QCOMPARE(job.reply()->error(), NetworkError::NoError);
    QCOMPARE(job.reply()->diagnosticCurlCode(), std::optional<int>(CURLE_OK));
    QCOMPARE(job.reply()->rawHeader(QByteArrayLiteral("Location")),
             followWithoutLocation ? QByteArray() : QByteArrayLiteral("/target"));
    QCOMPARE(job.reply()->bytesAvailable(), body.size());
    QCOMPARE(job.reply()->readAll().value_or(QByteArray()), body);
    QCOMPARE(job.error(), NetworkError::RedirectNotFollowed);
    QCOMPARE(job.errorString(),
             QStringLiteral("QCNetworkDownloadToDeviceJob: HTTP %1 redirect was not followed; "
                            "refusing to deliver the response")
                 .arg(status));
    QCOMPARE(failedSpy.size(), 1);
    QCOMPARE(device.writes, 0);
    QCOMPARE(device.pos(), qint64(0));
    QCOMPARE(device.data(), QByteArrayLiteral("existing-target"));
}

void tst_QCNetworkDownloadToDeviceJob::explicitRedirectStillWritesFinalBody()
{
    const QByteArray payload(2 * kUnreadBodyLimit, 'f');
    HttpScriptServer server({rejectedResponse(302, QByteArray(2 * kUnreadBodyLimit, 'r'), 0),
                             HttpScriptServer::response(200, payload)});
    QVERIFY(server.start());
    MiddlewareLifetimeTestSupport::CallbackMiddleware observer;
    QCNetworkAccessManager manager;
    std::optional<QSignalBlocker> blockedSignals;
    // 暂缓消费者通知，让最终 200 真正达到软水位；恢复时仍由 Job 原连接读取。
    observer.created = [&](QCNetworkReply *reply) { blockedSignals.emplace(reply); };
    manager.addMiddleware(&observer);
    QBuffer device;
    QVERIFY(device.open(QIODevice::ReadWrite));
    QCNetworkRequest request(server.url());
    request.setFollowLocation(true);
    QCNetworkTimeoutConfig timeout;
    timeout.setTotalTimeout(std::nullopt);
    request.setTimeoutConfig(timeout);
    QCOMPARE(request.setBackpressureLimitBytes(16384), QCNetworkConfigUpdateResult::Applied);
    QCNetworkDownloadToDeviceJob job(&manager, request, &device);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.reply() && job.reply()->isBackpressureActive(), 3000);
    QCOMPARE(job.reply()->httpStatusCode(), 200);
    QVERIFY(!job.isFinished());
    QVERIFY(job.reply()->bytesAvailable() >= 16384);
    QVERIFY(device.data().isEmpty());
    QSignalSpy flowChanges(job.reply(), &QCNetworkReply::backpressureStateChanged);
    blockedSignals.reset();
    Q_EMIT job.reply()->readyRead();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);

    QCOMPARE(server.requests().size(), 2);
    QCOMPARE(job.reply()->httpStatusCode(), 200);
    QCOMPARE(job.reply()->error(), NetworkError::NoError);
    QCOMPARE(job.error(), NetworkError::NoError);
    QCOMPARE(device.data(), payload);
    QCOMPARE(job.reply()->bytesAvailable(), qint64(0));
    QVERIFY(!job.reply()->isBackpressureActive());
    QVERIFY(!flowChanges.isEmpty());
    QCOMPARE(flowChanges.constFirst().at(0).toBool(), false);
}

void tst_QCNetworkDownloadToDeviceJob::redirectTransportErrorTakesPrecedence()
{
    auto response = rejectedResponse(302, QByteArrayLiteral("short"), 0);
    response.headers.replace("Content-Length: 5", "Content-Length: 10");
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    QBuffer device;
    device.setData(QByteArrayLiteral("existing-target"));
    QVERIFY(device.open(QIODevice::ReadWrite));
    QCNetworkDownloadToDeviceJob job(&manager, server.url(), &device);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);

    QVERIFY(job.reply());
    QCOMPARE(job.reply()->httpStatusCode(), 302);
    QCOMPARE(job.reply()->diagnosticCurlCode(), std::optional<int>(CURLE_PARTIAL_FILE));
    QCOMPARE(job.error(), job.reply()->error());
    QVERIFY(job.error() != NetworkError::NoError);
    QVERIFY(job.error() != NetworkError::RedirectNotFollowed);
    QCOMPARE(device.data(), QByteArrayLiteral("existing-target"));
}

void tst_QCNetworkDownloadToDeviceJob::rejectedBodyIsBounded_data()
{
    QTest::addColumn<int>("status");
    QTest::addColumn<int>("bodyBytes");
    QTest::addColumn<int>("framing");
    QTest::newRow("redirect-soft-limit") << 302 << 128 * 1024 << 0;
    QTest::newRow("redirect-hard-limit-minus-one") << 302 << kUnreadBodyLimit - 1 << 0;
    QTest::newRow("redirect-hard-limit-exact") << 302 << kUnreadBodyLimit << 0;
    QTest::newRow("redirect-hard-limit-plus-one") << 302 << kUnreadBodyLimit + 1 << 0;
    QTest::newRow("redirect-chunked-overflow") << 302 << kUnreadBodyLimit + 1 << 1;
    QTest::newRow("redirect-gzip-decoded-overflow") << 302 << kUnreadBodyLimit + 1 << 2;
    QTest::newRow("http404-soft-limit") << 404 << 128 * 1024 << 0;
    QTest::newRow("http404-hard-limit-plus-one") << 404 << kUnreadBodyLimit + 1 << 0;
    QTest::newRow("http503-soft-limit") << 503 << 128 * 1024 << 0;
    QTest::newRow("http503-gzip-decoded-overflow") << 503 << kUnreadBodyLimit + 1 << 2;
}

void tst_QCNetworkDownloadToDeviceJob::rejectedBodyIsBounded()
{
    QFETCH(int, status);
    QFETCH(int, bodyBytes);
    QFETCH(int, framing);
    const QByteArray body(bodyBytes, 'r');
    const auto response = rejectedResponse(status, body, framing);
    QVERIFY2(!response.body.isEmpty(), "测试响应正文编码失败");
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    MiddlewareLifetimeTestSupport::CallbackMiddleware observer;
    bool backpressureActivated = false;
    observer.created           = [&](QCNetworkReply *reply) {
        connect(reply, &QCNetworkReply::backpressureStateChanged, &manager, [&](bool active) {
            backpressureActivated |= active;
        });
    };
    manager.addMiddleware(&observer);
    LimitedWriteBuffer device(16384);
    device.setData(QByteArrayLiteral("existing-target"));
    QVERIFY(device.open(QIODevice::ReadWrite));
    QCNetworkRequest request(server.url());
    QCNetworkTimeoutConfig timeout;
    timeout.setTotalTimeout(std::nullopt);
    request.setTimeoutConfig(timeout);
    request.setAutoDecompressionEnabled(framing == 2);
    QCOMPARE(request.setBackpressureLimitBytes(16384), QCNetworkConfigUpdateResult::Applied);
    QVERIFY(!request.timeoutConfig().totalTimeout());
    QCNetworkDownloadToDeviceJob job(&manager, request, &device);
    QSignalSpy finished(&job, &QCNetworkTransferJob::finished);
    job.start();
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 3000);

    QCOMPARE(server.requests().size(), 1);
    QVERIFY(!backpressureActivated);
    QCOMPARE(device.writes, 0);
    QCOMPARE(device.pos(), qint64(0));
    QCOMPARE(device.data(), QByteArrayLiteral("existing-target"));
    verifyRetainedResponse(job.reply(), body, status);
    QVERIFY(!QTest::currentTestFailed());
    QCOMPARE(job.error(),
             job.reply()->error() == NetworkError::NoError ? NetworkError::RedirectNotFollowed
                                                           : job.reply()->error());
    QVERIFY(!job.reply()->isBackpressureActive());
}

void tst_QCNetworkDownloadToDeviceJob::rejectedBodyControls_data()
{
    QTest::addColumn<int>("control");
    QTest::newRow("cancel-on-ready-read") << 0;
    QTest::newRow("receive-pause-and-resume") << 1;
    QTest::newRow("real-total-timeout") << 2;
}

void tst_QCNetworkDownloadToDeviceJob::rejectedBodyControls()
{
    QFETCH(int, control);
    auto response        = rejectedResponse(302, QByteArray(128 * 1024, 'r'), 0);
    response.bodyDelayMs = control == 2 ? 200 : 0;
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    MiddlewareLifetimeTestSupport::CallbackMiddleware observer;
    bool controlled  = false;
    observer.created = [&](QCNetworkReply *reply) {
        connect(reply, &QCNetworkReply::readyRead, reply, [&, reply]() {
            if (controlled || control == 2) {
                return;
            }
            controlled = true;
            if (control == 0) {
                reply->cancel();
                return;
            }
            reply->pauseTransport(PauseMode::Recv);
            QVERIFY(reply->isPaused());
            QTimer::singleShot(20, reply, [reply]() {
                QVERIFY(reply->isPaused());
                reply->resumeTransport();
            });
        });
    };
    manager.addMiddleware(&observer);
    QBuffer device;
    device.setData(QByteArrayLiteral("existing-target"));
    QVERIFY(device.open(QIODevice::ReadWrite));
    QCNetworkRequest request(server.url());
    QCOMPARE(request.setBackpressureLimitBytes(16384), QCNetworkConfigUpdateResult::Applied);
    if (control == 2) {
        request.setTimeout(std::chrono::milliseconds(50));
    }
    QCNetworkDownloadToDeviceJob job(&manager, request, &device);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);
    QVERIFY(job.reply());
    QCOMPARE(controlled, control != 2);
    QCOMPARE(job.error(),
             control == 0   ? NetworkError::OperationCancelled
             : control == 1 ? NetworkError::RedirectNotFollowed
                            : NetworkError::ConnectionTimeout);
    QCOMPARE(job.reply()->diagnosticCurlCode(),
             control == 0 ? std::optional<int>()
                          : std::optional<int>(control == 1 ? CURLE_OK : CURLE_OPERATION_TIMEDOUT));
    QCOMPARE(device.data(), QByteArrayLiteral("existing-target"));
    QVERIFY(!job.reply()->isBackpressureActive());
}

void tst_QCNetworkDownloadToDeviceJob::alreadyFinishedReplyFromMiddlewareStillFinishesJobOnce()
{
    QCNetworkAccessManager manager;
    FinishReplyOnCreatedMiddleware middleware;
    QCNetworkMockHandler mock;
    mock.setCaptureEnabled(true);
    const QUrl url = testUrl(QStringLiteral("already-finished-from-middleware"));
    configureOneShotMock(mock, url, QByteArrayLiteral("should-not-run"));
    manager.addMiddleware(&middleware);
    QCurl::TestSupport::setMockHandler(manager, &mock);

    QBuffer device;
    QVERIFY(device.open(QIODevice::ReadWrite));

    QCNetworkDownloadToDeviceJob job(&manager, url, &device);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(middleware.replyCreatedCount, 1);
    QCOMPARE(job.error(), NetworkError::OperationCancelled);
    QVERIFY(job.reply() != nullptr);
    QCOMPARE(mock.capturedRequests().size(), 0);

    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    QCOMPARE(finishedSpy.count(), 1);
    QCOMPARE(failedSpy.count(), 1);

    job.reply()->deleteLater();
}

void tst_QCNetworkDownloadToDeviceJob::destroyedReplyBeforeJobFinishedFailsJobOnce()
{
    SideEffectHarness harness;
    harness.mock.setGlobalDelay(60000);
    const QUrl url = testUrl(QStringLiteral("destroyed-before-job-finished"));
    configureOneShotMock(harness.mock, url, QByteArrayLiteral("late-body"));

    QBuffer device;
    QVERIFY(device.open(QIODevice::ReadWrite));

    QCNetworkDownloadToDeviceJob job(&harness.manager, url, &device);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.reply() != nullptr, 1000);
    auto *reply = job.reply();
    reply->deleteLater();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(job.error(), NetworkError::OperationCancelled);
    QVERIFY(job.errorString().contains(QStringLiteral("reply")));
    QCOMPARE(job.reply(), nullptr);

    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    QCOMPARE(finishedSpy.count(), 1);
    QCOMPARE(failedSpy.count(), 1);
}

void tst_QCNetworkDownloadToDeviceJob::destroyedReplyAfterJobFinishedDoesNotEmitSecondTerminalSignal()
{
    SideEffectHarness harness;
    const QUrl url = testUrl(QStringLiteral("destroyed-after-job-finished"));
    configureOneShotMock(harness.mock, url, QByteArrayLiteral("body"));

    QBuffer device;
    QVERIFY(device.open(QIODevice::ReadWrite));

    QCNetworkDownloadToDeviceJob job(&harness.manager, url, &device);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();
    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 0);
    QVERIFY(job.reply() != nullptr);

    job.reply()->deleteLater();
    QTRY_COMPARE_WITH_TIMEOUT(job.reply(), nullptr, 1000);
    QCOMPARE(finishedSpy.count(), 1);
    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(job.error(), NetworkError::NoError);
}

QTEST_MAIN(tst_QCNetworkDownloadToDeviceJob)

#include "tst_QCNetworkDownloadToDeviceJob.moc"
