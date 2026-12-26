/**
 * @file tst_QCNetworkStreamUpload.cpp
 * @brief manager-level raw-body 请求体来源契约与分支覆盖测试
 *
 * 约束：
 * - 仅使用本进程内的 QTcpServer（listen 端口 0），不依赖外网/本地 httpbin。
 * - 端口绑定失败时使用 QSKIP（避免在受限环境阻断 ctest）。
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkCancelToken.h"
#include "QCNetworkError.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkRetryPolicy.h"

#include <QBuffer>
#include <QEventLoop>
#include <QHash>
#include <QHostAddress>
#include <QPointer>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QtTest/QtTest>

#include <atomic>
#include <chrono>
#include <memory>

using namespace QCurl;

namespace {

class UploadEchoServer final : public QObject
{
    Q_OBJECT

public:
    struct RequestRecord
    {
        QByteArray method;
        QByteArray path;
        QByteArray body;
    };

    explicit UploadEchoServer(QObject *parent = nullptr)
        : QObject(parent)
    {
        QObject::connect(&m_server, &QTcpServer::newConnection, this, [this]() {
            while (m_server.hasPendingConnections()) {
                QTcpSocket *socket = m_server.nextPendingConnection();
                if (!socket) {
                    continue;
                }
                handleSocket(socket);
            }
        });
    }

    bool start() { return m_server.listen(QHostAddress::LocalHost, 0); }

    QUrl url(const QString &path) const
    {
        return QUrl(QStringLiteral("http://127.0.0.1:%1%2").arg(m_server.serverPort()).arg(path));
    }

    bool requestHandled() const { return m_requestHandled; }
    int requestCount() const { return m_requests.size(); }
    RequestRecord request(int index) const
    {
        if (m_requests.isEmpty()) {
            return {};
        }
        if (index < 0) {
            index = requestCount() - 1;
        }
        if (index >= requestCount()) {
            return {};
        }
        return m_requests.at(index);
    }

    QByteArray method() const { return request(-1).method; }
    QByteArray path() const { return request(-1).path; }
    QByteArray body() const { return request(-1).body; }

    void setRespondEnabled(bool enabled) { m_respondEnabled = enabled; }
    void setReadBodyEnabled(bool enabled) { m_readBodyEnabled = enabled; }

private:
    struct ConnState
    {
        QByteArray recvBuf;
        int headerEnd         = -1;
        qint64 contentLength  = 0;
        bool hasContentLength = false;
        bool continueSent     = false;
        bool requestRecorded  = false;
        QByteArray method;
        QByteArray path;
    };

    static QByteArray normalizePath(QByteArray path)
    {
        const int q = path.indexOf('?');
        if (q >= 0) {
            path = path.left(q);
        }
        return path;
    }

    void handleSocket(QTcpSocket *socket)
    {
        QPointer<QTcpSocket> safeSocket(socket);
        socket->setParent(this);
        QObject::connect(socket, &QTcpSocket::readyRead, this, [this, safeSocket]() {
            if (!safeSocket) {
                return;
            }

            ConnState &state = m_states[safeSocket];

            // hang 模式：已解析头后不再读取 socket，形成 backpressure（避免测试依赖时序）
            if (state.headerEnd >= 0 && state.requestRecorded && !m_readBodyEnabled) {
                return;
            }

            state.recvBuf.append(safeSocket->readAll());

            if (state.headerEnd < 0) {
                state.headerEnd = state.recvBuf.indexOf("\r\n\r\n");
                if (state.headerEnd < 0) {
                    return;
                }

                const QByteArray headerBlock  = state.recvBuf.left(state.headerEnd);
                const QList<QByteArray> lines = headerBlock.split('\n');
                if (!lines.isEmpty()) {
                    const QList<QByteArray> parts = lines[0].trimmed().split(' ');
                    if (parts.size() >= 2) {
                        state.method = parts[0].trimmed();
                        state.path   = parts[1].trimmed();
                    }
                }

                bool expectContinue = false;
                for (int i = 1; i < lines.size(); ++i) {
                    const QByteArray line  = lines[i].trimmed();
                    const QByteArray lower = line.toLower();
                    if (lower.startsWith("content-length:")) {
                        const QByteArray v  = line.mid(static_cast<int>(
                                                           QByteArray("Content-Length:").size()))
                                                  .trimmed();
                        bool ok             = false;
                        const qint64 parsed = v.toLongLong(&ok);
                        if (ok && parsed >= 0) {
                            state.contentLength    = parsed;
                            state.hasContentLength = true;
                        }
                    } else if (lower.startsWith("expect:") && lower.contains("100-continue")) {
                        expectContinue = true;
                    }
                }

                if (expectContinue && !state.continueSent) {
                    state.continueSent = true;
                    safeSocket->write("HTTP/1.1 100 Continue\r\n\r\n");
                    safeSocket->flush();
                }

                // hang 模式：只解析头，不继续读取 body，不响应
                if (!m_readBodyEnabled) {
                    m_requestHandled = true;
                    m_requests.append(RequestRecord{state.method, state.path, QByteArray()});
                    state.requestRecorded = true;
                    return;
                }
            }

            if (!state.hasContentLength) {
                return;
            }

            const int bodyOffset = state.headerEnd + 4;
            const int need       = bodyOffset + static_cast<int>(state.contentLength);
            if (state.recvBuf.size() < need) {
                return;
            }

            const QByteArray body = state.recvBuf.mid(bodyOffset, state.contentLength);
            if (!state.requestRecorded) {
                m_requests.append(RequestRecord{state.method, state.path, body});
                state.requestRecorded = true;
                m_requestHandled      = true;
            }

            if (!m_respondEnabled) {
                return;
            }

            const QByteArray path = normalizePath(state.path);
            if (path == QByteArrayLiteral("/redir_307_put")
                || path == QByteArrayLiteral("/redir_307_post")) {
                const QByteArray location = (path.endsWith(QByteArrayLiteral("_put"))
                                                 ? QByteArrayLiteral("/echo_put")
                                                 : QByteArrayLiteral("/echo_post"));
                const QByteArray resp     = "HTTP/1.1 307 Temporary Redirect\r\n"
                                            "Location: "
                                            + location
                                            + "\r\n"
                                              "Content-Length: 0\r\n"
                                              "Connection: close\r\n"
                                              "\r\n";
                safeSocket->write(resp);
                safeSocket->flush();
                safeSocket->disconnectFromHost();
                return;
            }

            if (path == QByteArrayLiteral("/retry_pre_seek")) {
                safeSocket->write("HTTP/1.1 503 Service Unavailable\r\n"
                                  "Content-Length: 0\r\n"
                                  "Connection: close\r\n\r\n");
                safeSocket->flush();
                safeSocket->disconnectFromHost();
                return;
            }

            const QByteArray resp = "HTTP/1.1 200 OK\r\n"
                                    "Content-Type: application/octet-stream\r\n"
                                    "Content-Length: "
                                    + QByteArray::number(body.size())
                                    + "\r\n"
                                      "Connection: close\r\n"
                                      "\r\n"
                                    + body;

            safeSocket->write(resp);
            safeSocket->flush();
            safeSocket->disconnectFromHost();
        });
        QObject::connect(socket, &QObject::destroyed, this, [this, socket]() {
            m_states.remove(socket);
        });
    }

    QTcpServer m_server;
    bool m_requestHandled = false;
    QHash<QTcpSocket *, ConnState> m_states;
    QVector<RequestRecord> m_requests;
    bool m_respondEnabled  = true;
    bool m_readBodyEnabled = true;
};

class SequentialUploadDevice final : public QIODevice
{
    Q_OBJECT

public:
    explicit SequentialUploadDevice(QByteArray data, QObject *parent = nullptr)
        : QIODevice(parent)
        , m_data(std::move(data))
    {}

    bool isSequential() const override { return true; }

    bool open(OpenMode mode) override { return QIODevice::open(mode); }

protected:
    qint64 readData(char *data, qint64 maxlen) override
    {
        if (m_pos >= m_data.size()) {
            return 0;
        }
        const qint64 n = qMin<qint64>(maxlen, m_data.size() - m_pos);
        memcpy(data, m_data.constData() + m_pos, static_cast<size_t>(n));
        m_pos += static_cast<int>(n);
        return n;
    }

    qint64 writeData(const char *, qint64) override { return -1; }

private:
    QByteArray m_data;
    int m_pos = 0;
};

class WaitingUploadDevice final : public QIODevice
{
public:
    WaitingUploadDevice() { open(QIODevice::ReadOnly); }
    bool isSequential() const override { return true; }
    bool atEnd() const override { return m_complete && bytesAvailable() == 0; }
    qint64 bytesAvailable() const override { return m_data.size() + QIODevice::bytesAvailable(); }
    void supply(const QByteArray &data)
    {
        m_data += data;
        m_complete = true;
        Q_EMIT readyRead();
    }
    int reads = 0;

protected:
    qint64 readData(char *data, qint64 maximum) override
    {
        ++reads;
        const auto count = qMin(maximum, qint64(m_data.size()));
        memcpy(data, m_data.constData(), size_t(count));
        m_data.remove(0, count);
        return count;
    }
    qint64 writeData(const char *, qint64) override { return -1; }

private:
    QByteArray m_data;
    bool m_complete = false;
};

class ReadFailUploadDevice final : public QIODevice
{
    Q_OBJECT

public:
    explicit ReadFailUploadDevice(QString error, QObject *parent = nullptr)
        : QIODevice(parent)
        , m_error(std::move(error))
    {}

    bool isSequential() const override { return true; }

protected:
    qint64 readData(char *, qint64) override
    {
        setErrorString(m_error);
        return -1;
    }

    qint64 writeData(const char *, qint64) override { return -1; }

private:
    QString m_error;
};

class CountingBuffer final : public QBuffer
{
    Q_OBJECT

public:
    explicit CountingBuffer(const QByteArray &data, QObject *parent = nullptr)
        : QBuffer(parent)
    {
        setData(data);
        open(QIODevice::ReadOnly);
    }

    void setMaxChunkBytes(qint64 bytes) { m_maxChunkBytes = bytes; }

    int readCalls() const { return m_readCalls; }
    qint64 bytesReadTotal() const { return m_bytesReadTotal; }

protected:
    qint64 readData(char *data, qint64 maxlen) override
    {
        ++m_readCalls;

        qint64 cap = maxlen;
        if (m_maxChunkBytes > 0) {
            cap = qMin(m_maxChunkBytes, maxlen);
        }

        const qint64 n = QBuffer::readData(data, cap);
        if (n > 0) {
            m_bytesReadTotal += n;
        }
        return n;
    }

private:
    int m_readCalls         = 0;
    qint64 m_bytesReadTotal = 0;
    qint64 m_maxChunkBytes  = 0;
};

class SeekFailBuffer final : public QBuffer
{
    Q_OBJECT

public:
    explicit SeekFailBuffer(const QByteArray &data, QObject *parent = nullptr)
        : QBuffer(parent)
    {
        setData(data);
        open(QIODevice::ReadOnly);
    }

    bool seek(qint64 pos) override
    {
        Q_UNUSED(pos);
        setErrorString(QStringLiteral("seek denied"));
        return false;
    }
};

class DeletingSeekBuffer final : public QBuffer
{
    Q_OBJECT

public:
    DeletingSeekBuffer(const QByteArray &data, bool seekSucceeds, QObject *parent)
        : QBuffer(parent)
        , m_seekSucceeds(seekSucceeds)
    {
        setData(data);
        open(QIODevice::ReadOnly);
    }

    void deleteReplyOnSeek(QCNetworkReply *reply) { m_replyToDelete = reply; }

    bool seek(qint64 pos) override
    {
        if (!m_replyToDelete) {
            return QBuffer::seek(pos);
        }
        const bool result = m_seekSucceeds && QBuffer::seek(pos);
        delete m_replyToDelete.data();
        return result;
    }

private:
    Q_DISABLE_COPY_MOVE(DeletingSeekBuffer)

    QPointer<QCNetworkReply> m_replyToDelete;
    bool m_seekSucceeds;
};

class ObservedUploadBuffer final : public QBuffer
{
public:
    explicit ObservedUploadBuffer(const QByteArray &data, QObject *parent = nullptr)
        : QBuffer(parent)
    {
        setData(data);
    }

    int metadataProbeCount() const { return m_metadataProbeCount.load(); }
    int crossThreadMetadataProbeCount() const { return m_crossThreadMetadataProbeCount.load(); }

    bool isSequential() const override
    {
        recordMetadataProbe();
        return QBuffer::isSequential();
    }

    qint64 pos() const override
    {
        recordMetadataProbe();
        return QBuffer::pos();
    }

    qint64 size() const override
    {
        recordMetadataProbe();
        return QBuffer::size();
    }

private:
    void recordMetadataProbe() const
    {
        ++m_metadataProbeCount;
        if (QThread::currentThread() != thread()) {
            ++m_crossThreadMetadataProbeCount;
        }
    }

    mutable std::atomic<int> m_metadataProbeCount{0};
    mutable std::atomic<int> m_crossThreadMetadataProbeCount{0};
};

auto startUploadWorker(QThread &worker, QObject *context)
{
    context->moveToThread(&worker);
    QObject::connect(&worker, &QThread::finished, context, &QObject::deleteLater);
    worker.start();
    return qScopeGuard([&worker] {
        worker.quit();
        if (!worker.wait(2000)) {
            worker.wait();
            QFAIL("上传测试线程未按时退出");
        }
    });
}

static bool waitForFinished(QCNetworkReply *reply, int timeoutMs = 20000)
{
    if (!reply) {
        return false;
    }
    QSignalSpy spy(reply, &QCNetworkReply::finished);
    if (reply->isFinished()) {
        return true;
    }
    return spy.wait(timeoutMs);
}

} // namespace

class TestQCNetworkStreamUpload : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testSeekablePutEchoAndOwnershipPreserved();
    void testSeekablePostEchoAndOwnershipPreserved();

    void testUploadDeviceThreadMismatchFailsFast();
    void testDeviceOverloadFromNonOwnerThreadFailsBeforeDeviceProbe();
    void testNonSeekableFollowLocationFailsFast();
    void testNonSeekableRetryPolicyFailsFast();
    void testSeekableRetryPreSeekFailureIsDiagnosable();
    void testRetryPreSeekSynchronousDelete_data();
    void testRetryPreSeekSynchronousDelete();
    void testSeekableFollowLocationSeekFailureIsDiagnosable();

    void testUploadDeviceCloseDuringTransferFails();
    void testUploadDeviceDestroyedDuringTransferFails();
    void testUploadDeviceReadFailureFails();
    void testCancelStopsFurtherDeviceReads();
    void testTokenDestructionClearsUploadPause();
    void testSourceReadyWhileAnnouncingPause_data();
    void testSourceReadyWhileAnnouncingPause();
};

void TestQCNetworkStreamUpload::testSourceReadyWhileAnnouncingPause_data()
{
    QTest::addColumn<int>("mode");
    QTest::newRow("synchronous") << 0;
    QTest::newRow("queued") << 1;
    QTest::newRow("cancel-before-resume") << 2;
}

void TestQCNetworkStreamUpload::testSourceReadyWhileAnnouncingPause()
{
    QFETCH(int, mode);
    UploadEchoServer server;
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    WaitingUploadDevice source;
    const QByteArray payload(32768, 'w');
    QCNetworkRequest request(server.url("/echo_put"));
    request.setFollowLocation(false);
    request.setTimeout(std::chrono::milliseconds(1500));
    auto *reply       = manager.put(request, &source, payload.size());
    int paused        = 0;
    int readsOnCancel = -1;
    QObject callbackContext;
    connect(reply, &QCNetworkReply::uploadSendPausedChanged, &callbackContext, [&](bool active) {
        if (!active) {
            return;
        }
        ++paused;
        if (mode == 1) {
            QTimer::singleShot(0, &callbackContext, [&] { source.supply(payload); });
        } else {
            source.supply(payload);
            if (mode == 2) {
                reply->cancel();
                readsOnCancel = source.reads;
            }
        }
    });
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait(3000));
    QCOMPARE(done.size(), 1);
    QCOMPARE(paused, 1);
    if (mode == 2) {
        QCOMPARE(reply->error(), NetworkError::OperationCancelled);
        QTest::qWait(30);
        QCOMPARE(source.reads, readsOnCancel);
    } else {
        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(server.body(), payload);
        QCOMPARE(reply->readAll().value(), payload);
    }
    reply->deleteLater();
}

/// @brief token 析构取消上传等待，立即停止读源，延迟通知 pause 退出及完成。
void TestQCNetworkStreamUpload::testTokenDestructionClearsUploadPause()
{
    UploadEchoServer server;
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    WaitingUploadDevice source;
    const QByteArray payload(32768, 'w');
    QCNetworkRequest request(server.url("/echo_put"));
    request.setFollowLocation(false);
    request.setTimeout(std::chrono::milliseconds(1500));
    auto *reply = manager.put(request, &source, payload.size());
    auto token  = std::make_unique<QCNetworkCancelToken>();
    QCOMPARE(token->attach(reply), QCNetworkCancelToken::AttachResult::Attached);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QSignalSpy pauseChanges(reply, &QCNetworkReply::uploadSendPausedChanged);
    int readsOnCancel = -1;
    QObject callbackContext;
    connect(reply, &QCNetworkReply::uploadSendPausedChanged, &callbackContext, [&](bool active) {
        if (!active) {
            return;
        }
        source.supply(payload);
        token.reset();
        QVERIFY(!reply->isUploadSendPaused());
        QCOMPARE(reply->error(), NetworkError::OperationCancelled);
        QCOMPARE(pauseChanges.size(), 1);
        QCOMPARE(done.size(), 0);
        readsOnCancel = source.reads;
    });
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 3000);
    QCOMPARE(pauseChanges.size(), 2);
    QVERIFY(!pauseChanges.last().at(0).toBool());
    QTest::qWait(30);
    QCOMPARE(source.reads, readsOnCancel);
    QCOMPARE(done.size(), 1);
}

void TestQCNetworkStreamUpload::testSeekablePutEchoAndOwnershipPreserved()
{
    UploadEchoServer server;
    QVERIFY2(server.start(), "Cannot bind local port for stream upload test server");

    QCNetworkAccessManager manager;

    QByteArray payload(64 * 1024, 'p');
    QBuffer buffer;
    buffer.setData(payload);
    QVERIFY(buffer.open(QIODevice::ReadOnly));

    QCNetworkRequest request(server.url(QStringLiteral("/echo_put")));
    request.setConnectTimeout(std::chrono::milliseconds(2000));
    request.setTimeout(std::chrono::milliseconds(8000));

    QCNetworkReply *reply = manager.put(request, &buffer, payload.size());
    QVERIFY(reply);
    QVERIFY(waitForFinished(reply, 20000));

    QCOMPARE(reply->error(), NetworkError::NoError);
    QVERIFY(server.requestHandled());
    QCOMPARE(server.method(), QByteArrayLiteral("PUT"));
    QCOMPARE(server.body(), payload);

    const auto dataOpt = reply->readAll();
    QVERIFY(dataOpt.has_value());
    QCOMPARE(*dataOpt, payload);

    QVERIFY(buffer.isOpen());
    QVERIFY(buffer.seek(0));
    QCOMPARE(buffer.readAll(), payload);

    reply->deleteLater();
}

void TestQCNetworkStreamUpload::testSeekablePostEchoAndOwnershipPreserved()
{
    UploadEchoServer server;
    QVERIFY2(server.start(), "Cannot bind local port for stream upload test server");

    QCNetworkAccessManager manager;

    QByteArray payload(32 * 1024, 'q');
    QBuffer buffer;
    buffer.setData(payload);
    QVERIFY(buffer.open(QIODevice::ReadOnly));

    QCNetworkRequest request(server.url(QStringLiteral("/echo_post")));
    request.setConnectTimeout(std::chrono::milliseconds(2000));
    request.setTimeout(std::chrono::milliseconds(8000));

    QCNetworkReply *reply = manager.post(request, &buffer, payload.size());
    QVERIFY(reply);
    QVERIFY(waitForFinished(reply, 20000));

    QCOMPARE(reply->error(), NetworkError::NoError);
    QVERIFY(server.requestHandled());
    QCOMPARE(server.method(), QByteArrayLiteral("POST"));
    QCOMPARE(server.body(), payload);

    const auto dataOpt = reply->readAll();
    QVERIFY(dataOpt.has_value());
    QCOMPARE(*dataOpt, payload);

    QVERIFY(buffer.isOpen());
    QVERIFY(buffer.seek(0));
    QCOMPARE(buffer.readAll(), payload);

    reply->deleteLater();
}

void TestQCNetworkStreamUpload::testUploadDeviceThreadMismatchFailsFast()
{
    QByteArray payload(1024, 't');
    ObservedUploadBuffer *device = nullptr;
    QThread worker;
    auto *ctx           = new QObject;
    const auto shutdown = startUploadWorker(worker, ctx);
    QVERIFY(QMetaObject::invokeMethod(
        ctx,
        [&] { device = new ObservedUploadBuffer(payload, ctx); },
        Qt::BlockingQueuedConnection));

    QVERIFY(device != nullptr);
    QPointer<ObservedUploadBuffer> safeDevice(device);
    QCOMPARE(device->thread(), &worker);

    QCNetworkAccessManager manager;
    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:1/")));
    request.setFollowLocation(false);
    QCNetworkReply *reply = manager.put(request, device, payload.size());
    QVERIFY(reply);

    const NetworkError error                = reply->error();
    const QString errorString               = reply->errorString();
    const int metadataProbeCount            = device->metadataProbeCount();
    const int crossThreadMetadataProbeCount = device->crossThreadMetadataProbeCount();

    reply->deleteLater();

    device->deleteLater();
    QTRY_VERIFY_WITH_TIMEOUT(!safeDevice, 2000);

    QCOMPARE(error, NetworkError::InvalidRequest);
    QVERIFY2(errorString.contains(QStringLiteral("different threads")),
             "thread mismatch should be diagnosable");
    QCOMPARE(metadataProbeCount, 0);
    QCOMPARE(crossThreadMetadataProbeCount, 0);
}

void TestQCNetworkStreamUpload::testDeviceOverloadFromNonOwnerThreadFailsBeforeDeviceProbe()
{
    const QByteArray payload(1024, 'o');
    ObservedUploadBuffer device(payload);
    QVERIFY(device.open(QIODevice::ReadOnly));
    QCNetworkAccessManager *manager = nullptr;
    QThread worker;
    auto *ctx           = new QObject;
    const auto shutdown = startUploadWorker(worker, ctx);
    QVERIFY(QMetaObject::invokeMethod(
        ctx, [&] { manager = new QCNetworkAccessManager(ctx); }, Qt::BlockingQueuedConnection));
    QVERIFY(manager != nullptr);
    QCOMPARE(manager->thread(), &worker);

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:1/")));
    request.setFollowLocation(false);

    QCNetworkReply *reply = manager->put(request, &device, payload.size());
    QVERIFY(reply);
    const NetworkError error                = reply->error();
    const QString errorString               = reply->errorString();
    const int metadataProbeCount            = device.metadataProbeCount();
    const int crossThreadMetadataProbeCount = device.crossThreadMetadataProbeCount();

    if (reply->thread() == QThread::currentThread()) {
        reply->deleteLater();
    } else {
        QMetaObject::invokeMethod(reply, &QObject::deleteLater, Qt::QueuedConnection);
    }

    QCOMPARE(error, NetworkError::InvalidRequest);
    QVERIFY2(errorString.contains(QStringLiteral("owner thread")),
             "non-owner manager call should be rejected at the public API boundary");
    QCOMPARE(metadataProbeCount, 0);
    QCOMPARE(crossThreadMetadataProbeCount, 0);
}

void TestQCNetworkStreamUpload::testNonSeekableFollowLocationFailsFast()
{
    UploadEchoServer server;
    QVERIFY2(server.start(), "Cannot bind local port for stream upload test server");

    QCNetworkAccessManager manager;

    QByteArray payload(4096, 'n');
    SequentialUploadDevice device(payload);
    QVERIFY(device.open(QIODevice::ReadOnly));

    // 该用例验证 307 要求重放 body 时，顺序设备应明确失败。
    QCNetworkRequest request(server.url(QStringLiteral("/redir_307_put")));
    request.setFollowLocation(true);
    request.setConnectTimeout(std::chrono::milliseconds(2000));
    request.setTimeout(std::chrono::milliseconds(20000));

    QCNetworkReply *reply = manager.put(request, &device, payload.size());
    QVERIFY(reply);
    QVERIFY(waitForFinished(reply, 20000));

    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY2(reply->errorString().contains(QStringLiteral("replay the body")),
             "error should mention body replay");
    QVERIFY2(reply->errorString().contains(QStringLiteral("seek")),
             "error should mention seek/rewind");
    QCOMPARE(server.requestCount(), 1);
    QCOMPARE(server.request(0).path, QByteArrayLiteral("/redir_307_put"));

    reply->deleteLater();
}

void TestQCNetworkStreamUpload::testNonSeekableRetryPolicyFailsFast()
{
    QCNetworkAccessManager manager;

    QByteArray payload(4096, 'r');
    SequentialUploadDevice device(payload);
    QVERIFY(device.open(QIODevice::ReadOnly));

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:1/")));
    request.setFollowLocation(false); // 避免被“自动重定向”约束抢先命中
    QCNetworkRetryPolicy policy;
    QCOMPARE(QCNetworkRetryPolicy::tryCreate(1, std::chrono::milliseconds(1), 2.0, &policy),
             QCNetworkRetryPolicy::UpdateResult::Applied);
    QCOMPARE(policy.setRetryMethodPolicy(QCNetworkRetryMethodPolicy::AllowExplicitIdempotencyKey),
             QCNetworkRetryPolicy::UpdateResult::Applied);
    request.setRawHeader(QByteArrayLiteral("Idempotency-Key"), QByteArrayLiteral("stream-1"));
    request.setRetryPolicy(policy);
    QCNetworkReply *reply = manager.put(request, &device, payload.size());
    QVERIFY(reply);

    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY2(reply->errorString().contains(QStringLiteral("automatic retries")),
             "non-seekable body with retryPolicy must fail fast");

    reply->deleteLater();
}

void TestQCNetworkStreamUpload::testSeekableRetryPreSeekFailureIsDiagnosable()
{
    QCNetworkAccessManager manager;

    QByteArray payload(4096, 's');
    SeekFailBuffer buffer(payload, this);

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:1/")));
    request.setFollowLocation(false);
    QCNetworkRetryPolicy policy;
    QCOMPARE(QCNetworkRetryPolicy::tryCreate(1, std::chrono::milliseconds(1), 2.0, &policy),
             QCNetworkRetryPolicy::UpdateResult::Applied);
    QCOMPARE(policy.setRetryMethodPolicy(QCNetworkRetryMethodPolicy::AllowExplicitIdempotencyKey),
             QCNetworkRetryPolicy::UpdateResult::Applied);
    request.setRawHeader(QByteArrayLiteral("Idempotency-Key"), QByteArrayLiteral("seek-fail-1"));
    request.setRetryPolicy(policy);
    request.setConnectTimeout(std::chrono::milliseconds(1000));
    request.setTimeout(std::chrono::milliseconds(5000));

    QCNetworkReply *reply = manager.put(request, &buffer, payload.size());
    QVERIFY(reply);
    QVERIFY(waitForFinished(reply, 20000));

    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY2(reply->errorString().contains(QStringLiteral("retry")),
             "pre-seek failure should mention retry");
    QVERIFY2(reply->errorString().contains(QStringLiteral("body replay")),
             "pre-seek failure should mention body replay");
    QVERIFY2(reply->errorString().contains(QStringLiteral("seek")),
             "pre-seek failure should mention seek/rewind");

    reply->deleteLater();
}

void TestQCNetworkStreamUpload::testRetryPreSeekSynchronousDelete_data()
{
    QTest::addColumn<bool>("seekSucceeds");
    QTest::newRow("seek-fails") << false;
    QTest::newRow("seek-succeeds") << true;
}

void TestQCNetworkStreamUpload::testRetryPreSeekSynchronousDelete()
{
    QFETCH(bool, seekSucceeds);
    UploadEchoServer server;
    QVERIFY2(server.start(), "Cannot bind local port for stream upload test server");
    QCNetworkAccessManager manager;
    const QByteArray payload(4096, 's');
    DeletingSeekBuffer buffer(payload, seekSucceeds, this);
    QCNetworkRequest request(server.url(QStringLiteral("/retry_pre_seek")));
    request.setFollowLocation(false);
    QCNetworkRetryPolicy policy;
    QCOMPARE(QCNetworkRetryPolicy::tryCreate(1, std::chrono::milliseconds(1), 1.0, &policy),
             QCNetworkRetryPolicy::UpdateResult::Applied);
    QCOMPARE(policy.setRetryMethodPolicy(QCNetworkRetryMethodPolicy::AllowExplicitIdempotencyKey),
             QCNetworkRetryPolicy::UpdateResult::Applied);
    request.setRawHeader(QByteArrayLiteral("Idempotency-Key"), QByteArrayLiteral("delete-on-seek"));
    request.setRetryPolicy(policy);
    QPointer<QCNetworkReply> reply(manager.put(request, &buffer, payload.size()));
    QVERIFY(reply);
    QSignalSpy attempts(reply.data(), &QCNetworkReply::retryAttempt);
    QSignalSpy errors(reply.data(), &QCNetworkReply::errorOccurred);
    QSignalSpy finished(reply.data(), &QCNetworkReply::finished);
    QSignalSpy destroyed(reply.data(), &QObject::destroyed);
    // 首轮实际上传完成后才武装删除，确保命中回调外的重试预回卷。
    connect(reply.data(), &QCNetworkReply::retryAttempt, this, [&]() {
        buffer.deleteReplyOnSeek(reply.data());
    });
    QTRY_VERIFY_WITH_TIMEOUT(reply.isNull(), 3000);
    QCOMPARE(attempts.size(), 1);
    QCOMPARE(destroyed.size(), 1);
    QCOMPARE(errors.size(), 0);
    QCOMPARE(finished.size(), 0);
    QTest::qWait(20);
    QCOMPARE(server.requestCount(), 1);
    QCOMPARE(server.body(), payload);
    QVERIFY(buffer.isOpen());
}

void TestQCNetworkStreamUpload::testSeekableFollowLocationSeekFailureIsDiagnosable()
{
    UploadEchoServer server;
    QVERIFY2(server.start(), "Cannot bind local port for stream upload test server");

    QCNetworkAccessManager manager;

    QByteArray payload(4096, 'f');
    SeekFailBuffer buffer(payload, this);

    QCNetworkRequest request(server.url(QStringLiteral("/redir_307_put")));
    request.setFollowLocation(true);
    request.setConnectTimeout(std::chrono::milliseconds(2000));
    request.setTimeout(std::chrono::milliseconds(15000));

    QCNetworkReply *reply = manager.put(request, &buffer, payload.size());
    QVERIFY(reply);
    QVERIFY(waitForFinished(reply, 20000));

    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY2(reply->errorString().contains(QStringLiteral("replay the body")),
             "seek failure should mention body replay");
    QVERIFY2(reply->errorString().contains(QStringLiteral("seek")),
             "seek failure should mention seek/rewind");
    QCOMPARE(server.requestCount(), 1);
    QCOMPARE(server.request(0).path, QByteArrayLiteral("/redir_307_put"));

    reply->deleteLater();
}

void TestQCNetworkStreamUpload::testUploadDeviceCloseDuringTransferFails()
{
    UploadEchoServer server;
    QVERIFY2(server.start(), "Cannot bind local port for stream upload test server");

    QCNetworkAccessManager manager;

    QByteArray payload(512 * 1024, 'c');
    auto *buffer = new CountingBuffer(payload, this);
    buffer->setMaxChunkBytes(1024);

    QCNetworkRequest request(server.url(QStringLiteral("/close_during_upload")));
    request.setFollowLocation(false);
    request.setConnectTimeout(std::chrono::milliseconds(2000));
    request.setTimeout(std::chrono::milliseconds(15000));

    QCNetworkReply *reply = manager.put(request, buffer, payload.size());
    QVERIFY(reply);

    bool closed = false;
    QObject::connect(reply,
                     &QCNetworkReply::uploadProgress,
                     this,
                     [&](qint64 sent, qint64 /*total*/) {
                         if (!closed && sent > 0) {
                             closed = true;
                             buffer->close();
                         }
                     });

    QVERIFY(waitForFinished(reply, 20000));
    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY2(reply->errorString().contains(QStringLiteral("no longer readable")),
             "closing device during upload should be diagnosable");

    reply->deleteLater();
}

void TestQCNetworkStreamUpload::testUploadDeviceDestroyedDuringTransferFails()
{
    UploadEchoServer server;
    QVERIFY2(server.start(), "Cannot bind local port for stream upload test server");

    QCNetworkAccessManager manager;

    QByteArray payload(512 * 1024, 'd');
    auto *buffer = new CountingBuffer(payload, this);
    buffer->setMaxChunkBytes(1024);
    QPointer<CountingBuffer> safeBuffer(buffer);

    QCNetworkRequest request(server.url(QStringLiteral("/destroy_during_upload")));
    request.setFollowLocation(false);
    request.setConnectTimeout(std::chrono::milliseconds(2000));
    request.setTimeout(std::chrono::milliseconds(15000));

    QCNetworkReply *reply = manager.put(request, buffer, payload.size());
    QVERIFY(reply);

    bool destroyed = false;
    QObject::connect(reply,
                     &QCNetworkReply::uploadProgress,
                     this,
                     [&](qint64 sent, qint64 /*total*/) {
                         if (!destroyed && sent > 0 && safeBuffer) {
                             destroyed = true;
                             safeBuffer->deleteLater();
                         }
                     });

    QVERIFY(waitForFinished(reply, 20000));
    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY2(reply->errorString().contains(QStringLiteral("was destroyed")),
             "destroying device during upload should be diagnosable");
    QVERIFY(!safeBuffer);

    reply->deleteLater();
}

void TestQCNetworkStreamUpload::testUploadDeviceReadFailureFails()
{
    UploadEchoServer server;
    QVERIFY2(server.start(), "Cannot bind local port for stream upload test server");

    QCNetworkAccessManager manager;

    ReadFailUploadDevice device(QStringLiteral("boom"));
    QVERIFY(device.open(QIODevice::ReadOnly));

    QCNetworkRequest request(server.url(QStringLiteral("/read_fail")));
    request.setFollowLocation(false);
    request.setConnectTimeout(std::chrono::milliseconds(2000));
    request.setTimeout(std::chrono::milliseconds(15000));

    QCNetworkReply *reply = manager.put(request, &device, 4096);
    QVERIFY(reply);
    QVERIFY(waitForFinished(reply, 20000));

    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY2(reply->errorString().contains(QStringLiteral("read failed")),
             "read failure should be diagnosable");
    QVERIFY2(reply->errorString().contains(QStringLiteral("boom")),
             "should include device errorString");

    reply->deleteLater();
}

void TestQCNetworkStreamUpload::testCancelStopsFurtherDeviceReads()
{
    UploadEchoServer server;
    QVERIFY2(server.start(), "Cannot bind local port for stream upload test server");

    // hang：不读 body、不响应 → 形成 backpressure，便于触发 cancel
    server.setReadBodyEnabled(false);
    server.setRespondEnabled(false);

    QCNetworkAccessManager manager;

    QByteArray payload(1024 * 1024, 'x');
    auto *buffer = new CountingBuffer(payload, this);
    buffer->setMaxChunkBytes(1024);

    QCNetworkRequest request(server.url(QStringLiteral("/hang")));
    request.setFollowLocation(false);
    request.setConnectTimeout(std::chrono::milliseconds(2000));
    request.setTimeout(std::chrono::milliseconds(30000));

    QCNetworkReply *reply = manager.put(request, buffer, payload.size());
    QVERIFY(reply);

    QTRY_VERIFY_WITH_TIMEOUT(buffer->readCalls() > 0, 2000);

    const int readsBefore    = buffer->readCalls();
    const qint64 bytesBefore = buffer->bytesReadTotal();

    reply->cancel();
    QCOMPARE(reply->state(), ReplyState::Cancelled);
    QCOMPARE(reply->error(), NetworkError::OperationCancelled);

    // 观察取消后的短窗口，确认 token 移除生效后不会继续读取 device。
    // 这里不是完成条件等待；真正终态仍由 waitForFinished() 断言。
    QTest::qWait(200);
    QCOMPARE(buffer->readCalls(), readsBefore);
    QCOMPARE(buffer->bytesReadTotal(), bytesBefore);

    QVERIFY(waitForFinished(reply, 20000));

    reply->deleteLater();
}

QTEST_MAIN(TestQCNetworkStreamUpload)
#include "tst_QCNetworkStreamUpload.moc"
