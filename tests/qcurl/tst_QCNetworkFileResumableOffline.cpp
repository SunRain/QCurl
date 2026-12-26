/**
 * @file tst_QCNetworkFileResumableOffline.cpp
 * @brief QCNetworkResumableDownloadJob 离线门禁
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkCache.h"
#include "QCNetworkCachePolicy.h"
#include "QCNetworkCacheRequestKey.h"
#include "QCNetworkMemoryCache.h"
#include "QCNetworkMiddleware.h"
#include "QCNetworkMockHandler.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkResumableDownloadJob.h"
#include "QCNetworkTimeoutConfig.h"
#include "middleware_lifetime_test_support.h"
#include "private/QCNetworkResumableDownloadWriter_p.h"
#include "qcnetwork_mock_test_support.h"
#include "qcurl_http_script_server.h"

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QScopeGuard>
#include <QSignalBlocker>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <curl/curl.h>
#include <memory>
#include <optional>
#include <thread>
#include <zlib.h>

using namespace QCurl;

namespace {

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

void prepareTarget(QFile &target, bool targetExists, const QByteArray &original)
{
    if (targetExists) {
        QVERIFY(target.open(QIODevice::WriteOnly));
        QCOMPARE(target.write(original), original.size());
        target.close();
    }
}

void verifyTargetUnchanged(QFile &target, bool targetExists, const QByteArray &original)
{
    QCOMPARE(target.exists(), targetExists);
    if (targetExists) {
        QVERIFY(target.open(QIODevice::ReadOnly));
        QCOMPARE(target.readAll(), original);
        target.close();
    }
}

void verifyBoundedFileReply(QCNetworkReply *reply, int status, const QByteArray &body)
{
    QVERIFY(reply);
    const bool rejected      = status == 302;
    const bool overflow      = rejected && body.size() > kUnreadBodyLimit;
    const auto expectedError = status == 404 ? NetworkError::HttpNotFound
                               : overflow    ? NetworkError::BodyTooLarge
                                             : NetworkError::NoError;
    QCOMPARE(reply->httpStatusCode(), status);
    QCOMPARE(reply->error(), expectedError);
    QCOMPARE(reply->diagnosticCurlCode(),
             std::optional<int>(overflow ? CURLE_WRITE_ERROR : CURLE_OK));
    const auto retained = reply->bytesAvailable();
    if (!rejected) {
        // 文件 writer 沿用错误页读弃路径，不受仅拒绝重定向的未读上限约束。
        QCOMPARE(retained, qint64(0));
    } else if (overflow) {
        QVERIFY(retained > 0);
        QVERIFY(retained <= kUnreadBodyLimit);
    } else {
        QCOMPARE(retained, body.size());
    }
    QCOMPARE(reply->readAll().value_or(QByteArray()), body.first(retained));
}

constexpr char kWriteFaultEnv[] = "QCURL_TEST_FORCE_RESUMABLE_WRITE_ERROR";

[[nodiscard]] auto setWriteFault(const QByteArray &fault)
{
    const auto previous = qgetenv(kWriteFaultEnv);
    if (fault.isNull()) {
        qunsetenv(kWriteFaultEnv);
    } else {
        qputenv(kWriteFaultEnv, fault);
    }
    return qScopeGuard([previous] {
        if (previous.isNull()) {
            qunsetenv(kWriteFaultEnv);
        } else {
            qputenv(kWriteFaultEnv, previous);
        }
    });
}

class ResumableRangeServer final : public QObject
{
public:
    enum class PartialResponseMode {
        MatchingRange,
        MismatchedRangeStart,
    };

    explicit ResumableRangeServer(qint64 totalBytes, QObject *parent = nullptr)
        : QObject(parent)
        , m_totalBytes(totalBytes)
        , m_payload(static_cast<int>(totalBytes), Qt::Uninitialized)
    {
        for (int i = 0; i < m_payload.size(); ++i) {
            m_payload[i] = static_cast<char>(i % 251);
        }

        QObject::connect(&m_server, &QTcpServer::newConnection, this, [this]() {
            while (m_server.hasPendingConnections()) {
                if (QTcpSocket *socket = m_server.nextPendingConnection()) {
                    handleSocket(socket);
                }
            }
        });
    }

    bool start() { return m_server.listen(QHostAddress::LocalHost, 0); }

    QUrl url(const QString &path) const
    {
        return QUrl(QStringLiteral("http://127.0.0.1:%1%2").arg(m_server.serverPort()).arg(path));
    }

    QByteArray expectedPayload() const { return m_payload; }

    void setPartialResponseMode(PartialResponseMode mode) { m_partialResponseMode = mode; }

private:
    static qint64 parseRangeStart(const QByteArray &headerValue)
    {
        const QByteArray value = headerValue.trimmed();
        if (!value.startsWith("bytes=")) {
            return 0;
        }

        const int dashPos = value.indexOf('-');
        if (dashPos <= 6) {
            return 0;
        }

        bool ok            = false;
        const qint64 start = value.mid(6, dashPos - 6).toLongLong(&ok);
        return ok ? qMax<qint64>(0, start) : 0;
    }

    void handleSocket(QTcpSocket *socket)
    {
        auto requestBuffer = QSharedPointer<QByteArray>::create();

        QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket, requestBuffer]() {
            requestBuffer->append(socket->readAll());
            const int headerEnd = requestBuffer->indexOf("\r\n\r\n");
            if (headerEnd < 0) {
                return;
            }

            const QByteArray headerBlock  = requestBuffer->left(headerEnd);
            const QList<QByteArray> lines = headerBlock.split('\n');

            qint64 rangeStart = 0;
            for (QByteArray line : lines) {
                line = line.trimmed();
                if (line.toLower().startsWith("range:")) {
                    const int colonPos = line.indexOf(':');
                    if (colonPos >= 0) {
                        rangeStart = parseRangeStart(line.mid(colonPos + 1));
                    }
                }
            }

            if (rangeStart >= m_totalBytes) {
                QByteArray resp("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */");
                resp += QByteArray::number(m_totalBytes);
                resp += QByteArrayLiteral("\r\nConnection: close\r\n\r\n");
                socket->write(resp);
                socket->disconnectFromHost();
                return;
            }

            const bool isPartial = rangeStart > 0;
            qint64 responseStart = rangeStart;
            if (isPartial && m_partialResponseMode == PartialResponseMode::MismatchedRangeStart) {
                responseStart = qMin(rangeStart + 1, m_totalBytes - 1);
            }
            const qint64 responseBytes = m_totalBytes - responseStart;

            QByteArray resp;
            resp += isPartial ? QByteArrayLiteral("HTTP/1.1 206 Partial Content\r\n")
                              : QByteArrayLiteral("HTTP/1.1 200 OK\r\n");
            resp += QByteArrayLiteral("Content-Type: application/octet-stream\r\n");
            resp += QByteArrayLiteral("Accept-Ranges: bytes\r\n");
            resp += QByteArrayLiteral("Content-Length: ");
            resp += QByteArray::number(responseBytes);
            resp += QByteArrayLiteral("\r\n");
            if (isPartial) {
                resp += QByteArrayLiteral("Content-Range: bytes ");
                resp += QByteArray::number(responseStart);
                resp += QByteArrayLiteral("-");
                resp += QByteArray::number(m_totalBytes - 1);
                resp += QByteArrayLiteral("/");
                resp += QByteArray::number(m_totalBytes);
                resp += QByteArrayLiteral("\r\n");
            }
            resp += QByteArrayLiteral("Connection: close\r\n\r\n");

            socket->write(resp);
            socket->write(m_payload.constData() + responseStart, responseBytes);
            socket->flush();
            socket->disconnectFromHost();
        });
    }

    qint64 m_totalBytes = 0;
    QByteArray m_payload;
    QTcpServer m_server;
    PartialResponseMode m_partialResponseMode = PartialResponseMode::MatchingRange;
};

static bool waitForFinished(QCNetworkReply *reply, int timeoutMs = 10000)
{
    if (!reply) {
        return false;
    }
    if (reply->isFinished()) {
        return true;
    }
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    return finishedSpy.wait(timeoutMs);
}

void processQueuedEvents()
{
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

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

class CountingCache final : public QCNetworkCache
{
public:
    QCNetworkCacheLookupResult lookup(const QCNetworkCacheRequestKey &key,
                                      QCNetworkCacheReadMode mode) override
    {
        Q_UNUSED(key);
        Q_UNUSED(mode);
        ++lookupCount;
        return {};
    }

    void insert(const QCNetworkCacheRequestKey &key,
                const QByteArray &data,
                const QCNetworkCacheMetadata &meta) override
    {
        Q_UNUSED(key);
        Q_UNUSED(data);
        Q_UNUSED(meta);
        ++insertCount;
    }

    bool remove(const QCNetworkCacheRequestKey &key) override
    {
        Q_UNUSED(key);
        return false;
    }

    [[nodiscard]] QCNetworkCacheClearResult clear() override
    {
        return QCNetworkCacheClearResult::success(0, 0);
    }
    qint64 cacheSize() const override { return 0; }
    qint64 maxCacheSize() const override { return 0; }
    void setMaxCacheSize(qint64 size) override { Q_UNUSED(size); }

    int lookupCount = 0;
    int insertCount = 0;
};

class EarlyReadMiddleware final : public QCNetworkMiddleware
{
public:
    void onReplyCreated(QCNetworkReply *reply) override
    {
        ++created;
        reply->execute();
        // 缓存命中也不能在 readyRead 前暴露尚未交给写入端的正文。
        const auto body = reply->readAll();
        QVERIFY(!body || body->isEmpty());
    }

    void onResponseReceived(QCNetworkReply *reply) override
    {
        ++received;
        static_cast<void>(reply->readAll());
    }

    int created  = 0;
    int received = 0;
};

class FailReplyOnCreatedMiddleware final : public QCNetworkMiddleware
{
public:
    NetworkError failure = NetworkError::ConnectionRefused;

    void onReplyCreated(QCNetworkReply *reply) override
    {
        if (failure == NetworkError::OperationCancelled) {
            reply->cancel();
        } else {
            reply->abortWithError(failure, QStringLiteral("connection failed before response"));
        }
        QVERIFY(reply->isFinished());
        QCOMPARE(reply->httpStatusCode(), 0);
    }
};

struct ResumableSideEffectHarness
{
    QCNetworkAccessManager manager;
    CountingMiddleware middleware;
    CountingCache cache;
    QSignalSpy queuedSpy;
    QSignalSpy startedSpy;

    ResumableSideEffectHarness()
        : queuedSpy(&manager, &QCNetworkAccessManager::schedulerRequestQueued)
        , startedSpy(&manager, &QCNetworkAccessManager::schedulerRequestStarted)
    {
        manager.addMiddleware(&middleware);
        manager.setCache(&cache);
    }

    void verifyNoSideEffects() const
    {
        QCOMPARE(middleware.requestPreSendCount, 0);
        QCOMPARE(middleware.replyCreatedCount, 0);
        QCOMPARE(middleware.responseReceivedCount, 0);
        QCOMPARE(cache.lookupCount, 0);
        QCOMPARE(cache.insertCount, 0);
        QCOMPARE(queuedSpy.count(), 0);
        QCOMPARE(startedSpy.count(), 0);
    }
};

} // namespace

class TestQCNetworkFileResumableOffline : public QObject
{
    Q_OBJECT

public:
    TestQCNetworkFileResumableOffline() = default;

private:
    Q_DISABLE_COPY_MOVE(TestQCNetworkFileResumableOffline)

private Q_SLOTS:
    void testConstructorDoesNotStartRequestOrReadTargetState();
    void testStartCreatesReplyAndRunsManagedPipeline();
    void testEarlyFinishedCachedReplyWritesBufferedBody();
    void testEarlyFinishedCachedReplyWriteFailurePreservesExistingFile();
    void testEarlyReadDuringResume_data();
    void testEarlyReadDuringResume();
    void testUnmatched304PreservesTarget_data();
    void testUnmatched304PreservesTarget();
    void testEmpty200CreatesFile();
    void testRedirectResponseRejected_data();
    void testRedirectResponseRejected();
    void testExplicitRedirectStillWritesFinalBody();
    void testRedirectTransportErrorTakesPrecedence();
    void testRejectedBodyIsBounded_data();
    void testRejectedBodyIsBounded();
    void testEarlyFinishedRangeReply_data();
    void testEarlyFinishedRangeReply();
    void testFailedReplyDoesNotOpenTarget_data();
    void testFailedReplyDoesNotOpenTarget();
    void testManagerThreadMismatchFailsBeforeReplyCreation();
    void testNoEventDispatcherFailsSynchronously();
    void testIfRangeResume_data();
    void testIfRangeResume();
    void testTreats416MatchingContentRangeAsAlreadyCompleteWithoutErrorSignal();
    void testFailsWhenContentRangeStartDoesNotMatch();
    void testCancelReleasesWriterOnOwnerThread();
    void testJobDestructionReleasesWriterBeforeReplyContinues();
    void testDestroyedReplyBeforeJobFinishedFailsJobOnce();
    void testDestroyedReplyAfterJobFinishedClearsWeakReferenceWithoutSecondTerminalSignal();
};

void TestQCNetworkFileResumableOffline::testConstructorDoesNotStartRequestOrReadTargetState()
{
    ResumableSideEffectHarness harness;
    harness.manager.enableRequestScheduler(true);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QString savePath = dir.filePath(QStringLiteral("partial.bin"));
    QFile partial(savePath);
    QVERIFY(partial.open(QIODevice::WriteOnly));
    partial.write(QByteArray(4096, 'p'));
    partial.close();

    QCNetworkResumableDownloadJob job(&harness.manager,
                                      QUrl(QStringLiteral("http://127.0.0.1:1/range.bin")),
                                      savePath);

    QCOMPARE(job.reply(), nullptr);
    QCOMPARE(job.existingSize(), qint64(0));
    QVERIFY(!job.isFinished());
    harness.verifyNoSideEffects();

    processQueuedEvents();
    QCOMPARE(job.reply(), nullptr);
    QCOMPARE(job.existingSize(), qint64(0));
    QVERIFY(!job.isFinished());
    harness.verifyNoSideEffects();
}

void TestQCNetworkFileResumableOffline::testStartCreatesReplyAndRunsManagedPipeline()
{
    ResumableSideEffectHarness harness;

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const qint64 totalBytes = 32 * 1024;
    ResumableRangeServer server(totalBytes);
    QVERIFY2(server.start(), "Cannot bind local port for resumable offline test server");

    const QString savePath  = dir.filePath(QStringLiteral("resumable.bin"));
    const QByteArray prefix = server.expectedPayload().left(2048);
    QFile partial(savePath);
    QVERIFY(partial.open(QIODevice::WriteOnly));
    partial.write(prefix);
    partial.close();

    QCNetworkResumableDownloadJob job(&harness.manager,
                                      server.url(QStringLiteral("/range.bin")),
                                      savePath);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();
    job.start();
    QCOMPARE(job.reply(), nullptr);
    QCOMPARE(finishedSpy.count(), 0);

    QTRY_VERIFY_WITH_TIMEOUT(job.reply() != nullptr, 1000);
    QCOMPARE(job.existingSize(), static_cast<qint64>(prefix.size()));
    QVERIFY(waitForFinished(job.reply()));
    QVERIFY(job.isFinished());
    QCOMPARE(job.error(), NetworkError::NoError);
    QCOMPARE(harness.middleware.requestPreSendCount, 1);
    QCOMPARE(harness.middleware.replyCreatedCount, 1);
    QCOMPARE(harness.middleware.responseReceivedCount, 1);

    QFile finalFile(savePath);
    QVERIFY(finalFile.open(QIODevice::ReadOnly));
    QCOMPARE(finalFile.readAll(), server.expectedPayload());

    job.reply()->deleteLater();
}

void TestQCNetworkFileResumableOffline::testEarlyFinishedCachedReplyWritesBufferedBody()
{
    const QUrl url(QStringLiteral("http://resumable.test/early-finished"));
    const QByteArray body = QByteArrayLiteral("NEW-CONTENT");
    QCNetworkMemoryCache cache;
    QCNetworkCacheMetadata metadata;
    metadata.setUrl(url);
    metadata.setStatusCode(200);
    const auto now = QDateTime::currentDateTimeUtc();
    metadata.setCreationDate(now);
    metadata.setExpirationDate(now.addSecs(60));
    metadata.setSize(body.size());
    metadata.setHeader(QByteArrayLiteral("Content-Length"), QByteArray::number(body.size()));
    cache.insert(QCNetworkCacheRequestKey(HttpMethod::Get, url), body, metadata);

    EarlyReadMiddleware middleware;
    QCNetworkAccessManager manager;
    manager.setCache(&cache);
    manager.addMiddleware(&middleware);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString savePath = dir.filePath(QStringLiteral("early-finished.bin"));
    QFile original(savePath);
    QVERIFY(original.open(QIODevice::WriteOnly));
    QCOMPARE(original.write(QByteArrayLiteral("OLD-CONTENT")), qint64(11));
    original.close();

    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    QCNetworkResumableDownloadJob job(&manager, request, savePath, true);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    const auto restore = setWriteFault({});
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);
    QCOMPARE(finishedSpy.size(), 1);
    QCOMPARE(job.error(), NetworkError::NoError);
    QCOMPARE(middleware.created, 1);
    QCOMPARE(middleware.received, 1);
    QFile result(savePath);
    QVERIFY(result.open(QIODevice::ReadOnly));
    QCOMPARE(result.readAll(), body);
}

void TestQCNetworkFileResumableOffline::testEarlyFinishedCachedReplyWriteFailurePreservesExistingFile()
{
    const QUrl url(QStringLiteral("http://resumable.test/early-finished-write-error"));
    const QByteArray body = QByteArrayLiteral("NEW-CONTENT");
    QCNetworkMemoryCache cache;
    QCNetworkCacheMetadata metadata;
    metadata.setUrl(url);
    metadata.setStatusCode(200);
    const auto now = QDateTime::currentDateTimeUtc();
    metadata.setCreationDate(now);
    metadata.setExpirationDate(now.addSecs(60));
    metadata.setSize(body.size());
    metadata.setHeader(QByteArrayLiteral("Content-Length"), QByteArray::number(body.size()));
    cache.insert(QCNetworkCacheRequestKey(HttpMethod::Get, url), body, metadata);

    EarlyReadMiddleware middleware;
    QCNetworkAccessManager manager;
    manager.setCache(&cache);
    manager.addMiddleware(&middleware);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString savePath         = dir.filePath(QStringLiteral("early-finished-write-error.bin"));
    const QByteArray originalBytes = QByteArrayLiteral("ORIGINAL-CONTENT");
    QFile original(savePath);
    QVERIFY(original.open(QIODevice::WriteOnly));
    QCOMPARE(original.write(originalBytes), qint64(originalBytes.size()));
    original.close();

    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    QCNetworkResumableDownloadJob job(&manager, request, savePath, true);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    const auto restore = setWriteFault(QByteArrayLiteral("partial"));
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);
    QCOMPARE(failedSpy.size(), 1);
    QCOMPARE(finishedSpy.size(), 1);
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QFile result(savePath);
    QVERIFY(result.open(QIODevice::ReadOnly));
    QCOMPARE(result.readAll(), originalBytes);
}

void TestQCNetworkFileResumableOffline::testEarlyReadDuringResume_data()
{
    QTest::addColumn<int>("status");
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<bool>("overwrite");
    QTest::newRow("overwrite") << 200 << QByteArrayLiteral("abcdef") << true;
    QTest::newRow("range-ignored") << 200 << QByteArrayLiteral("abcdef") << false;
    QTest::newRow("empty-response") << 200 << QByteArray() << false;
    QTest::newRow("invalid-status") << 600 << QByteArrayLiteral("error") << false;
}

void TestQCNetworkFileResumableOffline::testEarlyReadDuringResume()
{
    QFETCH(int, status);
    QFETCH(QByteArray, body);
    QFETCH(bool, overwrite);
    HttpScriptServer server({HttpScriptServer::response(status, body)});
    QVERIFY(server.start());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QFile file(dir.filePath(QStringLiteral("target.bin")));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write("abc"), 3);
    file.close();
    EarlyReadMiddleware middleware;
    QCNetworkAccessManager manager;
    if (status == 200) {
        manager.addMiddleware(&middleware);
    }
    QCNetworkResumableDownloadJob job(&manager, server.url(), file.fileName(), overwrite);
    QSignalSpy finished(&job, &QCNetworkTransferJob::finished);
    job.start();
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 3000);
    QCOMPARE(server.requests().size(), 1);
    QCOMPARE(server.requests().first().toLower().contains("range: bytes=3-"), !overwrite);
    QCOMPARE(middleware.created, status == 200 ? 1 : 0);
    QCOMPARE(middleware.received, middleware.created);
    QVERIFY(job.reply());
    QCOMPARE(job.reply()->httpStatusCode(), status);
    QCOMPARE(job.error(), status == 200 ? NetworkError::NoError : NetworkError::Unknown);
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), status == 200 ? body : QByteArrayLiteral("abc"));
}

void TestQCNetworkFileResumableOffline::testUnmatched304PreservesTarget_data()
{
    QTest::addColumn<bool>("existing");
    QTest::newRow("existing-file") << true;
    QTest::newRow("new-file") << false;
}

void TestQCNetworkFileResumableOffline::testUnmatched304PreservesTarget()
{
    QFETCH(bool, existing);
    HttpScriptServer server({HttpScriptServer::response(304, {})});
    QVERIFY(server.start());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path        = dir.filePath(QStringLiteral("target.bin"));
    const QByteArray original = QByteArrayLiteral("original-content");
    if (existing) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(original), original.size());
    }
    QCNetworkAccessManager manager;
    QCNetworkResumableDownloadJob job(&manager, server.url(), path);
    QStringList order;
    connect(&job, &QCNetworkTransferJob::failed, this, [&order] {
        order << QStringLiteral("failed");
    });
    connect(&job, &QCNetworkTransferJob::finished, this, [&order] {
        order << QStringLiteral("finished");
    });
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QCOMPARE(order, (QStringList{QStringLiteral("failed"), QStringLiteral("finished")}));
    if (existing) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), original);
    } else {
        QVERIFY(!QFile::exists(path));
    }
}

void TestQCNetworkFileResumableOffline::testEmpty200CreatesFile()
{
    HttpScriptServer server({HttpScriptServer::response(200, {})});
    QVERIFY(server.start());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QFile target(dir.filePath(QStringLiteral("empty.bin")));
    QCNetworkAccessManager manager;
    QCNetworkResumableDownloadJob job(&manager, server.url(), target.fileName());
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);
    QCOMPARE(job.error(), NetworkError::NoError);
    QVERIFY(target.open(QIODevice::ReadOnly));
    QCOMPARE(target.size(), 0);
}

void TestQCNetworkFileResumableOffline::testRedirectResponseRejected_data()
{
    QTest::addColumn<int>("status");
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<bool>("targetExists");
    QTest::addColumn<bool>("tabSeparator");
    for (const int status : {301, 302, 303, 307, 308}) {
        QTest::addRow("%d-with-body", status)
            << status << QByteArrayLiteral("redirect-page") << true << false;
        QTest::addRow("%d-empty", status) << status << QByteArray() << true << false;
    }
    QTest::newRow("302-empty-no-target") << 302 << QByteArray() << false << false;
    QTest::newRow("302-tab-new-target")
        << 302 << QByteArrayLiteral("redirect-page") << false << true;
    QTest::newRow("302-tab-empty-existing-target") << 302 << QByteArray() << true << true;
}

void TestQCNetworkFileResumableOffline::testRedirectResponseRejected()
{
    QFETCH(int, status);
    QFETCH(QByteArray, body);
    QFETCH(bool, targetExists);
    QFETCH(bool, tabSeparator);
    auto response = HttpScriptServer::response(status, body, "Location: /target\r\n");
    if (tabSeparator) {
        response.headers.replace("HTTP/1.1 ", "HTTP/1.1\t");
    }
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path        = dir.filePath(QStringLiteral("target.bin"));
    const QByteArray original = QByteArrayLiteral("existing-data");
    QFile target(path);
    prepareTarget(target, targetExists, original);
    QVERIFY(!QTest::currentTestFailed());

    QCNetworkAccessManager manager;
    QCNetworkResumableDownloadJob job(&manager, server.url(), path);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);

    QCOMPARE(server.requests().size(), 1);
    QVERIFY(job.reply());
    QCOMPARE(job.reply()->httpStatusCode(), status);
    QCOMPARE(job.reply()->error(), NetworkError::NoError);
    QCOMPARE(job.reply()->diagnosticCurlCode(), std::optional<int>(CURLE_OK));
    QCOMPARE(job.reply()->rawHeader(QByteArrayLiteral("Location")), QByteArrayLiteral("/target"));
    QCOMPARE(job.error(), NetworkError::RedirectNotFollowed);
    QCOMPARE(job.errorString(),
             QStringLiteral("QCNetworkResumableDownloadJob: HTTP %1 redirect was not followed; "
                            "refusing to deliver the response")
                 .arg(status));
    QCOMPARE(job.reply()->bytesAvailable(), body.size());
    QCOMPARE(job.reply()->readAll().value_or(QByteArray()), body);
    verifyTargetUnchanged(target, targetExists, original);
}

void TestQCNetworkFileResumableOffline::testExplicitRedirectStillWritesFinalBody()
{
    const QByteArray payload(2 * kUnreadBodyLimit, 'f');
    HttpScriptServer server({rejectedResponse(302, QByteArray(2 * kUnreadBodyLimit, 'r'), 0),
                             HttpScriptServer::response(200, payload)});
    QVERIFY(server.start());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("target.bin"));
    MiddlewareLifetimeTestSupport::CallbackMiddleware observer;
    QCNetworkAccessManager manager;
    std::optional<QSignalBlocker> blockedSignals;
    // 暂缓消费者通知，让最终 200 真正达到软水位；恢复时仍由 writer 原连接读取。
    observer.created = [&](QCNetworkReply *reply) { blockedSignals.emplace(reply); };
    manager.addMiddleware(&observer);
    QCNetworkRequest request(server.url());
    request.setFollowLocation(true);
    QCNetworkTimeoutConfig timeout;
    timeout.setTotalTimeout(std::nullopt);
    request.setTimeoutConfig(timeout);
    QCOMPARE(request.setBackpressureLimitBytes(16384), QCNetworkConfigUpdateResult::Applied);
    QCNetworkResumableDownloadJob job(&manager, request, path, true);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.reply() && job.reply()->isBackpressureActive(), 3000);
    QCOMPARE(job.reply()->httpStatusCode(), 200);
    QVERIFY(!job.isFinished());
    QVERIFY(job.reply()->bytesAvailable() >= 16384);
    QVERIFY(!QFile::exists(path));
    QSignalSpy flowChanges(job.reply(), &QCNetworkReply::backpressureStateChanged);
    blockedSignals.reset();
    Q_EMIT job.reply()->readyRead();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);

    QCOMPARE(server.requests().size(), 2);
    QCOMPARE(job.reply()->httpStatusCode(), 200);
    QCOMPARE(job.reply()->error(), NetworkError::NoError);
    QCOMPARE(job.error(), NetworkError::NoError);
    QFile target(path);
    QVERIFY(target.open(QIODevice::ReadOnly));
    QCOMPARE(target.readAll(), payload);
    QCOMPARE(job.reply()->bytesAvailable(), qint64(0));
    QVERIFY(!job.reply()->isBackpressureActive());
    QVERIFY(!flowChanges.isEmpty());
    QCOMPARE(flowChanges.constFirst().at(0).toBool(), false);
}

void TestQCNetworkFileResumableOffline::testRedirectTransportErrorTakesPrecedence()
{
    auto response = HttpScriptServer::response(302,
                                               QByteArrayLiteral("short"),
                                               QByteArrayLiteral("Location: /target\r\n"));
    response.headers.replace(QByteArrayLiteral("Content-Length: 5"),
                             QByteArrayLiteral("Content-Length: 10"));
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path        = dir.filePath(QStringLiteral("target.bin"));
    const QByteArray original = QByteArrayLiteral("existing-data");
    QFile target(path);
    QVERIFY(target.open(QIODevice::WriteOnly));
    QCOMPARE(target.write(original), qint64(original.size()));
    target.close();

    QCNetworkAccessManager manager;
    QCNetworkResumableDownloadJob job(&manager, server.url(), path);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);

    QVERIFY(job.reply());
    QCOMPARE(job.reply()->httpStatusCode(), 302);
    QVERIFY(job.reply()->error() != NetworkError::NoError);
    QCOMPARE(job.error(), job.reply()->error());
    QVERIFY(job.error() != NetworkError::RedirectNotFollowed);
    QVERIFY(target.open(QIODevice::ReadOnly));
    QCOMPARE(target.readAll(), original);
}

void TestQCNetworkFileResumableOffline::testRejectedBodyIsBounded_data()
{
    QTest::addColumn<int>("status");
    QTest::addColumn<int>("bodyBytes");
    QTest::addColumn<bool>("targetExists");
    QTest::addColumn<bool>("overwrite");
    QTest::addColumn<int>("framing");
    QTest::newRow("redirect-soft-limit-new") << 302 << 128 * 1024 << false << false << 0;
    QTest::newRow("redirect-soft-limit-append") << 302 << 128 * 1024 << true << false << 0;
    QTest::newRow("redirect-soft-limit-overwrite") << 302 << 128 * 1024 << true << true << 0;
    QTest::newRow("redirect-hard-limit-minus-one")
        << 302 << kUnreadBodyLimit - 1 << true << false << 0;
    QTest::newRow("redirect-hard-limit-exact") << 302 << kUnreadBodyLimit << false << false << 0;
    QTest::newRow("redirect-hard-limit-plus-one-new")
        << 302 << kUnreadBodyLimit + 1 << false << false << 0;
    QTest::newRow("redirect-hard-limit-plus-one-overwrite")
        << 302 << kUnreadBodyLimit + 1 << true << true << 0;
    QTest::newRow("redirect-chunked-overflow-append")
        << 302 << kUnreadBodyLimit + 1 << true << false << 1;
    QTest::newRow("redirect-gzip-decoded-overflow-new")
        << 302 << kUnreadBodyLimit + 1 << false << false << 2;
    QTest::newRow("http-error-page-drained") << 404 << 2 * kUnreadBodyLimit << true << false << 0;
}

void TestQCNetworkFileResumableOffline::testRejectedBodyIsBounded()
{
    QFETCH(int, status);
    QFETCH(int, bodyBytes);
    QFETCH(bool, targetExists);
    QFETCH(bool, overwrite);
    QFETCH(int, framing);
    const QByteArray body(bodyBytes, 'r');
    const auto response = rejectedResponse(status, body, framing);
    QVERIFY2(!response.body.isEmpty(), "测试响应正文编码失败");
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QFile target(dir.filePath(QStringLiteral("target.bin")));
    const QByteArray original = QByteArrayLiteral("existing-data");
    prepareTarget(target, targetExists, original);
    QVERIFY(!QTest::currentTestFailed());
    const auto originalEntries = QDir(dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
    MiddlewareLifetimeTestSupport::CallbackMiddleware observer;
    QCNetworkAccessManager manager;
    bool backpressureActivated = false;
    observer.created           = [&](QCNetworkReply *reply) {
        connect(reply, &QCNetworkReply::backpressureStateChanged, &manager, [&](bool active) {
            backpressureActivated |= active;
        });
    };
    manager.addMiddleware(&observer);
    QCNetworkRequest request(server.url());
    QCNetworkTimeoutConfig timeout;
    timeout.setTotalTimeout(std::nullopt);
    request.setTimeoutConfig(timeout);
    request.setAutoDecompressionEnabled(framing == 2);
    QCOMPARE(request.setBackpressureLimitBytes(16384), QCNetworkConfigUpdateResult::Applied);
    QVERIFY(!request.timeoutConfig().totalTimeout());
    QCNetworkResumableDownloadJob job(&manager, request, target.fileName(), overwrite);
    QSignalSpy finished(&job, &QCNetworkTransferJob::finished);
    job.start();
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 3000);

    QCOMPARE(server.requests().size(), 1);
    QVERIFY(!backpressureActivated);
    verifyBoundedFileReply(job.reply(), status, body);
    QVERIFY(!QTest::currentTestFailed());
    QCOMPARE(job.error(),
             job.reply()->error() == NetworkError::NoError ? NetworkError::RedirectNotFollowed
                                                           : job.reply()->error());
    verifyTargetUnchanged(target, targetExists, original);
    QCOMPARE(QDir(dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), originalEntries);
    QVERIFY(!job.reply()->isBackpressureActive());
}

void TestQCNetworkFileResumableOffline::testEarlyFinishedRangeReply_data()
{
    QTest::addColumn<bool>("shortWrite");
    QTest::addColumn<bool>("restoreFailure");
    QTest::newRow("complete-206") << false << false;
    QTest::newRow("partial-write-failure") << true << false;
    QTest::newRow("partial-write-restore-failure") << true << true;
}

void TestQCNetworkFileResumableOffline::testEarlyFinishedRangeReply()
{
    QFETCH(bool, shortWrite);
    QFETCH(bool, restoreFailure);
    ResumableRangeServer server(32 * 1024);
    QVERIFY(server.start());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("partial.bin"));
    const auto prefix  = server.expectedPayload().left(2048);
    QFile original(path);
    QVERIFY(original.open(QIODevice::WriteOnly));
    QCOMPARE(original.write(prefix), prefix.size());
    original.close();

    EarlyReadMiddleware middleware;
    QCNetworkAccessManager manager;
    manager.addMiddleware(&middleware);
    QCNetworkResumableDownloadJob job(&manager, server.url(QStringLiteral("/range.bin")), path);
    QSignalSpy failed(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finished(&job, &QCNetworkTransferJob::finished);
    const auto restore = setWriteFault(restoreFailure ? QByteArrayLiteral("partial-and-restore")
                                       : shortWrite   ? QByteArrayLiteral("partial")
                                                      : QByteArray());
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);
    QVERIFY(job.reply());
    QCOMPARE(job.reply()->httpStatusCode(), 206);
    QCOMPARE(job.error(), shortWrite ? NetworkError::InvalidRequest : NetworkError::NoError);
    QCOMPARE(failed.size(), shortWrite ? 1 : 0);
    QCOMPARE(finished.size(), 1);
    if (shortWrite) {
        QVERIFY(job.errorString().contains(
            restoreFailure ? QStringLiteral("forced output restore failure")
                           : QStringLiteral("failed to write to the target file")));
    }
    QFile result(path);
    QVERIFY(result.open(QIODevice::ReadOnly));
    const auto bytes   = result.readAll();
    const auto payload = server.expectedPayload();
    if (restoreFailure) {
        QVERIFY(bytes.size() > prefix.size());
        QVERIFY(bytes.size() < payload.size());
        QCOMPARE(bytes, payload.left(bytes.size()));
    } else {
        const auto &expected = shortWrite ? prefix : payload;
        QCOMPARE(bytes.size(), expected.size());
        QCOMPARE(bytes, expected);
    }
}

void TestQCNetworkFileResumableOffline::testFailedReplyDoesNotOpenTarget_data()
{
    QTest::addColumn<bool>("cancelled");
    QTest::addColumn<QString>("fileName");
    QTest::newRow("failed-new-file") << false << QStringLiteral("new.bin");
    QTest::newRow("cancelled-new-file") << true << QStringLiteral("new.bin");
    QTest::newRow("failed-missing-directory") << false << QStringLiteral("missing/new.bin");
    QTest::newRow("cancelled-missing-directory") << true << QStringLiteral("missing/new.bin");
}

void TestQCNetworkFileResumableOffline::testFailedReplyDoesNotOpenTarget()
{
    QFETCH(bool, cancelled);
    QFETCH(QString, fileName);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto path = dir.filePath(fileName);
    FailReplyOnCreatedMiddleware middleware;
    middleware.failure = cancelled ? NetworkError::OperationCancelled
                                   : NetworkError::ConnectionRefused;
    QCNetworkAccessManager manager;
    manager.addMiddleware(&middleware);
    QCNetworkResumableDownloadJob job(&manager,
                                      QUrl(QStringLiteral("http://resumable.test/failed")),
                                      path);
    QSignalSpy failed(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finished(&job, &QCNetworkTransferJob::finished);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 2000);
    QVERIFY(job.reply());
    QCOMPARE(job.error(), middleware.failure);
    QCOMPARE(job.errorString(), job.reply()->errorString());
    QCOMPARE(failed.size(), 1);
    QCOMPARE(finished.size(), 1);
    QVERIFY(!QFile::exists(path));
}

void TestQCNetworkFileResumableOffline::testManagerThreadMismatchFailsBeforeReplyCreation()
{
    QThread workerThread;
    workerThread.start();

    auto *manager = new QCNetworkAccessManager;
    CountingMiddleware middleware;
    manager->addMiddleware(&middleware);
    manager->moveToThread(&workerThread);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    QCNetworkResumableDownloadJob job(manager,
                                      QUrl(QStringLiteral("http://127.0.0.1:1/range.bin")),
                                      dir.filePath(QStringLiteral("target.bin")));
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();

    QCOMPARE(job.reply(), nullptr);
    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(finishedSpy.count(), 0);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QCOMPARE(job.reply(), nullptr);
    QCOMPARE(middleware.requestPreSendCount, 0);
    QCOMPARE(middleware.replyCreatedCount, 0);
    QCOMPARE(middleware.responseReceivedCount, 0);

    manager->deleteLater();
    workerThread.quit();
    QVERIFY(workerThread.wait(1000));
}

void TestQCNetworkFileResumableOffline::testNoEventDispatcherFailsSynchronously()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QString savePath = dir.filePath(QStringLiteral("target.bin"));
    QFile partial(savePath);
    QVERIFY(partial.open(QIODevice::WriteOnly));
    partial.write(QByteArray(4096, 'p'));
    partial.close();

    struct Outcome
    {
        int failedCount    = 0;
        int finishedCount  = 0;
        NetworkError error = NetworkError::NoError;
        QString errorString;
        bool replyIsNull    = false;
        qint64 existingSize = -1;
        bool noSideEffects  = false;
    } outcome;

    std::thread worker([&outcome, savePath]() {
        ResumableSideEffectHarness harness;
        harness.manager.enableRequestScheduler(true);

        QCNetworkResumableDownloadJob job(&harness.manager,
                                          QUrl(QStringLiteral(
                                              "http://127.0.0.1:1/no-event-loop.bin")),
                                          savePath);
        QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
        QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

        job.start();

        outcome.failedCount   = failedSpy.count();
        outcome.finishedCount = finishedSpy.count();
        outcome.error         = job.error();
        outcome.errorString   = job.errorString();
        outcome.replyIsNull   = job.reply() == nullptr;
        outcome.existingSize  = job.existingSize();
        outcome.noSideEffects = harness.middleware.requestPreSendCount == 0
                                && harness.middleware.replyCreatedCount == 0
                                && harness.middleware.responseReceivedCount == 0
                                && harness.cache.lookupCount == 0 && harness.cache.insertCount == 0
                                && harness.queuedSpy.count() == 0
                                && harness.startedSpy.count() == 0;
    });
    worker.join();

    QCOMPARE(outcome.failedCount, 1);
    QCOMPARE(outcome.finishedCount, 1);
    QCOMPARE(outcome.error, NetworkError::InvalidRequest);
    QVERIFY(outcome.errorString.contains(QStringLiteral("event loop")));
    QVERIFY(outcome.replyIsNull);
    QCOMPARE(outcome.existingSize, qint64(0));
    QVERIFY(outcome.noSideEffects);
}

void TestQCNetworkFileResumableOffline::testIfRangeResume_data()
{
    QTest::addColumn<int>("status");
    QTest::addColumn<QByteArray>("responseHeaders");
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<NetworkError>("expectedError");
    QTest::addColumn<QByteArray>("expectedFile");

    const QByteArray sameTag("ETag: \"7\"\r\n");
    QTest::newRow("matching-etag-206")
        << 206 << (sameTag + "Content-Range: bytes 3-5/6\r\n") << QByteArray("def")
        << NetworkError::NoError << QByteArray("abcdef");
    QTest::newRow("changed-etag-200")
        << 200 << QByteArray("ETag: \"8\"\r\n") << QByteArray("NEW123") << NetworkError::NoError
        << QByteArray("NEW123");
    QTest::newRow("complete-length-416")
        << 416 << (sameTag + "Content-Range: bytes */3\r\n") << QByteArray()
        << NetworkError::NoError << QByteArray("abc");
    QTest::newRow("different-length-416") << 416 << (sameTag + "Content-Range: bytes */2\r\n")
                                          << QByteArray() << fromHttpCode(416) << QByteArray("abc");
}

void TestQCNetworkFileResumableOffline::testIfRangeResume()
{
    QFETCH(int, status);
    QFETCH(QByteArray, responseHeaders);
    QFETCH(QByteArray, body);
    QFETCH(NetworkError, expectedError);
    QFETCH(QByteArray, expectedFile);

    HttpScriptServer server({HttpScriptServer::response(status, body, responseHeaders)});
    QVERIFY(server.start());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("partial.bin"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write("abc"), qint64(3));
    file.close();

    QCNetworkAccessManager manager;
    QCNetworkRequest request(server.url());
    request.setRawHeader(QByteArrayLiteral("If-Range"), QByteArrayLiteral("\"7\""));
    QCNetworkResumableDownloadJob job(&manager, request, path);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.isFinished(), 3000);

    QCOMPARE(server.requests().size(), 1);
    const auto wire = server.requests().constFirst().toLower();
    QVERIFY(wire.contains("\r\nrange: bytes=3-\r\n"));
    QVERIFY(wire.contains("\r\nif-range: \"7\"\r\n"));
    QVERIFY(job.reply());
    QCOMPARE(job.reply()->httpStatusCode(), status);
    QCOMPARE(job.error(), expectedError);
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), expectedFile);
}

void TestQCNetworkFileResumableOffline::
    testTreats416MatchingContentRangeAsAlreadyCompleteWithoutErrorSignal()
{
    QCNetworkAccessManager manager;

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const qint64 totalBytes = 64 * 1024;
    ResumableRangeServer server(totalBytes);
    QVERIFY2(server.start(), "Cannot bind local port for resumable offline test server");

    const QString savePath = dir.filePath(QStringLiteral("already-complete.bin"));
    QFile complete(savePath);
    QVERIFY(complete.open(QIODevice::WriteOnly));
    complete.write(server.expectedPayload());
    complete.close();

    QCNetworkResumableDownloadJob job(&manager, server.url(QStringLiteral("/range.bin")), savePath);
    QCOMPARE(job.reply(), nullptr);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.reply() != nullptr, 1000);
    auto *reply = job.reply();
    QVERIFY(reply);

    QSignalSpy errorSpy(reply, &QCNetworkReply::errorOccurred);
    QVERIFY(waitForFinished(reply));
    QVERIFY(job.isFinished());
    QCOMPARE(job.error(), NetworkError::NoError);
    QCOMPARE(errorSpy.count(), 0);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->httpStatusCode(), 416);
    QCOMPARE(reply->rawHeader(QByteArrayLiteral("Content-Range")),
             QByteArray("bytes */" + QByteArray::number(totalBytes)));

    reply->deleteLater();
}

void TestQCNetworkFileResumableOffline::testFailsWhenContentRangeStartDoesNotMatch()
{
    QCNetworkAccessManager manager;

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const qint64 totalBytes = 96 * 1024;
    ResumableRangeServer server(totalBytes);
    server.setPartialResponseMode(ResumableRangeServer::PartialResponseMode::MismatchedRangeStart);
    QVERIFY2(server.start(), "Cannot bind local port for resumable offline test server");

    const QString savePath = dir.filePath(QStringLiteral("mismatched-range.bin"));
    const QByteArray stalePrefix(4096, 'z');
    QFile partial(savePath);
    QVERIFY(partial.open(QIODevice::WriteOnly));
    partial.write(stalePrefix);
    partial.close();

    QCNetworkResumableDownloadJob job(&manager, server.url(QStringLiteral("/range.bin")), savePath);
    QCOMPARE(job.reply(), nullptr);
    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.reply() != nullptr, 1000);
    auto *reply = job.reply();
    QVERIFY(reply);
    QVERIFY(waitForFinished(reply));
    QVERIFY(job.isFinished());
    QCOMPARE(job.error(), NetworkError::InvalidRequest);
    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY(reply->errorString().contains(QStringLiteral("Content-Range.start")));

    QFile finalFile(savePath);
    QVERIFY(finalFile.open(QIODevice::ReadOnly));
    const QByteArray finalData = finalFile.readAll();
    QCOMPARE(finalData, stalePrefix);

    reply->deleteLater();
}

void TestQCNetworkFileResumableOffline::testCancelReleasesWriterOnOwnerThread()
{
    QCOMPARE(Internal::ResumableDownloadWriter::activeInstanceCountForTesting(), 0);

    QCNetworkAccessManager manager;
    QCNetworkMockHandler mock;
    mock.setGlobalDelay(60000);
    const QUrl url(QStringLiteral("http://resumable.test/cancel-writer"));
    mock.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("late-body"));
    QCurl::TestSupport::setMockHandler(manager, &mock);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    QCNetworkResumableDownloadJob job(&manager, url, dir.filePath(QStringLiteral("target.bin")));
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.reply() != nullptr, 1000);
    QCOMPARE(Internal::ResumableDownloadWriter::activeInstanceCountForTesting(), 1);

    QThread *ownerThread = job.thread();
    job.reply()->cancel();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(job.error(), NetworkError::OperationCancelled);
    QCOMPARE(Internal::ResumableDownloadWriter::activeInstanceCountForTesting(), 0);
    QCOMPARE(Internal::ResumableDownloadWriter::lastDestructionThreadForTesting(), ownerThread);

    job.reply()->deleteLater();
}

void TestQCNetworkFileResumableOffline::testJobDestructionReleasesWriterBeforeReplyContinues()
{
    QCOMPARE(Internal::ResumableDownloadWriter::activeInstanceCountForTesting(), 0);

    QCNetworkAccessManager manager;
    QCNetworkMockHandler mock;
    mock.setGlobalDelay(60000);
    const QUrl url(QStringLiteral("http://resumable.test/destroy-writer-owner"));
    mock.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("late-body"));
    QCurl::TestSupport::setMockHandler(manager, &mock);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    auto job = std::make_unique<QCNetworkResumableDownloadJob>(&manager,
                                                               url,
                                                               dir.filePath(
                                                                   QStringLiteral("target.bin")));
    job->start();
    QTRY_VERIFY_WITH_TIMEOUT(job->reply() != nullptr, 1000);
    QCOMPARE(Internal::ResumableDownloadWriter::activeInstanceCountForTesting(), 1);

    QPointer<QCNetworkReply> reply(job->reply());
    QThread *ownerThread = job->thread();
    job.reset();

    QCOMPARE(Internal::ResumableDownloadWriter::activeInstanceCountForTesting(), 0);
    QCOMPARE(Internal::ResumableDownloadWriter::lastDestructionThreadForTesting(), ownerThread);

    QVERIFY(reply);
    reply->cancel();
    reply->deleteLater();
    processQueuedEvents();
    QCOMPARE(Internal::ResumableDownloadWriter::activeInstanceCountForTesting(), 0);
}

void TestQCNetworkFileResumableOffline::testDestroyedReplyBeforeJobFinishedFailsJobOnce()
{
    QCNetworkAccessManager manager;
    QCNetworkMockHandler mock;
    mock.setGlobalDelay(60000);
    const QUrl url(QStringLiteral("http://resumable.test/destroy-before-finished"));
    mock.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("late-body"));
    QCurl::TestSupport::setMockHandler(manager, &mock);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    QCNetworkResumableDownloadJob job(&manager, url, dir.filePath(QStringLiteral("target.bin")));
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();
    QTRY_VERIFY_WITH_TIMEOUT(job.reply() != nullptr, 1000);
    job.reply()->deleteLater();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(job.error(), NetworkError::OperationCancelled);
    QVERIFY(job.errorString().contains(QStringLiteral("reply")));
    QCOMPARE(job.reply(), nullptr);

    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    QCOMPARE(finishedSpy.count(), 1);
    QCOMPARE(failedSpy.count(), 1);
}

void TestQCNetworkFileResumableOffline::
    testDestroyedReplyAfterJobFinishedClearsWeakReferenceWithoutSecondTerminalSignal()
{
    QCNetworkAccessManager manager;

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const qint64 totalBytes = 16 * 1024;
    ResumableRangeServer server(totalBytes);
    QVERIFY2(server.start(), "Cannot bind local port for resumable offline test server");

    const QString savePath = dir.filePath(QStringLiteral("complete.bin"));
    QCNetworkResumableDownloadJob job(&manager, server.url(QStringLiteral("/range.bin")), savePath);
    QSignalSpy failedSpy(&job, &QCNetworkTransferJob::failed);
    QSignalSpy finishedSpy(&job, &QCNetworkTransferJob::finished);

    job.start();
    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 2000);
    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(job.error(), NetworkError::NoError);
    QVERIFY(job.reply() != nullptr);

    job.reply()->deleteLater();
    QTRY_COMPARE_WITH_TIMEOUT(job.reply(), nullptr, 1000);
    QCOMPARE(finishedSpy.count(), 1);
    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(job.error(), NetworkError::NoError);
}

QTEST_MAIN(TestQCNetworkFileResumableOffline)

#include "tst_QCNetworkFileResumableOffline.moc"
