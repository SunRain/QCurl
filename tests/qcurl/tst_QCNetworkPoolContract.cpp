#include "QCNetworkAccessManager.h"
#include "QCNetworkConnectionPoolManager.h"
#include "QCNetworkHttpVersion.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "qcurl_http_script_server.h"

#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QtTest>

#include <limits>

using namespace QCurl;

class PoolWorker final : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY_MOVE(PoolWorker)

public:
    PoolWorker() = default;

    void runBatch(const QUrl &url)
    {
        auto *manager = new QCNetworkAccessManager(this);
        m_remaining   = 3;
        m_errors      = 0;
        for (int i = 0; i < 3; ++i) {
            QCNetworkRequest request(url);
            request.setHttpVersion(QCNetworkHttpVersion::Http1_1);
            auto *reply = manager->get(request);
            connect(reply, &QCNetworkReply::finished, manager, [this, manager, reply]() {
                m_errors += reply->error() != NetworkError::NoError;
                if (--m_remaining == 0) {
                    manager->deleteLater();
                    Q_EMIT done(m_errors);
                }
            });
        }
    }

Q_SIGNALS:
    void done(int errors);

private:
    int m_remaining = 0;
    int m_errors    = 0;
};

class WorkerThread final
{
public:
    WorkerThread()
        : worker(new PoolWorker)
    {
        worker->moveToThread(&thread);
        QObject::connect(&thread, &QThread::finished, worker, &QObject::deleteLater);
        thread.start();
    }

    ~WorkerThread()
    {
        thread.quit();
        thread.wait();
    }

    void runBatch(const QUrl &url)
    {
        QMetaObject::invokeMethod(
            worker, [this, url]() { worker->runBatch(url); }, Qt::QueuedConnection);
    }

    QThread thread;
    PoolWorker *worker;
};

class tst_QCNetworkPoolContract : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY_MOVE(tst_QCNetworkPoolContract)

public:
    tst_QCNetworkPoolContract() = default;

private Q_SLOTS:
    void cleanup();
    void independentThreadsAndClear();
    void changeDuringTransfer();
    void nativeLimitRanges_data();
    void nativeLimitRanges();
    void terminalAccounting_data();
    void terminalAccounting();
    void bytesReceivedUsesCompressedTransferSize();
    void connectionReuseIncludesHttpErrorsAndCallbackCancellation_data();
    void connectionReuseIncludesHttpErrorsAndCallbackCancellation();
};

void tst_QCNetworkPoolContract::cleanup()
{
    QCOMPARE(QCNetworkConnectionPoolManager::instance()->setConfig({}),
             QCNetworkConnectionPoolManager::UpdateResult::Applied);
    QTRY_COMPARE(QCNetworkConnectionPoolManager::instance()->statistics().activeRequests(), 0);
}

void tst_QCNetworkPoolContract::independentThreadsAndClear()
{
    auto response    = HttpScriptServer::response(200, "ok");
    response.delayMs = 80;
    HttpScriptServer server1({response});
    HttpScriptServer server2({response});
    QVERIFY(server1.start());
    QVERIFY(server2.start());
    WorkerThread first;
    WorkerThread second;
    auto *pool = QCNetworkConnectionPoolManager::instance();
    QCNetworkConnectionPoolConfig config;
    config.setMultiMaxTotalConnections(1);
    config.setMultiMaxHostConnections(1);
    QCOMPARE(pool->setConfig(config), QCNetworkConnectionPoolManager::UpdateResult::Applied);
    QList<int> firstDone;
    QList<int> secondDone;
    QList<int> newDone;
    QObject receiver;
    // QSignalSpy 的直连回调会跨线程修改 QList；在本线程的 context 中收集结果。
    connect(first.worker, &PoolWorker::done, &receiver, [&](int errors) { firstDone.append(errors); });
    connect(second.worker, &PoolWorker::done, &receiver, [&](int errors) { secondDone.append(errors); });
    first.runBatch(server1.url());
    second.runBatch(server2.url());
    QTRY_COMPARE(firstDone.size(), 1);
    QTRY_COMPARE(secondDone.size(), 1);
    QCOMPARE(firstDone.at(0), 0);
    QCOMPARE(secondDone.at(0), 0);
    QCOMPARE(server1.peakRequests(), 1);
    QCOMPARE(server2.peakRequests(), 1);
    QCOMPARE(pool->statistics().activeRequests(), 0);

    WorkerThread newlyCreated;
    connect(newlyCreated.worker, &PoolWorker::done, &receiver, [&](int errors) { newDone.append(errors); });
    newlyCreated.runBatch(server1.url());
    QTRY_COMPARE(newDone.size(), 1);
    QCOMPARE(newDone.at(0), 0);
    QCOMPARE(server1.peakRequests(), 1);
    QCOMPARE(pool->setConfig({}), QCNetworkConnectionPoolManager::UpdateResult::Applied);
    first.runBatch(server1.url());
    second.runBatch(server2.url());
    QTRY_COMPARE(firstDone.size(), 2);
    QTRY_COMPARE(secondDone.size(), 2);
    QCOMPARE(firstDone.at(1), 0);
    QCOMPARE(secondDone.at(1), 0);
    QCOMPARE(server1.peakRequests(), 3);
    QCOMPARE(server2.peakRequests(), 3);
}

void tst_QCNetworkPoolContract::changeDuringTransfer()
{
    auto response    = HttpScriptServer::response(200, "ok");
    response.delayMs = 200;
    HttpScriptServer server({response});
    QVERIFY(server.start());
    auto *pool = QCNetworkConnectionPoolManager::instance();
    QCNetworkConnectionPoolConfig config;
    config.setMultiMaxTotalConnections(1);
    QCOMPARE(pool->setConfig(config), QCNetworkConnectionPoolManager::UpdateResult::Applied);
    QCNetworkAccessManager manager;
    auto *first = manager.get(QCNetworkRequest(server.url()));
    QSignalSpy firstDone(first, &QCNetworkReply::finished);
    QTRY_COMPARE(server.activeRequests(), 1);
    QCOMPARE(pool->statistics().activeRequests(), 1);
    pool->resetStatistics();
    QCOMPARE(pool->statistics().activeRequests(), 1);
    QCOMPARE(pool->setConfig({}), QCNetworkConnectionPoolManager::UpdateResult::Applied);
    auto *second = manager.get(QCNetworkRequest(server.url()));
    QSignalSpy secondDone(second, &QCNetworkReply::finished);
    QTRY_COMPARE(server.peakRequests(), 2);
    QTRY_COMPARE(firstDone.size(), 1);
    QTRY_COMPARE(secondDone.size(), 1);
    QCOMPARE(first->error(), NetworkError::NoError);
    QCOMPARE(second->error(), NetworkError::NoError);
    QCOMPARE(pool->statistics().activeRequests(), 0);
    QCOMPARE(pool->statistics().totalRequests(), 2);
}

void tst_QCNetworkPoolContract::nativeLimitRanges_data()
{
    QTest::addColumn<bool>("streams");
    QTest::addColumn<qint64>("value");
    QTest::addColumn<bool>("accepted");
    constexpr qint64 intMax  = std::numeric_limits<int>::max();
    constexpr qint64 uintMax = std::numeric_limits<unsigned int>::max();
    constexpr qint64 longMax = std::numeric_limits<long>::max();
    QTest::newRow("streams-one") << true << qint64(1) << true;
    QTest::newRow("streams-int-max") << true << intMax << true;
    QTest::newRow("streams-zero") << true << qint64(0) << false;
    if (longMax > intMax) {
        QTest::newRow("streams-above-int-max") << true << (intMax + 1) << false;
    }
    QTest::newRow("cache-zero") << false << qint64(0) << true;
    if (longMax >= uintMax) {
        QTest::newRow("cache-uint-max") << false << uintMax << true;
    }
    if (longMax > uintMax) {
        QTest::newRow("cache-above-uint-max") << false << (uintMax + 1) << false;
    }
}

void tst_QCNetworkPoolContract::nativeLimitRanges()
{
    QFETCH(bool, streams);
    QFETCH(qint64, value);
    QFETCH(bool, accepted);
    using Result = QCNetworkConnectionPoolManager::UpdateResult;
    auto *pool   = QCNetworkConnectionPoolManager::instance();
    QCNetworkConnectionPoolConfig previous;
    previous.setMultiMaxTotalConnections(1);
    previous.setMultiMaxConnects(8);
    previous.setMultiMaxConcurrentStreams(4);
    QCOMPARE(pool->setConfig(previous), Result::Applied);

    auto candidate = previous;
    candidate.setMultiMaxTotalConnections(2);
    if (streams) {
        candidate.setMultiMaxConcurrentStreams(static_cast<long>(value));
    } else {
        candidate.setMultiMaxConnects(static_cast<long>(value));
    }
    QCOMPARE(candidate.isValid(), accepted);
    QCOMPARE(pool->setConfig(candidate), accepted ? Result::Applied : Result::InvalidArgument);
    const auto expected = accepted ? candidate : previous;
    const auto actual   = pool->config();
    QCOMPARE(actual.multiMaxTotalConnections(), expected.multiMaxTotalConnections());
    QCOMPARE(actual.multiMaxConnects(), expected.multiMaxConnects());
    QCOMPARE(actual.multiMaxConcurrentStreams(), expected.multiMaxConcurrentStreams());

    auto response    = HttpScriptServer::response(200, "ok");
    response.delayMs = 80;
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    QCNetworkRequest request(server.url());
    request.setHttpVersion(QCNetworkHttpVersion::Http1_1);
    auto *first  = manager.get(request);
    auto *second = manager.get(request);
    QTRY_VERIFY(first->isFinished() && second->isFinished());
    QCOMPARE(first->error(), NetworkError::NoError);
    QCOMPARE(second->error(), NetworkError::NoError);
    QCOMPARE(server.peakRequests(), accepted ? 2 : 1);
}

void tst_QCNetworkPoolContract::terminalAccounting_data()
{
    QTest::addColumn<int>("mode");
    QTest::newRow("success") << 0;
    QTest::newRow("http-error") << 1;
    QTest::newRow("cancel") << 2;
    QTest::newRow("destroy") << 3;
}

void tst_QCNetworkPoolContract::terminalAccounting()
{
    QFETCH(int, mode);
    auto response    = HttpScriptServer::response(mode == 1 ? 503 : 200, "body");
    response.delayMs = mode >= 2 ? 1000 : 0;
    HttpScriptServer server({response});
    QVERIFY(server.start());
    auto *pool = QCNetworkConnectionPoolManager::instance();
    pool->resetStatistics();
    QCNetworkAccessManager manager;
    auto *reply = manager.get(QCNetworkRequest(server.url()));
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    QSignalSpy cancelled(reply, &QCNetworkReply::cancelled);
    QSignalSpy failed(reply, &QCNetworkReply::errorOccurred);
    QTRY_COMPARE(server.requests().size(), 1);
    if (mode == 2) {
        reply->cancel();
    } else if (mode == 3) {
        delete reply;
    }
    if (mode != 3) {
        QTRY_COMPARE(finished.size(), 1);
        const auto expectedError = mode == 0   ? NetworkError::NoError
                                   : mode == 1 ? NetworkError::HttpServiceUnavailable
                                               : NetworkError::OperationCancelled;
        QCOMPARE(reply->error(), expectedError);
        QCOMPARE(reply->state(),
                 mode == 0   ? ReplyState::Finished
                 : mode == 1 ? ReplyState::Error
                             : ReplyState::Cancelled);
        QCOMPARE(cancelled.size(), mode == 2 ? 1 : 0);
        QCOMPARE(failed.size(), mode == 1 ? 1 : 0);
    }
    QCOMPARE(pool->statistics().activeRequests(), 0);
    QCOMPARE(pool->statistics().totalRequests(), 1);
    QCOMPARE(pool->statistics().reusedConnections(), 0);
}

void tst_QCNetworkPoolContract::bytesReceivedUsesCompressedTransferSize()
{
    const QByteArray compressed = QByteArray::fromHex(
        "1f8b08000000000002ffedc181000000008020d6fd2516a90a0000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000006aff"
        "9120c300000100");
    HttpScriptServer server(
        {HttpScriptServer::response(200,
                                    compressed,
                                    QByteArrayLiteral("Content-Encoding: gzip\r\n"))});
    QVERIFY(server.start());

    QCNetworkAccessManager manager;
    QCNetworkRequest request(server.url());
    request.setAutoDecompressionEnabled(true);
    request.setAcceptedEncodings({QStringLiteral("gzip")});
    auto *reply = manager.get(request);
    QList<qint64> receivedSamples;
    QByteArray deliveredBody;
    connect(reply, &QCNetworkReply::readyRead, reply, [reply, &receivedSamples, &deliveredBody]() {
        receivedSamples.append(reply->bytesReceived());
        deliveredBody.append(reply->readAll().value());
    });
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 5000);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(deliveredBody, QByteArray(65536, 'a'));
    QVERIFY(!receivedSamples.isEmpty());
    QVERIFY(std::all_of(receivedSamples.cbegin(), receivedSamples.cend(), [](qint64 bytes) {
        return bytes >= 0 && bytes <= 97;
    }));
    QCOMPARE(reply->bytesReceived(), static_cast<qint64>(compressed.size()));
    QCOMPARE(reply->bytesReceived(), 97);
}

void tst_QCNetworkPoolContract::connectionReuseIncludesHttpErrorsAndCallbackCancellation_data()
{
    QTest::addColumn<int>("cancelStage");
    QTest::newRow("ready-read-cancel") << 0;
    QTest::newRow("headers-only-cancel") << 1;
    QTest::newRow("headers-only-destroy") << 2;
    QTest::newRow("before-target-headers-cancel") << 3;
}

void tst_QCNetworkPoolContract::connectionReuseIncludesHttpErrorsAndCallbackCancellation()
{
    QFETCH(int, cancelStage);
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    int connectionCount = 0;
    int requestCount    = 0;
    connect(&server, &QTcpServer::newConnection, &server, [&]() {
        while (auto *socket = server.nextPendingConnection()) {
            ++connectionCount;
            const auto requestBuffer = QSharedPointer<QByteArray>::create();
            connect(socket, &QTcpSocket::readyRead, &server, [&, socket, requestBuffer]() {
                requestBuffer->append(socket->readAll());
                const qsizetype headerEnd = requestBuffer->indexOf("\r\n\r\n");
                if (headerEnd < 0) {
                    return;
                }
                requestBuffer->remove(0, headerEnd + 4);
                const int index = requestCount++;
                if (index == 4) {
                    if (cancelStage == 3) {
                        return;
                    }
                    socket->write(
                        QByteArrayLiteral("HTTP/1.1 200 Response\r\nContent-Length: 10\r\n"
                                          "Connection: keep-alive\r\n\r\n"));
                    if (cancelStage != 0) {
                        return;
                    }
                    socket->write(QByteArrayLiteral("first"));
                    QTimer::singleShot(300, socket, [socket]() {
                        socket->write(QByteArrayLiteral("later"));
                    });
                    return;
                }
                const int status = index == 2 ? 404 : 200;
                socket->write(QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(status)
                              + QByteArrayLiteral(" Response\r\nContent-Length: 2\r\n"
                                                  "Connection: keep-alive\r\n\r\nok"));
            });
        }
    });

    auto *pool = QCNetworkConnectionPoolManager::instance();
    pool->resetStatistics();
    QCNetworkAccessManager manager;
    QCNetworkRequest request(
        QUrl(QStringLiteral("http://127.0.0.1:%1/test").arg(server.serverPort())));
    request.setHttpVersion(QCNetworkHttpVersion::Http1_1);
    for (int expectedStatus : {200, 200, 404, 200}) {
        auto *reply = manager.get(request);
        QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 5000);
        QCOMPARE(reply->httpStatusCode(), expectedStatus);
        QCOMPARE(reply->error() == NetworkError::NoError, expectedStatus == 200);
    }
    auto *cancelled         = manager.get(request);
    qint64 bytesAtCancel    = -1;
    qint64 bufferedAtCancel = -1;
    connect(cancelled,
            &QCNetworkReply::readyRead,
            cancelled,
            [cancelled, &bytesAtCancel, &bufferedAtCancel]() {
                bytesAtCancel    = cancelled->bytesReceived();
                bufferedAtCancel = cancelled->bytesAvailable();
                cancelled->cancel();
            });
    if (cancelStage != 0) {
        QTRY_COMPARE_WITH_TIMEOUT(requestCount, 5, 5000);
        if (cancelStage != 3) {
            QTRY_VERIFY_WITH_TIMEOUT(cancelled->rawHeaderData().endsWith("\r\n\r\n"), 5000);
            QCOMPARE(cancelled->httpStatusCode(), 200);
        }
        QCOMPARE(cancelled->bytesAvailable(), 0);
        QCOMPARE(bytesAtCancel, qint64(-1));
        if (cancelStage == 2) {
            delete cancelled;
            cancelled = nullptr;
        } else {
            cancelled->cancel();
        }
    }
    if (cancelled) {
        QTRY_VERIFY_WITH_TIMEOUT(cancelled->isFinished(), 5000);
        QCOMPARE(cancelled->error(), NetworkError::OperationCancelled);
        QCOMPARE(bytesAtCancel, cancelStage == 0 ? qint64(5) : qint64(-1));
        QCOMPARE(bufferedAtCancel, cancelStage == 0 ? qint64(5) : qint64(-1));
    }
    QCOMPARE(connectionCount, 1);
    QCOMPARE(requestCount, 5);
    QCOMPARE(pool->statistics().totalRequests(), 5);
    QCOMPARE(pool->statistics().reusedConnections(), cancelStage == 3 ? 3 : 4);
    QCOMPARE(pool->statistics().activeRequests(), 0);

    auto *next = manager.get(request);
    QTRY_VERIFY_WITH_TIMEOUT(next->isFinished(), 5000);
    QCOMPARE(next->error(), NetworkError::NoError);
    QCOMPARE(connectionCount, 2);
    QCOMPARE(requestCount, 6);
    QCOMPARE(pool->statistics().totalRequests(), 6);
    QCOMPARE(pool->statistics().reusedConnections(), cancelStage == 3 ? 3 : 4);
    QCOMPARE(pool->statistics().activeRequests(), 0);
}

QTEST_GUILESS_MAIN(tst_QCNetworkPoolContract)
#include "tst_QCNetworkPoolContract.moc"
