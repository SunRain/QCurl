/**
 * @file tst_QCNetworkReply.cpp
 * @brief QCNetworkReply 单元测试
 *
 * 测试覆盖：
 * - 构造函数和基本属性
 * - 等待式异步请求（GET/POST）
 * - 异步请求（GET/POST/HEAD）
 * - 状态转换（Idle→Running→Finished/Error）
 * - 数据访问（readAll/rawHeaders）
 * - 错误处理（无效URL、超时、网络错误）
 * - 信号发射（finished/error/progress）
 */

#include "QCCurlMultiManager.h"
#include "QCNetworkAccessManager.h"
#include "QCNetworkError.h"
#include "QCNetworkMockHandler.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkSchedulerPolicy.h"
#include "private/QCNetworkReplyExecution_p.h"
#include "private/QCNetworkReplyFlowControl_p.h"
#include "qcnetwork_managed_reply_wait_helper.h"
#include "qcnetwork_mock_test_support.h"
#include "qcurl_http_script_server.h"
#include "test_httpbin_env.h"
#include "test_wait_utils.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaMethod>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QtTest/QtTest>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <thread>

using namespace QCurl;

class TestQCNetworkReply : public QObject
{
    Q_OBJECT

public:
    TestQCNetworkReply() = default;

private:
    Q_DISABLE_COPY_MOVE(TestQCNetworkReply)

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    // ========== 构造函数测试 ==========
    void testConstructor();
    void testConstructorWithDifferentMethods();

    // ========== 等待式异步请求测试 ==========
    void testWaitedAsyncGetRequest();
    void testWaitedAsyncPostRequest();
    void testWaitedAsyncHeadRequest();
    void testWaitedAsyncInvalidUrl();

    // ========== 异步请求测试 ==========
    void testAsyncGetRequest();
    void testAsyncPostRequest();
    void testAsyncDeleteWithBody();
    void testExpect100ContinueTimeoutIgnoredOnGet();
    void testAsyncHeadRequest();
    void testAsyncMultipleRequests();

    // ========== 状态转换测试 ==========
    void testStateTransitionIdleToFinished();
    void testStateTransitionIdleToError();
    void testStateCancellation();
    void testAsyncMockChaosPauseResume();
    void testAsyncMockChaosCancel();
    void testAsyncMockChaosDeleteLater();
    void testAsyncMockSynchronousDeleteDuringReadyRead();
    void testAsyncMockSynchronousDeleteParentDuringReadyRead();
    void testRealMultiReplyDeleteLaterDuringCallback();
    void testPauseFlowControlOwnerThreadContract();
    void testPauseNativeTransactions_data();
    void testPauseNativeTransactions();
    void testResumeReadyReadCanPauseAgain_data();
    void testResumeReadyReadCanPauseAgain();
    void testWaitedAsyncPauseResumeNoOp();
    void testAsyncTransferPauseResumeCrossThread();
    void testAsyncDownloadBackpressure();
    void testAsyncStreamingUploadPauseResume();

    // ========== 数据访问测试 ==========
    void testReadAll();
    void testReadAllWaitedAsyncBody();
    void testReadAllDrainsFinishedBuffer();
    void testReadAllEmptyBodyRepeatable();
    void testRawHeaders();
    void testBytesAvailable();

    // ========== 错误处理测试 ==========
    void testInvalidUrl();
    void testNetworkError();
    void testHttpError404();
    void testErrorString();

    // ========== 信号测试 ==========
    void testFinishedSignal();
    void testErrorSignal();
    void testProgressSignal();
    void testStateChangedSignal();
    void testTerminalSignalsSynchronousDeleteStopFollowUp();

private:
    QCNetworkAccessManager *m_manager = nullptr;
    bool m_isHttpbinReachable         = false;
    QString m_httpbinBaseUrl;

    // 辅助方法
    bool waitForSignal(QObject *obj, const QMetaMethod &signal, int timeout = 5000);
    QCNetworkReply *sendManagedReply(HttpMethod method,
                                     const QCNetworkRequest &request,
                                     const QByteArray &body = QByteArray());
    QCNetworkSchedulerPolicy blockScheduler(bool &originalEnabled);
    void restoreScheduler(const QCNetworkSchedulerPolicy &originalConfig, bool originalEnabled);
};

namespace {

QString sanitizeEvidenceToken(QString value)
{
    value.replace(QStringLiteral("::"), QStringLiteral("_"));

    for (QChar &ch : value) {
        if (ch.isLetterOrNumber() || ch == QLatin1Char('_') || ch == QLatin1Char('-')) {
            continue;
        }
        ch = QLatin1Char('_');
    }

    value.remove(QLatin1Char(' '));
    return value;
}

QString dciEvidenceRoot()
{
    const QString outDir = qEnvironmentVariable("QCURL_LC_OUT_DIR");
    if (!outDir.isEmpty()) {
        return QDir(outDir).absolutePath();
    }

    return QDir(QCoreApplication::applicationDirPath())
        .absoluteFilePath(QStringLiteral("../test-artifacts"));
}

class DciEvidenceRecorder
{
public:
    DciEvidenceRecorder(QString caseName, QString streamSuffix = QString(), int seed = -1)
        : m_caseName(sanitizeEvidenceToken(caseName))
        , m_streamId(m_caseName)
        , m_seed(seed)
    {
        if (!streamSuffix.isEmpty()) {
            m_streamId += QStringLiteral(":%1").arg(sanitizeEvidenceToken(streamSuffix));
        }
    }

    void addEvent(const QString &event, QJsonObject extra = {})
    {
        extra.insert(QStringLiteral("schema"), QStringLiteral("qcurl-uce/dci-evidence@v1"));
        extra.insert(QStringLiteral("case"), m_caseName);
        extra.insert(QStringLiteral("stream"), m_streamId);
        extra.insert(QStringLiteral("event"), event);
        extra.insert(QStringLiteral("seq"), m_nextSeq++);
        if (m_seed >= 0) {
            extra.insert(QStringLiteral("seed"), m_seed);
        }
        m_rows.append(extra);
    }

    void flush() const
    {
        if (m_rows.isEmpty()) {
            return;
        }

        const QString root = dciEvidenceRoot();
        QDir dir(root);
        if (!dir.exists() && !QDir().mkpath(root)) {
            const auto message = QStringLiteral(
                                     "DciEvidenceRecorder: failed to create artifact root: %1")
                                     .arg(root);
            QTest::qFail(qPrintable(message), __FILE__, __LINE__);
            return;
        }

        const QString fileName = QStringLiteral("dci_evidence_%1_%2_%3.jsonl")
                                     .arg(sanitizeEvidenceToken(m_caseName))
                                     .arg(sanitizeEvidenceToken(m_streamId))
                                     .arg(QDateTime::currentMSecsSinceEpoch());
        QFile file(dir.absoluteFilePath(fileName));
        const auto fail = [&file](QStringView step) {
            const auto message = QStringLiteral("DciEvidenceRecorder: failed to %1: %2 (%3)")
                                     .arg(step, file.fileName(), file.errorString());
            QTest::qFail(qPrintable(message), __FILE__, __LINE__);
        };
        if (!file.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
            return fail(u"open evidence file");
        }

        for (const QJsonObject &row : m_rows) {
            const auto json = QJsonDocument(row).toJson(QJsonDocument::Compact);
            if (file.write(json) != json.size()) {
                return fail(u"write evidence row");
            }
            if (file.write("\n", 1) != 1) {
                return fail(u"write evidence newline");
            }
        }
        // close() 不返回缓冲区写入结果，必须先检查显式刷新。
        if (!file.flush()) {
            return fail(u"flush evidence file");
        }
        file.close();
        if (file.error() != QFileDevice::NoError) {
            fail(u"close evidence file");
        }
    }

private:
    QString m_caseName;
    QString m_streamId;
    int m_seed    = -1;
    int m_nextSeq = 1;
    QList<QJsonObject> m_rows;
};

QJsonObject timelineTransferMetrics(const QCNetworkReply *reply,
                                    qint64 bytesWrittenTotal,
                                    qint64 chunkLen = -1)
{
    QJsonObject metrics;
    if (reply) {
        metrics.insert(QStringLiteral("bytes_received_total"), reply->bytesReceived());
        metrics.insert(QStringLiteral("bytes_delivered_total"), bytesWrittenTotal);
    }
    if (bytesWrittenTotal >= 0) {
        metrics.insert(QStringLiteral("bytes_written_total"), bytesWrittenTotal);
    }
    if (chunkLen >= 0) {
        metrics.insert(QStringLiteral("chunk_len"), chunkLen);
    }
    return metrics;
}

int envIntOrDefault(const char *name, int fallback)
{
    bool ok         = false;
    const int value = qEnvironmentVariableIntValue(name, &ok);
    return ok ? value : fallback;
}

} // namespace

// ============================================================================
// 辅助方法实现
// ============================================================================

bool TestQCNetworkReply::waitForSignal(QObject *obj, const QMetaMethod &signal, int timeout)
{
    if (!obj) {
        return false;
    }

    // 抗竞态：若信号已发射（例如 finished 极快到达），QSignalSpy 后置创建会产生假阴性。
    if (auto *reply = qobject_cast<QCNetworkReply *>(obj)) {
        if (signal == QMetaMethod::fromSignal(&QCNetworkReply::finished)) {
            if (reply->isFinished()) {
                return true;
            }
        }
    }

    QSignalSpy spy(obj, signal);
    return TestWaitUtils::waitForSpyCount(spy, 1, timeout);
}

QCNetworkReply *TestQCNetworkReply::sendManagedReply(HttpMethod method,
                                                     const QCNetworkRequest &request,
                                                     const QByteArray &body)
{
    switch (method) {
        case HttpMethod::Head:
            return m_manager->head(request);
        case HttpMethod::Get:
            return m_manager->get(request);
        case HttpMethod::Post:
            return m_manager->post(request, body);
        case HttpMethod::Put:
            return m_manager->put(request, body);
        case HttpMethod::Delete:
            return body.isEmpty()
                       ? m_manager->deleteResource(request)
                       : m_manager->sendCustomRequest(request, QByteArrayLiteral("DELETE"), body);
        case HttpMethod::Patch:
            return m_manager->patch(request, body);
        case HttpMethod::Custom:
            return nullptr;
        default:
            return nullptr;
    }
}

QCNetworkSchedulerPolicy TestQCNetworkReply::blockScheduler(bool &originalEnabled)
{
    originalEnabled           = m_manager->isSchedulerEnabled();
    const auto originalPolicy = m_manager->schedulerPolicy();
    auto blockedPolicy        = originalPolicy;
    blockedPolicy.setMaxConcurrentRequests(1);
    m_manager->enableRequestScheduler(true);
    const bool applied = m_manager->setSchedulerPolicy(blockedPolicy);
    Q_ASSERT(applied);
    // 使用合法配额和本地 httpbin 占位请求，不以非法零配额替代产品路径。
    m_manager->get(QCNetworkRequest(QUrl(m_httpbinBaseUrl + QStringLiteral("/delay/10"))));
    return originalPolicy;
}

void TestQCNetworkReply::restoreScheduler(const QCNetworkSchedulerPolicy &originalConfig,
                                          bool originalEnabled)
{
    for (const auto &lane : m_manager->schedulerPolicy().registeredLanes()) {
        const auto cancelled = m_manager->cancelLaneRequests(
            lane, QCNetworkAccessManager::SchedulerCancelScope::PendingAndRunning);
        Q_ASSERT(cancelled.isSuccess());
    }
    QCoreApplication::processEvents();
    const bool applied = m_manager->setSchedulerPolicy(originalConfig);
    Q_ASSERT(applied);
    m_manager->enableRequestScheduler(originalEnabled);
}

// ============================================================================
// 测试初始化
// ============================================================================

void TestQCNetworkReply::initTestCase()
{
    m_manager = new QCNetworkAccessManager(this);

    m_httpbinBaseUrl = TestEnv::httpbinBaseUrl();
    QVERIFY2(!m_httpbinBaseUrl.isEmpty(), qPrintable(TestEnv::httpbinMissingReason()));
    qDebug() << "httpbin 服务地址:" << m_httpbinBaseUrl;

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/status/200"));
    request.setConnectTimeout(std::chrono::milliseconds(1000));
    request.setTimeout(std::chrono::milliseconds(3000));

    QCNetworkReply *reply = m_manager->get(request);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY2(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 4000),
             qPrintable(
                 TestEnv::httpbinUnavailableReason(m_httpbinBaseUrl,
                                                   QStringLiteral("health check timed out"))));
    QVERIFY2(reply->error() == NetworkError::NoError,
             qPrintable(TestEnv::httpbinUnavailableReason(m_httpbinBaseUrl, reply->errorString())));
    m_isHttpbinReachable = true;
    reply->deleteLater();
}

void TestQCNetworkReply::cleanupTestCase()
{
    m_manager = nullptr;
}

void TestQCNetworkReply::init()
{
    // 每个测试前执行
}

void TestQCNetworkReply::cleanup()
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
}

// ============================================================================
// 构造函数测试
// ============================================================================

void TestQCNetworkReply::testConstructor()
{
    bool originalSchedulerEnabled = false;
    const auto originalConfig     = blockScheduler(originalSchedulerEnabled);
    const auto cleanup            = qScopeGuard(
        [&]() { restoreScheduler(originalConfig, originalSchedulerEnabled); });

    QCNetworkRequest request(QUrl(QStringLiteral("http://example.com/get")));
    auto *reply = sendManagedReply(HttpMethod::Get, request);

    QVERIFY(reply != nullptr);
    QCOMPARE(reply->state(), ReplyState::Idle);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->url(), request.url());
    QCOMPARE(reply->method(), HttpMethod::Get);
    QVERIFY(!reply->isRunning());
    QVERIFY(!reply->isFinished());

    reply->deleteLater();
}

void TestQCNetworkReply::testConstructorWithDifferentMethods()
{
    bool originalSchedulerEnabled = false;
    const auto originalConfig     = blockScheduler(originalSchedulerEnabled);
    const auto cleanup            = qScopeGuard(
        [&]() { restoreScheduler(originalConfig, originalSchedulerEnabled); });

    QCNetworkRequest request(QUrl(QStringLiteral("http://example.com/post")));

    auto *replyHead   = sendManagedReply(HttpMethod::Head, request);
    auto *replyGet    = sendManagedReply(HttpMethod::Get, request);
    auto *replyPost   = sendManagedReply(HttpMethod::Post, request, QByteArrayLiteral("test data"));
    auto *replyPut    = sendManagedReply(HttpMethod::Put, request, QByteArray());
    auto *replyDelete = sendManagedReply(HttpMethod::Delete, request);
    auto *replyPatch  = sendManagedReply(HttpMethod::Patch, request, QByteArray());

    QVERIFY(replyHead != nullptr);
    QVERIFY(replyGet != nullptr);
    QVERIFY(replyPost != nullptr);
    QVERIFY(replyPut != nullptr);
    QVERIFY(replyDelete != nullptr);
    QVERIFY(replyPatch != nullptr);

    QCOMPARE(replyHead->state(), ReplyState::Idle);
    QCOMPARE(replyGet->state(), ReplyState::Idle);
    QCOMPARE(replyPost->state(), ReplyState::Idle);
    QCOMPARE(replyPut->state(), ReplyState::Idle);
    QCOMPARE(replyDelete->state(), ReplyState::Idle);
    QCOMPARE(replyPatch->state(), ReplyState::Idle);

    QCOMPARE(replyHead->method(), HttpMethod::Head);
    QCOMPARE(replyGet->method(), HttpMethod::Get);
    QCOMPARE(replyPost->method(), HttpMethod::Post);
    QCOMPARE(replyPut->method(), HttpMethod::Put);
    QCOMPARE(replyDelete->method(), HttpMethod::Delete);
    QCOMPARE(replyPatch->method(), HttpMethod::Patch);

    replyHead->deleteLater();
    replyGet->deleteLater();
    replyPost->deleteLater();
    replyPut->deleteLater();
    replyDelete->deleteLater();
    replyPatch->deleteLater();
}

// ============================================================================
// 等待式异步请求测试
// ============================================================================

void TestQCNetworkReply::testWaitedAsyncGetRequest()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);

    QVERIFY(reply != nullptr);
    QVERIFY(reply->isFinished());
    QCOMPARE(reply->error(), NetworkError::NoError);

    auto data = reply->readAll();
    QVERIFY(data.has_value());
    QVERIFY(data->size() > 0);

    qDebug() << "Async GET downloaded:" << data->size() << "bytes";
    reply->deleteLater();
}

void TestQCNetworkReply::testWaitedAsyncPostRequest()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/post"));
    QByteArray postData = "{\"test\": \"data\"}";

    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager,
                                                        request,
                                                        HttpMethod::Post,
                                                        postData);

    QVERIFY(reply != nullptr);
    QVERIFY(reply->isFinished());
    QCOMPARE(reply->error(), NetworkError::NoError);

    auto data = reply->readAll();
    QVERIFY(data.has_value());
    QVERIFY(data->contains("test")); // 验证服务器回显了我们的数据

    reply->deleteLater();
}

void TestQCNetworkReply::testWaitedAsyncHeadRequest()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    request.setConnectTimeout(std::chrono::milliseconds(1000));
    request.setTimeout(std::chrono::milliseconds(3000));

    auto *reply = m_manager->head(request);
    QVERIFY(reply != nullptr);
    TestSupport::waitForManagedTestReply(reply);
    QVERIFY(reply->isFinished());
    QCOMPARE(reply->error(), NetworkError::NoError);

    // HEAD 请求应该没有 body
    auto data = reply->readAll();
    QVERIFY(!data.has_value() || data->isEmpty());

    // 但应该有 headers
    auto headers = reply->rawHeaders();
    QVERIFY(headers.size() > 0);
    reply->deleteLater();
}

void TestQCNetworkReply::testWaitedAsyncInvalidUrl()
{
    // 无效 URL 用例关注错误语义，不依赖 transport 细节。

    // 使用 RFC 保留域名（.invalid）避免 DNS 劫持/搜索建议导致的语义漂移
    QCNetworkRequest request(QUrl("http://this-host-does-not-exist-12345.invalid"));
    // 避免在网络受限/DNS 异常环境下长时间阻塞导致用例超时
    request.setConnectTimeout(std::chrono::milliseconds(1000));
    request.setTimeout(std::chrono::milliseconds(3000));
    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);

    QVERIFY(reply != nullptr);
    QVERIFY(reply->isFinished());
    QVERIFY(reply->error() != NetworkError::NoError);
    QVERIFY(isCurlError(reply->error())); // 应该是 curl 错误

    // 错误路径应提供可诊断的错误消息。
    QString errorStr = reply->errorString();
    QVERIFY(!errorStr.isEmpty());

    qDebug() << "Invalid URL error:" << errorStr;
    reply->deleteLater();
}

// ============================================================================
// 异步请求测试
// ============================================================================

void TestQCNetworkReply::testAsyncGetRequest()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = m_manager->get(request);

    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);

    QVERIFY(reply != nullptr);
    // 异步请求自动启动，状态应该是 Running 而非 Idle
    QVERIFY(reply->state() == ReplyState::Idle || reply->state() == ReplyState::Running);

    // 异步 GET 在慢网络环境下保留更宽松的等待窗口。
    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 30000));
    QCOMPARE(finishedSpy.count(), 1);

    QVERIFY(reply->isFinished());
    QCOMPARE(reply->error(), NetworkError::NoError);

    auto data = reply->readAll();
    QVERIFY(data.has_value());
    QVERIFY(data->size() > 0);

    qDebug() << "Async GET downloaded:" << data->size() << "bytes";
    reply->deleteLater();
}

void TestQCNetworkReply::testAsyncPostRequest()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/post"));
    QByteArray postData = "{\"async\": \"test\"}";

    auto *reply = m_manager->post(request, postData);

    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));

    QVERIFY(reply->isFinished());
    QCOMPARE(reply->error(), NetworkError::NoError);

    auto data = reply->readAll();
    QVERIFY(data.has_value());
    QVERIFY(data->contains("async"));

    reply->deleteLater();
}

void TestQCNetworkReply::testAsyncDeleteWithBody()
{
    const QByteArray body = QByteArrayLiteral("delete-body=test&x=1");

    QTcpServer server;
    QVERIFY2(server.listen(QHostAddress::LocalHost, 0),
             "Cannot bind local port for test HTTP server");
    const quint16 port = server.serverPort();

    QByteArray recvBuf;
    QByteArray receivedMethod;
    QByteArray receivedPath;
    QByteArray receivedBody;
    qint64 receivedContentLength = -1;
    bool requestHandled          = false;
    bool continueSent            = false;

    QPointer<QTcpSocket> clientSocket;

    auto tryHandleRequest = [&]() {
        if (!clientSocket) {
            return;
        }

        recvBuf.append(clientSocket->readAll());
        const int headerEnd = recvBuf.indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            return;
        }

        const QByteArray headerBytes  = recvBuf.left(headerEnd);
        const QList<QByteArray> lines = headerBytes.split('\n');
        if (lines.isEmpty()) {
            return;
        }

        const QList<QByteArray> requestLineParts = lines[0].trimmed().split(' ');
        if (requestLineParts.size() >= 2) {
            receivedMethod = requestLineParts[0].trimmed();
            receivedPath   = requestLineParts[1].trimmed();
        }

        qint64 contentLength  = 0;
        bool hasContentLength = false;
        bool expectContinue   = false;
        for (int i = 1; i < lines.size(); ++i) {
            const QByteArray line  = lines[i].trimmed();
            const QByteArray lower = line.toLower();
            if (lower.startsWith("content-length:")) {
                const QByteArray v
                    = line.mid(static_cast<int>(QByteArray("Content-Length:").size())).trimmed();
                bool ok             = false;
                const qint64 parsed = v.toLongLong(&ok);
                if (ok && parsed >= 0) {
                    contentLength    = parsed;
                    hasContentLength = true;
                }
            } else if (lower.startsWith("expect:") && lower.contains("100-continue")) {
                expectContinue = true;
            }
        }

        if (expectContinue && !continueSent) {
            continueSent = true;
            clientSocket->write("HTTP/1.1 100 Continue\r\n\r\n");
            clientSocket->flush();
        }

        if (!hasContentLength) {
            return;
        }

        const int bodyOffset = headerEnd + 4;
        const int need       = bodyOffset + static_cast<int>(contentLength);
        if (recvBuf.size() < need) {
            return;
        }

        receivedBody          = recvBuf.mid(bodyOffset, contentLength);
        receivedContentLength = contentLength;
        requestHandled        = true;

        const QByteArray resp = "HTTP/1.1 200 OK\r\n"
                                "Content-Type: application/octet-stream\r\n"
                                "Content-Length: "
                                + QByteArray::number(receivedBody.size())
                                + "\r\n"
                                  "Connection: close\r\n"
                                  "\r\n"
                                + receivedBody;

        clientSocket->write(resp);
        clientSocket->flush();
        clientSocket->disconnectFromHost();
    };

    connect(&server, &QTcpServer::newConnection, this, [&]() {
        clientSocket = server.nextPendingConnection();
        QVERIFY(clientSocket);
        connect(clientSocket, &QTcpSocket::readyRead, this, tryHandleRequest);
        tryHandleRequest();
    });

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:%1/echo").arg(port)));
    request.setConnectTimeout(std::chrono::milliseconds(2000));
    request.setTimeout(std::chrono::milliseconds(5000));

    auto *reply = m_manager->sendCustomRequest(request, QByteArrayLiteral("DELETE"), body);
    QVERIFY(reply != nullptr);

    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 5000));

    QCOMPARE(reply->error(), NetworkError::NoError);
    const auto dataOpt = reply->readAll();
    QVERIFY(dataOpt.has_value());
    QCOMPARE(*dataOpt, body);

    QVERIFY(requestHandled);
    QCOMPARE(receivedMethod, QByteArrayLiteral("DELETE"));
    QCOMPARE(receivedBody, body);
    QCOMPARE(receivedContentLength, static_cast<qint64>(body.size()));

    reply->deleteLater();
}

void TestQCNetworkReply::testExpect100ContinueTimeoutIgnoredOnGet()
{
    QTcpServer server;
    QVERIFY2(server.listen(QHostAddress::LocalHost, 0),
             "Cannot bind local port for test HTTP server");
    const quint16 port = server.serverPort();

    QByteArray recvBuf;
    QPointer<QTcpSocket> clientSocket;

    auto tryHandleRequest = [&]() {
        if (!clientSocket) {
            return;
        }

        recvBuf.append(clientSocket->readAll());
        const int headerEnd = recvBuf.indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            return;
        }

        const QByteArray resp = "HTTP/1.1 200 OK\r\n"
                                "Content-Length: 0\r\n"
                                "Connection: close\r\n"
                                "\r\n";

        clientSocket->write(resp);
        clientSocket->flush();
        clientSocket->disconnectFromHost();
    };

    connect(&server, &QTcpServer::newConnection, this, [&]() {
        clientSocket = server.nextPendingConnection();
        QVERIFY(clientSocket);
        connect(clientSocket, &QTcpSocket::readyRead, this, tryHandleRequest);
        connect(clientSocket, &QTcpSocket::disconnected, clientSocket, &QTcpSocket::deleteLater);
        tryHandleRequest();
    });

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:%1/get").arg(port)));
    request.setConnectTimeout(std::chrono::milliseconds(2000));
    request.setTimeout(std::chrono::milliseconds(5000));
    QCOMPARE(request.setExpect100ContinueTimeout(std::chrono::milliseconds(0)),
             QCNetworkConfigUpdateResult::Applied);

    auto *reply = m_manager->get(request);
    QVERIFY(reply != nullptr);

    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 5000));

    QCOMPARE(reply->error(), NetworkError::NoError);

    const QStringList warnings = reply->capabilityWarnings();
    bool found                 = false;
    for (const QString &w : warnings) {
        if (w.contains(QStringLiteral("100-continue"), Qt::CaseInsensitive)) {
            found = true;
            break;
        }
    }
    QVERIFY2(found, "expected capability warning for ignored expect100 timeout on GET");

    reply->deleteLater();
}

void TestQCNetworkReply::testAsyncHeadRequest()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = m_manager->head(request);

    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));

    QVERIFY(reply->isFinished());
    QCOMPARE(reply->error(), NetworkError::NoError);

    // HEAD 不应有 body
    auto data = reply->readAll();
    QVERIFY(!data.has_value() || data->isEmpty());

    // 应该有 headers
    QVERIFY(reply->rawHeaders().size() > 0);

    reply->deleteLater();
}

void TestQCNetworkReply::testAsyncMultipleRequests()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    // 测试并发请求
    auto *reply1 = m_manager->get(QCNetworkRequest(QUrl(m_httpbinBaseUrl + "/get")));
    auto *reply2 = m_manager->get(QCNetworkRequest(QUrl(m_httpbinBaseUrl + "/delay/1")));
    auto *reply3 = m_manager->get(QCNetworkRequest(QUrl(m_httpbinBaseUrl + "/uuid")));

    QList<QCNetworkReply *> replies{reply1, reply2, reply3};

    QSignalSpy finishedSpy1(reply1, QMetaMethod::fromSignal(&QCNetworkReply::finished));
    QSignalSpy finishedSpy2(reply2, QMetaMethod::fromSignal(&QCNetworkReply::finished));
    QSignalSpy finishedSpy3(reply3, QMetaMethod::fromSignal(&QCNetworkReply::finished));

    // 等待所有请求完成
    QEventLoop loop;
    int finishedCount     = 0;
    auto checkAllFinished = [&]() {
        finishedCount++;
        if (finishedCount == 3) {
            loop.quit();
        }
    };

    connect(reply1, &QCNetworkReply::finished, checkAllFinished);
    connect(reply2, &QCNetworkReply::finished, checkAllFinished);
    connect(reply3, &QCNetworkReply::finished, checkAllFinished);

    QTimer::singleShot(15000, &loop, &QEventLoop::quit); // 15 秒超时
    loop.exec();

    QCOMPARE(finishedCount, 3);
    for (auto *reply : replies) {
        QVERIFY(reply->isFinished());
        QCOMPARE(reply->error(), NetworkError::NoError);
        reply->deleteLater();
    }
}

// ============================================================================
// 状态转换测试
// ============================================================================

void TestQCNetworkReply::testStateTransitionIdleToFinished()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = m_manager->get(request);

    QSignalSpy stateSpy(reply, &QCNetworkReply::stateChanged);

    QVERIFY(reply->state() == ReplyState::Idle || reply->state() == ReplyState::Running);

    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));

    QCOMPARE(reply->state(), ReplyState::Finished);
    QVERIFY(stateSpy.count() >= 1); // 至少有 Idle→Running→Finished

    reply->deleteLater();
}

void TestQCNetworkReply::testStateTransitionIdleToError()
{
    // 使用 RFC 保留域名（.invalid）避免 DNS 劫持/搜索建议导致的语义漂移
    QCNetworkRequest request(QUrl("http://this-host-does-not-exist-12345.invalid"));
    // 避免在网络受限/DNS 异常环境下长时间阻塞导致用例超时
    request.setConnectTimeout(std::chrono::milliseconds(1000));
    request.setTimeout(std::chrono::milliseconds(3000));
    auto *reply = m_manager->get(request);

    QVERIFY(reply->state() == ReplyState::Idle || reply->state() == ReplyState::Running);

    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));

    QCOMPARE(reply->state(), ReplyState::Error);
    QVERIFY(reply->error() != NetworkError::NoError);

    reply->deleteLater();
}

void TestQCNetworkReply::testStateCancellation()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/delay/5"));
    auto *reply = m_manager->get(request);

    QSignalSpy stateSpy(reply, &QCNetworkReply::stateChanged);
    QSignalSpy cancelledSpy(reply, &QCNetworkReply::cancelled);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QSignalSpy readyReadSpy(reply, &QCNetworkReply::readyRead);
    QSignalSpy progressSpy(reply, &QCNetworkReply::downloadProgress);

    // 等待进入 Running（事件驱动，避免关键路径使用 qWait 引入 flaky）
    QTRY_VERIFY_WITH_TIMEOUT(reply->state() == ReplyState::Running || stateSpy.count() > 0, 3000);

    reply->cancel();

    // 注意：cancel() 可能同步发射信号，QSignalSpy::wait 仅等待“新发射”的信号，
    // 因此这里以计数断言为准（兼容同步/异步两种时序）。
    QTRY_VERIFY_WITH_TIMEOUT(cancelledSpy.count() > 0, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(finishedSpy.count() > 0, 5000);

    // 取消属于终态：状态与错误口径必须稳定可判定
    QCOMPARE(reply->state(), ReplyState::Cancelled);
    QCOMPARE(reply->error(), NetworkError::OperationCancelled);

    // 合同：取消后不应再有 readyRead/progress 等事件（避免“取消后仍继续回调”的假象）
    readyReadSpy.clear();
    progressSpy.clear();
    stateSpy.clear();
    QVERIFY(TestWaitUtils::waitForNoAdditionalSignal(readyReadSpy, 300));
    QVERIFY(TestWaitUtils::waitForNoAdditionalSignal(progressSpy, 300));
    QVERIFY(TestWaitUtils::waitForNoAdditionalSignal(stateSpy, 300));

    reply->deleteLater();
}

void TestQCNetworkReply::testAsyncMockChaosPauseResume()
{
    const int seed          = envIntOrDefault("QCURL_TEST_MOCK_CHAOS_SEED", 17);
    const QByteArray oldEnv = qgetenv("QCURL_TEST_MOCK_CHAOS");
    const auto restoreEnv   = qScopeGuard([oldEnv]() {
        if (oldEnv.isEmpty()) {
            qunsetenv("QCURL_TEST_MOCK_CHAOS");
        } else {
            qputenv("QCURL_TEST_MOCK_CHAOS", oldEnv);
        }
    });

    qputenv("QCURL_TEST_MOCK_CHAOS",
            QByteArray("seed=" + QByteArray::number(seed)
                       + ";max_chunk_bytes=7;chunk_delay_ms=5;"
                         "action=pause;action_point=after_first_chunk;resume_delay_ms=25"));

    QCNetworkMockHandler handler;
    const QUrl url(QStringLiteral("http://example.com/mock/chaos/pause"));
    const QByteArray payload("abcdefghijklmnopqrstuvwxyz");
    handler.mockResponse(HttpMethod::Get, url, payload, 200);
    QCurl::TestSupport::setMockHandler(*m_manager, &handler);
    const auto resetMock = qScopeGuard(
        [this]() { QCurl::TestSupport::setMockHandler(*m_manager, nullptr); });

    auto runOnce = [&](QList<int> &chunkSizes,
                       QList<qint64> &progressValues,
                       QList<ReplyState> &states,
                       QByteArray &received,
                       int attempt) -> bool {
        DciEvidenceRecorder recorder(QStringLiteral("testAsyncMockChaosPauseResume"),
                                     QStringLiteral("attempt-%1").arg(attempt),
                                     seed);
        const auto flushEvidence = qScopeGuard([&recorder]() { recorder.flush(); });

        QCNetworkRequest request(url);
        auto *reply = m_manager->get(request);
        if (!reply) {
            return false;
        }

        recorder.addEvent(QStringLiteral("request_headers"),
                          QJsonObject{
                              {QStringLiteral("method"), QStringLiteral("GET")},
                              {QStringLiteral("url"), url.toString()},
                          });
        recorder.addEvent(QStringLiteral("response_headers"),
                          QJsonObject{
                              {QStringLiteral("status"), 200},
                              {QStringLiteral("http_version"), QStringLiteral("mock")},
                          });

        QSignalSpy stateSpy(reply, &QCNetworkReply::stateChanged);
        QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
        bool sawFirstByte = false;
        bool sawPause     = false;

        connect(reply, &QCNetworkReply::readyRead, this, [&]() {
            const auto dataOpt = reply->readAll();
            if (!dataOpt.has_value() || dataOpt->isEmpty()) {
                return;
            }
            if (!sawFirstByte) {
                sawFirstByte = true;
                recorder.addEvent(QStringLiteral("first_byte"),
                                  timelineTransferMetrics(reply, received.size(), 0));
            }
            chunkSizes.append(dataOpt->size());
            received.append(*dataOpt);
            recorder.addEvent(QStringLiteral("body_chunk"),
                              timelineTransferMetrics(reply, received.size(), dataOpt->size()));
        });
        connect(reply, &QCNetworkReply::stateChanged, this, [&](ReplyState state) {
            if (state == ReplyState::Paused) {
                sawPause = true;
                recorder.addEvent(QStringLiteral("pause_effective"),
                                  timelineTransferMetrics(reply, received.size()));
            } else if (sawPause && state == ReplyState::Running) {
                recorder.addEvent(QStringLiteral("resume_req"),
                                  timelineTransferMetrics(reply, received.size()));
            }
        });
        connect(reply, &QCNetworkReply::downloadProgress, this, [&](qint64 bytesReceived, qint64) {
            progressValues.append(bytesReceived);
        });

        if (!waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 2000)) {
            reply->deleteLater();
            return false;
        }
        const auto tailOpt = reply->readAll();
        if (tailOpt.has_value() && !tailOpt->isEmpty()) {
            chunkSizes.append(tailOpt->size());
            received.append(*tailOpt);
            recorder.addEvent(QStringLiteral("body_chunk"),
                              timelineTransferMetrics(reply, received.size(), tailOpt->size()));
        }
        recorder.addEvent(QStringLiteral("body_complete"),
                          timelineTransferMetrics(reply, received.size(), received.size()));
        recorder.addEvent(QStringLiteral("finished"),
                          QJsonObject{
                              {QStringLiteral("result"), QStringLiteral("pass")},
                              {QStringLiteral("status"), 200},
                              {QStringLiteral("body_len"), received.size()},
                          });

        for (const auto &args : stateSpy) {
            if (args.isEmpty()) {
                reply->deleteLater();
                return false;
            }
            states.append(static_cast<ReplyState>(args.at(0).toInt()));
        }

        const bool finishedOk = reply->state() == ReplyState::Finished
                                && reply->error() == NetworkError::NoError;
        reply->deleteLater();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        return finishedOk;
    };

    QList<int> firstChunkSizes;
    QList<qint64> firstProgress;
    QList<ReplyState> firstStates;
    QByteArray firstReceived;
    QVERIFY(runOnce(firstChunkSizes, firstProgress, firstStates, firstReceived, 1));

    QList<int> secondChunkSizes;
    QList<qint64> secondProgress;
    QList<ReplyState> secondStates;
    QByteArray secondReceived;
    QVERIFY(runOnce(secondChunkSizes, secondProgress, secondStates, secondReceived, 2));

    QCOMPARE(firstReceived, payload);
    QCOMPARE(secondReceived, payload);
    QVERIFY(firstChunkSizes.size() > 1);
    QCOMPARE(firstChunkSizes, secondChunkSizes);

    QVERIFY(std::any_of(firstStates.cbegin(), firstStates.cend(), [](ReplyState state) {
        return state == ReplyState::Paused;
    }));
    QVERIFY(std::any_of(secondStates.cbegin(), secondStates.cend(), [](ReplyState state) {
        return state == ReplyState::Paused;
    }));

    QVERIFY(!firstProgress.isEmpty());
    QVERIFY(!secondProgress.isEmpty());
    QCOMPARE(firstProgress.back(), static_cast<qint64>(payload.size()));
    QCOMPARE(secondProgress.back(), static_cast<qint64>(payload.size()));
    QVERIFY(std::is_sorted(firstProgress.cbegin(), firstProgress.cend()));
    QVERIFY(std::is_sorted(secondProgress.cbegin(), secondProgress.cend()));
}

void TestQCNetworkReply::testAsyncMockChaosCancel()
{
    const int seed          = envIntOrDefault("QCURL_TEST_MOCK_CHAOS_SEED", 5);
    const QByteArray oldEnv = qgetenv("QCURL_TEST_MOCK_CHAOS");
    const auto restoreEnv   = qScopeGuard([oldEnv]() {
        if (oldEnv.isEmpty()) {
            qunsetenv("QCURL_TEST_MOCK_CHAOS");
        } else {
            qputenv("QCURL_TEST_MOCK_CHAOS", oldEnv);
        }
    });

    qputenv("QCURL_TEST_MOCK_CHAOS",
            QByteArray("seed=" + QByteArray::number(seed)
                       + ";max_chunk_bytes=6;chunk_delay_ms=5;"
                         "action=cancel;action_point=after_first_chunk"));

    QCNetworkMockHandler handler;
    const QUrl url(QStringLiteral("http://example.com/mock/chaos/cancel"));
    const QByteArray payload("cancel-me-before-finish");
    handler.mockResponse(HttpMethod::Get, url, payload, 200);
    QCurl::TestSupport::setMockHandler(*m_manager, &handler);
    const auto resetMock = qScopeGuard(
        [this]() { QCurl::TestSupport::setMockHandler(*m_manager, nullptr); });

    QCNetworkRequest request(url);
    auto *reply = m_manager->get(request);
    QVERIFY(reply != nullptr);

    DciEvidenceRecorder recorder(QStringLiteral("testAsyncMockChaosCancel"),
                                 QStringLiteral("cancel"),
                                 seed);
    const auto flushEvidence = qScopeGuard([&recorder]() { recorder.flush(); });
    recorder.addEvent(QStringLiteral("request_headers"),
                      QJsonObject{
                          {QStringLiteral("method"), QStringLiteral("GET")},
                          {QStringLiteral("url"), url.toString()},
                      });
    recorder.addEvent(QStringLiteral("response_headers"),
                      QJsonObject{
                          {QStringLiteral("status"), 200},
                          {QStringLiteral("http_version"), QStringLiteral("mock")},
                      });

    QSignalSpy stateSpy(reply, &QCNetworkReply::stateChanged);
    QSignalSpy cancelledSpy(reply, &QCNetworkReply::cancelled);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QSignalSpy readyReadSpy(reply, &QCNetworkReply::readyRead);
    QSignalSpy progressSpy(reply, &QCNetworkReply::downloadProgress);

    QByteArray received;
    bool sawFirstByte = false;
    QList<qint64> progressValues;
    connect(reply, &QCNetworkReply::readyRead, this, [&]() {
        const auto dataOpt = reply->readAll();
        if (!dataOpt.has_value() || dataOpt->isEmpty()) {
            return;
        }
        if (!sawFirstByte) {
            sawFirstByte = true;
            recorder.addEvent(QStringLiteral("first_byte"),
                              timelineTransferMetrics(reply, received.size(), 0));
        }
        received.append(*dataOpt);
        recorder.addEvent(QStringLiteral("body_chunk"),
                          timelineTransferMetrics(reply, received.size(), dataOpt->size()));
    });
    connect(reply, &QCNetworkReply::downloadProgress, this, [&](qint64 bytesReceived, qint64) {
        progressValues.append(bytesReceived);
    });

    QTRY_VERIFY_WITH_TIMEOUT(cancelledSpy.count() > 0, 1000);
    QTRY_VERIFY_WITH_TIMEOUT(finishedSpy.count() > 0, 1000);

    QCOMPARE(reply->state(), ReplyState::Cancelled);
    QCOMPARE(reply->error(), NetworkError::OperationCancelled);
    QVERIFY(!received.isEmpty());
    QVERIFY(received.size() < payload.size());

    QVERIFY(!progressValues.isEmpty());
    QVERIFY(std::is_sorted(progressValues.cbegin(), progressValues.cend()));
    QVERIFY(progressValues.back() < payload.size());
    recorder.addEvent(QStringLiteral("finished"),
                      QJsonObject{
                          {QStringLiteral("result"), QStringLiteral("cancelled")},
                          {QStringLiteral("terminal_state"), QStringLiteral("cancelled")},
                          {QStringLiteral("body_len"), received.size()},
                          {QStringLiteral("bytes_delivered_total"), received.size()},
                          {QStringLiteral("bytes_written_total"), received.size()},
                      });

    readyReadSpy.clear();
    progressSpy.clear();
    stateSpy.clear();
    QVERIFY(TestWaitUtils::waitForNoAdditionalSignal(readyReadSpy, 100));
    QVERIFY(TestWaitUtils::waitForNoAdditionalSignal(progressSpy, 100));
    QVERIFY(TestWaitUtils::waitForNoAdditionalSignal(stateSpy, 100));

    reply->deleteLater();
}

void TestQCNetworkReply::testAsyncMockChaosDeleteLater()
{
    const int seed          = envIntOrDefault("QCURL_TEST_MOCK_CHAOS_SEED", 23);
    const QByteArray oldEnv = qgetenv("QCURL_TEST_MOCK_CHAOS");
    const auto restoreEnv   = qScopeGuard([oldEnv]() {
        if (oldEnv.isEmpty()) {
            qunsetenv("QCURL_TEST_MOCK_CHAOS");
        } else {
            qputenv("QCURL_TEST_MOCK_CHAOS", oldEnv);
        }
    });

    qputenv("QCURL_TEST_MOCK_CHAOS",
            QByteArray("seed=" + QByteArray::number(seed) + ";max_chunk_bytes=4;chunk_delay_ms=10"));

    QCNetworkMockHandler handler;
    const QUrl url(QStringLiteral("http://example.com/mock/chaos/delete-later"));
    const QByteArray payload("delete-later-before-finish-payload");
    handler.mockResponse(HttpMethod::Get, url, payload, 200);
    QCurl::TestSupport::setMockHandler(*m_manager, &handler);
    const auto resetMock = qScopeGuard(
        [this]() { QCurl::TestSupport::setMockHandler(*m_manager, nullptr); });

    QCNetworkRequest request(url);
    auto *reply = m_manager->get(request);
    QVERIFY(reply != nullptr);

    DciEvidenceRecorder recorder(QStringLiteral("testAsyncMockChaosDeleteLater"),
                                 QStringLiteral("delete-later"),
                                 seed);
    const auto flushEvidence = qScopeGuard([&recorder]() { recorder.flush(); });
    recorder.addEvent(QStringLiteral("request_headers"),
                      QJsonObject{
                          {QStringLiteral("method"), QStringLiteral("GET")},
                          {QStringLiteral("url"), url.toString()},
                      });
    recorder.addEvent(QStringLiteral("response_headers"),
                      QJsonObject{
                          {QStringLiteral("status"), 200},
                          {QStringLiteral("http_version"), QStringLiteral("mock")},
                      });

    QPointer<QCNetworkReply> guardedReply(reply);
    QSignalSpy destroyedSpy(reply, &QObject::destroyed);
    QByteArray received;
    bool deleteIssued = false;
    bool sawFirstByte = false;

    connect(reply, &QCNetworkReply::readyRead, this, [&]() {
        if (!guardedReply) {
            return;
        }

        const auto dataOpt = guardedReply->readAll();
        if (!dataOpt.has_value() || dataOpt->isEmpty()) {
            return;
        }
        if (!sawFirstByte) {
            sawFirstByte = true;
            recorder.addEvent(QStringLiteral("first_byte"),
                              timelineTransferMetrics(guardedReply.data(), received.size(), 0));
        }
        received.append(*dataOpt);
        recorder.addEvent(QStringLiteral("body_chunk"),
                          timelineTransferMetrics(guardedReply.data(),
                                                  received.size(),
                                                  dataOpt->size()));

        if (!deleteIssued) {
            deleteIssued = true;
            guardedReply->deleteLater();
        }
    });

    QTRY_VERIFY_WITH_TIMEOUT(deleteIssued, 1000);
    QTRY_VERIFY_WITH_TIMEOUT(destroyedSpy.count() > 0, 2000);
    QVERIFY(guardedReply.isNull());

    recorder.addEvent(QStringLiteral("finished"),
                      QJsonObject{
                          {QStringLiteral("result"), QStringLiteral("deleted_later")},
                          {QStringLiteral("terminal_state"), QStringLiteral("deleted_later")},
                          {QStringLiteral("body_len"), received.size()},
                          {QStringLiteral("bytes_written_total"), received.size()},
                      });
}

void TestQCNetworkReply::testAsyncMockSynchronousDeleteDuringReadyRead()
{
    QCNetworkMockHandler handler;
    const QUrl url(QStringLiteral("http://example.com/mock/delete-on-ready-read"));
    handler.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("payload"), 200);
    QCurl::TestSupport::setMockHandler(*m_manager, &handler);
    const auto resetMock = qScopeGuard(
        [this]() { QCurl::TestSupport::setMockHandler(*m_manager, nullptr); });

    QPointer<QCNetworkReply> reply(m_manager->get(QCNetworkRequest(url)));
    QVERIFY(reply);

    QStringList signals;
    connect(reply, &QCNetworkReply::readyRead, this, [&reply, &signals]() {
        signals.append(QStringLiteral("readyRead"));
        delete reply.data();
    });
    connect(reply, &QCNetworkReply::downloadProgress, this, [&signals]() {
        signals.append(QStringLiteral("downloadProgress"));
    });
    connect(reply, &QCNetworkReply::finished, this, [&signals]() {
        signals.append(QStringLiteral("finished"));
    });

    QTRY_VERIFY_WITH_TIMEOUT(reply.isNull(), 1000);
    QCOMPARE(signals, QStringList{QStringLiteral("readyRead")});
}

void TestQCNetworkReply::testAsyncMockSynchronousDeleteParentDuringReadyRead()
{
    auto *manager = new QCNetworkAccessManager;
    QPointer<QCNetworkAccessManager> safeManager(manager);
    QCNetworkMockHandler handler;
    const QUrl url(QStringLiteral("http://example.com/mock/delete-parent-on-ready-read"));
    handler.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("payload"), 200);
    QCurl::TestSupport::setMockHandler(*manager, &handler);

    QPointer<QCNetworkReply> reply(manager->get(QCNetworkRequest(url)));
    QVERIFY(reply);

    QStringList signals;
    connect(reply, &QCNetworkReply::readyRead, this, [manager, &signals]() {
        signals.append(QStringLiteral("readyRead"));
        delete manager;
    });
    connect(reply, &QCNetworkReply::downloadProgress, this, [&signals]() {
        signals.append(QStringLiteral("downloadProgress"));
    });
    connect(reply, &QCNetworkReply::finished, this, [&signals]() {
        signals.append(QStringLiteral("finished"));
    });

    QTRY_VERIFY_WITH_TIMEOUT(reply.isNull(), 1000);
    QVERIFY(safeManager.isNull());
    QCOMPARE(signals, QStringList{QStringLiteral("readyRead")});
}

void TestQCNetworkReply::testRealMultiReplyDeleteLaterDuringCallback()
{
    constexpr qsizetype kPayloadSize = 64 * 1024;
    const QByteArray payload(kPayloadSize, 'm');

    QTcpServer server;
    QVERIFY2(server.listen(QHostAddress::LocalHost, 0),
             "Cannot bind local port for real multi lifecycle test");

    QPointer<QTcpSocket> clientSocket;
    connect(&server, &QTcpServer::newConnection, this, [&]() {
        clientSocket = server.nextPendingConnection();
        if (!clientSocket) {
            return;
        }

        const QByteArray header = QByteArrayLiteral("HTTP/1.1 200 OK\r\n")
                                  + QByteArrayLiteral("Content-Length: ")
                                  + QByteArray::number(payload.size())
                                  + QByteArrayLiteral("\r\nConnection: close\r\n\r\n");
        clientSocket->write(header);
        clientSocket->write(payload.left(1));
        clientSocket->flush();

        const QPointer<QTcpSocket> guardedSocket = clientSocket;
        QTimer::singleShot(100, this, [guardedSocket, payload]() {
            if (!guardedSocket) {
                return;
            }
            guardedSocket->write(payload.mid(1));
            guardedSocket->flush();
            QTimer::singleShot(100, guardedSocket.data(), [guardedSocket]() {
                if (guardedSocket) {
                    guardedSocket->disconnectFromHost();
                }
            });
        });
    });

    QCNetworkRequest request(QUrl(
        QStringLiteral("http://127.0.0.1:%1/delete-during-callback").arg(server.serverPort())));
    request.setConnectTimeout(std::chrono::milliseconds(1000));
    request.setTimeout(std::chrono::milliseconds(5000));

    QCNetworkReply *reply = m_manager->get(request);
    QVERIFY(reply != nullptr);

    QPointer<QCNetworkReply> guardedReply(reply);
    QSignalSpy destroyedSpy(reply, &QObject::destroyed);
    bool deleteIssued = false;
    connect(reply, &QCNetworkReply::readyRead, this, [&]() {
        if (!guardedReply || deleteIssued) {
            return;
        }
        deleteIssued = true;
        guardedReply->deleteLater();
    });

    QTRY_VERIFY_WITH_TIMEOUT(deleteIssued, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(destroyedSpy.count() == 1, 5000);
    QVERIFY(guardedReply.isNull());

    // 让尾部 body 穿过原 callback 触发点，验证 multi owner 仍能完成 detach。
    QTest::qWait(300);
    QTRY_VERIFY_WITH_TIMEOUT(QCCurlMultiManager::instance()->runningRequestsCount() == 0, 5000);
#ifdef QCURL_ENABLE_TEST_HOOKS
    QTRY_COMPARE_WITH_TIMEOUT(QCCurlMultiManager::instance()->activeRepliesCountForTest(), 0, 5000);
#endif
}

namespace {

thread_local std::function<CURLcode(CURL *, int)> s_observePause;

CURLcode observePause(CURL *handle, int mask)
{
    return s_observePause(handle, mask);
}

Internal::ReplyFlowChange runPauseTransaction(Internal::QCReplyFlowControl &flow,
                                              CURL *handle,
                                              int scenario)
{
    if (scenario == 0) {
        return flow.pauseUser(handle, PauseMode::Recv, false);
    }
    if (scenario == 1) {
        return flow.resumeUser(handle);
    }
    if (scenario == 2) {
        return flow.afterReadyRead(handle, 8, false);
    }
    if (scenario == 3 || scenario == 5) {
        return flow.resumeAfterRead(handle, 0, false);
    }
    return flow.resumeReadySource(handle, true, false);
}

} // namespace

void TestQCNetworkReply::testPauseFlowControlOwnerThreadContract()
{
    const QUrl url(QStringLiteral("http://example.invalid/flow-owner-thread"));
    QCNetworkMockHandler mock;
    mock.setGlobalDelay(10000);
    mock.mockResponse(HttpMethod::Get, url, QByteArrayLiteral("OK"));
    QCNetworkAccessManager manager;
    manager.enableRequestScheduler(false);
    QCurl::TestSupport::setMockHandler(manager, &mock);
    auto *reply = manager.get(QCNetworkRequest(url));
    QVERIFY(reply);
    QTRY_COMPARE(reply->state(), ReplyState::Running);

    int ownerCalls  = 0;
    bool wrongOwner = false;
    s_observePause  = [&](CURL *handle, int) {
        ++ownerCalls;
        wrongOwner = wrongOwner || !handle || QThread::currentThread() != reply->thread();
        return CURLE_OK;
    };
    Internal::setReplyPauseTestHook(observePause);
    const auto reset = qScopeGuard([]() {
        Internal::setReplyPauseTestHook(nullptr);
        s_observePause = {};
    });
    int foreignCalls = 0;
    std::thread foreign([&]() {
        s_observePause = [&](CURL *, int) {
            ++foreignCalls;
            return CURLE_OK;
        };
        Internal::setReplyPauseTestHook(observePause);
        Internal::QCNetworkReplyExecution::pauseOnCurrentThreadForTest(reply, PauseMode::All);
        Internal::setReplyPauseTestHook(nullptr);
        s_observePause = {};
        reply->pauseTransport(PauseMode::All);
    });
    foreign.join();
    QCOMPARE(foreignCalls, 0);
    QCOMPARE(ownerCalls, 0);
    QTRY_COMPARE(reply->state(), ReplyState::Paused);
    QCOMPARE(ownerCalls, 0); // Mock has no active native transport.
    std::thread resume([reply]() { reply->resumeTransport(); });
    resume.join();
    QTRY_COMPARE(reply->state(), ReplyState::Running);
    QCOMPARE(ownerCalls, 0);
    QVERIFY(!wrongOwner);
    reply->cancel();
}

void TestQCNetworkReply::testPauseNativeTransactions_data()
{
    QTest::addColumn<int>("scenario");
    QTest::newRow("user-pause-failure") << 0;
    QTest::newRow("user-resume-failure") << 1;
    QTest::newRow("backpressure-pause-failure") << 2;
    QTest::newRow("backpressure-resume-failure") << 3;
    QTest::newRow("upload-resume-failure") << 4;
    QTest::newRow("resume-reenters-receive-pause") << 5;
    QTest::newRow("resume-reenters-source-wait") << 6;
}

void TestQCNetworkReply::testPauseNativeTransactions()
{
    QFETCH(int, scenario);
    Internal::QCReplyFlowControl flow(8, 4);
    QCCurlHandleManager handle;
    QVERIFY(handle.isValid());
    s_observePause = [](CURL *, int) { return CURLE_OK; };
    Internal::setReplyPauseTestHook(observePause);
    const auto reset = qScopeGuard([]() {
        Internal::setReplyPauseTestHook(nullptr);
        s_observePause = {};
    });
    if (scenario == 1) {
        QVERIFY(flow.pauseUser(handle.handle(), PauseMode::Recv, false).accepted);
    } else if (scenario == 3 || scenario == 5) {
        QVERIFY(flow.afterReadyRead(handle.handle(), 8, false).backpressureChanged);
    } else if (scenario == 4 || scenario == 6) {
        QVERIFY(flow.sourceWait());
    }
    s_observePause = [&](CURL *easy, int mask) {
        if (scenario < 5) {
            return CURLE_BAD_FUNCTION_ARGUMENT;
        }
        if (mask == CURLPAUSE_CONT) {
            if (scenario == 5) {
                Q_UNUSED(flow.afterReadyRead(easy, 8, false));
            } else {
                Q_UNUSED(flow.sourceWait());
            }
        }
        return CURLE_OK;
    };
    const auto result  = runPauseTransaction(flow, handle.handle(), scenario);
    const int expected = scenario == 0 || scenario == 2   ? 0
                         : scenario == 4 || scenario == 6 ? CURLPAUSE_SEND
                                                          : CURLPAUSE_RECV;
    QCOMPARE(result.accepted, scenario >= 5);
    QCOMPARE(result.error, scenario < 5 ? CURLE_BAD_FUNCTION_ARGUMENT : CURLE_OK);
    QCOMPARE(flow.desiredMask(), expected);
    QCOMPARE(flow.appliedMask(), expected);
    QCOMPARE(flow.backpressureActive(), scenario == 3 || scenario == 5);
    QCOMPARE(flow.uploadSendPaused(), scenario == 4 || scenario == 6);
    QVERIFY(!result.backpressureChanged);
    QVERIFY(!result.uploadPauseChanged);
    QVERIFY(!result.wake);
}

void TestQCNetworkReply::testResumeReadyReadCanPauseAgain_data()
{
    QTest::addColumn<bool>("cancelOnResume");
    QTest::newRow("pause") << false;
    QTest::newRow("cancel") << true;
}

void TestQCNetworkReply::testResumeReadyReadCanPauseAgain()
{
    QFETCH(bool, cancelOnResume);
    const QByteArray payload(256 * 1024, 'p');
    HttpScriptServer server({HttpScriptServer::response(200, payload)});
    QVERIFY(server.start());
    auto *reply = m_manager->get(QCNetworkRequest(server.url()));
    QSignalSpy done(reply, &QCNetworkReply::finished);
    int readyCount = 0;
    bool inResume  = false;
    bool reentered = false;
    QByteArray received;
    QObject callbackContext;
    connect(reply, &QCNetworkReply::readyRead, &callbackContext, [&] {
        ++readyCount;
        received += reply->readAll().value_or(QByteArray());
        if (readyCount == 1) {
            reply->pauseTransport(PauseMode::Recv);
        } else if (readyCount == 2) {
            reentered = inResume;
            if (cancelOnResume) {
                reply->cancel();
            } else {
                reply->pauseTransport(PauseMode::Recv);
            }
        }
    });
    QTRY_COMPARE_WITH_TIMEOUT(reply->state(), ReplyState::Paused, 2000);
    QTest::qWait(50);
    QCOMPARE(readyCount, 1);
    inResume = true;
    reply->resumeTransport();
    inResume = false;
    QVERIFY(reentered);
    QCOMPARE(readyCount, 2);
    QCOMPARE(reply->state(), cancelOnResume ? ReplyState::Cancelled : ReplyState::Paused);
    QTest::qWait(50);
    QCOMPARE(readyCount, 2);
    if (!cancelOnResume) {
        reply->resumeTransport();
        QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 3000);
        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(received, payload);
    }
    QCOMPARE(done.size(), 1);
    reply->deleteLater();
}

void TestQCNetworkReply::testWaitedAsyncPauseResumeNoOp()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = m_manager->get(request);
    QVERIFY(reply != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 15000);
    QCOMPARE(reply->state(), ReplyState::Finished);

    reply->pauseTransport(PauseMode::All);
    QCOMPARE(reply->state(), ReplyState::Finished);

    reply->resumeTransport();
    QCOMPARE(reply->state(), ReplyState::Finished);

    reply->deleteLater();
}

void TestQCNetworkReply::testAsyncTransferPauseResumeCrossThread()
{
    constexpr qsizetype kPayloadSize   = 256 * 1024;
    constexpr qsizetype kChunkSize     = 4096;
    constexpr int kChunkIntervalMs     = 5;
    constexpr qint64 kPauseAfterBytes  = 32 * 1024;
    constexpr qint64 kMaxBufferedBytes = kChunkSize * 2;

    const QByteArray payload(kPayloadSize, 'x');

    QTcpServer server;
    QVERIFY2(server.listen(QHostAddress::LocalHost, 0),
             "Cannot bind local port for test HTTP server");

    const quint16 port = server.serverPort();

    QPointer<QTcpSocket> clientSocket;
    QTimer sendTimer;
    sendTimer.setInterval(kChunkIntervalMs);

    qsizetype bytesSent = 0;
    std::function<void()> pumpPayload;

    auto resetClient = [&]() {
        sendTimer.stop();
        if (!clientSocket) {
            return;
        }
        clientSocket->deleteLater();
        clientSocket = nullptr;
    };

    pumpPayload = [&]() {
        QTcpSocket *socket = clientSocket.data();
        if (!socket) {
            sendTimer.stop();
            return;
        }

        // Limit server-side prebuffering so cross-thread pause has time to take effect
        // before the whole response is already queued into the socket buffer.
        while (bytesSent < payload.size() && socket->bytesToWrite() < kMaxBufferedBytes) {
            const qsizetype remaining = payload.size() - bytesSent;
            const qsizetype toSend    = std::min(kChunkSize, remaining);

            const qint64 written = socket->write(payload.constData() + bytesSent, toSend);
            if (written <= 0) {
                break;
            }
            bytesSent += static_cast<qsizetype>(written);
        }

        socket->flush();

        if (bytesSent >= payload.size() && socket->bytesToWrite() == 0) {
            sendTimer.stop();
            socket->disconnectFromHost();
        }
    };

    connect(&server, &QTcpServer::newConnection, this, [&]() {
        clientSocket = server.nextPendingConnection();
        if (!clientSocket) {
            return;
        }

        const QByteArray header = "HTTP/1.1 200 OK\r\n"
                                  "Content-Length: "
                                  + QByteArray::number(payload.size())
                                  + "\r\n"
                                    "Connection: close\r\n"
                                    "\r\n";

        clientSocket->write(header);
        clientSocket->flush();
        connect(clientSocket, &QTcpSocket::bytesWritten, this, [&](qint64) { pumpPayload(); });
        connect(clientSocket, &QTcpSocket::disconnected, this, resetClient);
        sendTimer.start();
        pumpPayload();
    });

    connect(&sendTimer, &QTimer::timeout, this, pumpPayload);

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:%1/test").arg(port)));
    auto *reply = m_manager->get(request);

    QSignalSpy progressSpy(reply, &QCNetworkReply::downloadProgress);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);

    qint64 bytesAtPause    = -1;
    int progressEventIndex = 0;
    QElapsedTimer progressTimer;
    progressTimer.start();
    while (progressTimer.elapsed() < 5000 && bytesAtPause < kPauseAfterBytes) {
        if (!TestWaitUtils::waitForSpyGrowth(progressSpy, progressEventIndex, 500)) {
            continue;
        }

        const auto args = progressSpy.at(progressEventIndex++);
        bytesAtPause    = args.at(0).toLongLong();
    }
    QVERIFY(bytesAtPause >= kPauseAfterBytes);

    std::thread pauseThread([reply]() { reply->pauseTransport(PauseMode::Recv); });
    pauseThread.join();

    QTRY_COMPARE_WITH_TIMEOUT(reply->state(), ReplyState::Paused, 3000);

    const qint64 pausedBytes    = reply->bytesReceived();
    qint64 pausedBytesAfterWait = pausedBytes;
    QVERIFY2(TestWaitUtils::waitForStableValue([reply]() { return reply->bytesReceived(); },
                                               150,
                                               2000,
                                               &pausedBytesAfterWait),
             "reply->bytesReceived() did not stabilize after pauseTransport");
    QVERIFY(pausedBytesAfterWait <= pausedBytes + static_cast<qint64>(kChunkSize * 2));

    std::thread resumeThread([reply]() { reply->resumeTransport(); });
    resumeThread.join();

    QTRY_VERIFY_WITH_TIMEOUT(reply->state() == ReplyState::Running
                                 || reply->state() == ReplyState::Finished,
                             3000);

    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->bytesReceived(), static_cast<qint64>(payload.size()));

    const auto dataOpt = reply->readAll();
    QVERIFY(dataOpt.has_value());
    QCOMPARE(dataOpt->size(), payload.size());
    QCOMPARE(*dataOpt, payload);

    reply->deleteLater();
    server.close();
}

void TestQCNetworkReply::testAsyncDownloadBackpressure()
{
    constexpr qsizetype kPayloadSize = 256 * 1024;
    constexpr qsizetype kChunkSize   = 4096;
    constexpr int kChunkIntervalMs   = 1;

    constexpr qint64 kLimitBytes  = 16 * 1024;
    constexpr qint64 kResumeBytes = 8 * 1024;

    const QByteArray payload(kPayloadSize, 'b');

    QTcpServer server;
    QVERIFY2(server.listen(QHostAddress::LocalHost, 0),
             "Cannot bind local port for test HTTP server");

    const quint16 port = server.serverPort();

    QPointer<QTcpSocket> clientSocket;
    QTimer sendTimer;
    sendTimer.setInterval(kChunkIntervalMs);

    qsizetype bytesSent = 0;
    std::function<void()> pumpPayload;

    auto resetClient = [&]() {
        sendTimer.stop();
        if (!clientSocket) {
            return;
        }
        clientSocket->deleteLater();
        clientSocket = nullptr;
    };

    pumpPayload = [&]() {
        QTcpSocket *socket = clientSocket.data();
        if (!socket) {
            sendTimer.stop();
            return;
        }

        constexpr qint64 kMaxBufferedBytes = 32 * 1024;
        while (bytesSent < payload.size() && socket->bytesToWrite() < kMaxBufferedBytes) {
            const qsizetype remaining = payload.size() - bytesSent;
            const qsizetype toSend    = std::min(kChunkSize, remaining);

            const qint64 written = socket->write(payload.constData() + bytesSent, toSend);
            if (written <= 0) {
                break;
            }
            bytesSent += static_cast<qsizetype>(written);
        }

        socket->flush();

        if (bytesSent >= payload.size() && socket->bytesToWrite() == 0) {
            sendTimer.stop();
            socket->disconnectFromHost();
        }
    };

    connect(&server, &QTcpServer::newConnection, this, [&]() {
        clientSocket = server.nextPendingConnection();
        if (!clientSocket) {
            return;
        }

        bytesSent = 0;

        const QByteArray header = "HTTP/1.1 200 OK\r\n"
                                  "Content-Length: "
                                  + QByteArray::number(payload.size())
                                  + "\r\n"
                                    "Connection: close\r\n"
                                    "\r\n";

        clientSocket->write(header);
        clientSocket->flush();
        connect(clientSocket, &QTcpSocket::bytesWritten, this, [&](qint64) { pumpPayload(); });
        connect(clientSocket, &QTcpSocket::disconnected, this, resetClient);
        sendTimer.start();
        pumpPayload();
    });

    connect(&sendTimer, &QTimer::timeout, this, pumpPayload);

    {
        QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:%1/no_bp").arg(port)));
        auto *reply = m_manager->get(request);

        QSignalSpy backpressureSpy(reply, &QCNetworkReply::backpressureStateChanged);
        QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);

        QByteArray received;
        connect(reply, &QCNetworkReply::readyRead, this, [&]() {
            const auto dataOpt = reply->readAll();
            if (dataOpt.has_value() && !dataOpt->isEmpty()) {
                received.append(*dataOpt);
            }
        });

        QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));
        const auto tailOpt = reply->readAll();
        if (tailOpt.has_value() && !tailOpt->isEmpty()) {
            received.append(*tailOpt);
        }

        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(received.size(), payload.size());
        QCOMPARE(received, payload);
        QCOMPARE(backpressureSpy.count(), 0);

        reply->deleteLater();
    }

    {
        QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:%1/bp").arg(port)));
        QCOMPARE(request.setBackpressureLimitBytes(kLimitBytes),
                 QCNetworkConfigUpdateResult::Applied);
        QCOMPARE(request.setBackpressureResumeBytes(kResumeBytes),
                 QCNetworkConfigUpdateResult::Applied);

        auto *reply = m_manager->get(request);

        QCOMPARE(reply->backpressureLimitBytes(), kLimitBytes);
        QCOMPARE(reply->backpressureResumeBytes(), kResumeBytes);

        QSignalSpy backpressureSpy(reply, &QCNetworkReply::backpressureStateChanged);
        QSignalSpy stateSpy(reply, &QCNetworkReply::stateChanged);
        QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);

        QByteArray received;
        int backpressureEventIndex = 0;

        bool sawActive = false;
        QElapsedTimer waitTimer;
        waitTimer.start();
        while (waitTimer.elapsed() < 5000 && !sawActive) {
            if (!TestWaitUtils::waitForSpyGrowth(backpressureSpy, backpressureEventIndex, 500)) {
                continue;
            }
            const auto args = backpressureSpy.at(backpressureEventIndex++);
            if (!args.isEmpty() && args.at(0).toBool()) {
                sawActive = true;
            }
        }

        QVERIFY(sawActive);
        QVERIFY(reply->isBackpressureActive());
        QVERIFY(reply->bytesAvailable() > 0);

        connect(reply, &QCNetworkReply::readyRead, this, [&]() {
            const auto dataOpt = reply->readAll();
            if (dataOpt.has_value() && !dataOpt->isEmpty()) {
                received.append(*dataOpt);
            }
        });

        const auto firstDrain = reply->readAll();
        if (firstDrain.has_value() && !firstDrain->isEmpty()) {
            received.append(*firstDrain);
        }

        bool sawInactive = false;
        waitTimer.restart();
        while (waitTimer.elapsed() < 5000 && !sawInactive) {
            if (!TestWaitUtils::waitForSpyGrowth(backpressureSpy, backpressureEventIndex, 500)) {
                continue;
            }
            const auto args = backpressureSpy.at(backpressureEventIndex++);
            if (!args.isEmpty() && !args.at(0).toBool()) {
                sawInactive = true;
            }
        }

        QVERIFY(sawInactive);
        QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));

        const auto tailOpt = reply->readAll();
        if (tailOpt.has_value() && !tailOpt->isEmpty()) {
            received.append(*tailOpt);
        }

        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(received.size(), payload.size());
        QCOMPARE(received, payload);
        for (const auto &args : stateSpy) {
            QVERIFY(!args.isEmpty());
            const ReplyState st = static_cast<ReplyState>(args.at(0).toInt());
            QVERIFY(st != ReplyState::Paused);
        }

        reply->deleteLater();
    }

    {
        QCNetworkRequest request(
            QUrl(QStringLiteral("http://127.0.0.1:%1/bp_user_pause").arg(port)));
        QCOMPARE(request.setBackpressureLimitBytes(kLimitBytes),
                 QCNetworkConfigUpdateResult::Applied);
        QCOMPARE(request.setBackpressureResumeBytes(kResumeBytes),
                 QCNetworkConfigUpdateResult::Applied);

        auto *reply = m_manager->get(request);
        DciEvidenceRecorder recorder(QStringLiteral("testAsyncDownloadBackpressure"),
                                     QStringLiteral("bp-user-pause"));
        const auto flushEvidence = qScopeGuard([&recorder]() { recorder.flush(); });
        recorder.addEvent(QStringLiteral("request_headers"),
                          QJsonObject{
                              {QStringLiteral("method"), QStringLiteral("GET")},
                              {QStringLiteral("url"), request.url().toString()},
                          });
        recorder.addEvent(QStringLiteral("response_headers"),
                          QJsonObject{
                              {QStringLiteral("status"), 200},
                              {QStringLiteral("http_version"), QStringLiteral("http/1.1")},
                          });

        QSignalSpy backpressureSpy(reply, &QCNetworkReply::backpressureStateChanged);
        QSignalSpy stateSpy(reply, &QCNetworkReply::stateChanged);
        QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);

        QByteArray received;
        bool sawFirstByte          = false;
        bool sawPause              = false;
        int backpressureEventIndex = 0;
        connect(reply, &QCNetworkReply::stateChanged, this, [&](ReplyState state) {
            if (state == ReplyState::Paused) {
                sawPause = true;
            }
        });
        connect(reply,
                &QCNetworkReply::backpressureStateChanged,
                this,
                [&](bool active, qint64 bufferedBytes, qint64 limitBytes) {
                    recorder.addEvent(active ? QStringLiteral("backpressure_on")
                                             : QStringLiteral("backpressure_off"),
                                      QJsonObject{
                                          {QStringLiteral("buffered_bytes"), bufferedBytes},
                                          {QStringLiteral("limit_bytes"), limitBytes},
                                          {QStringLiteral("bytes_delivered_total"), received.size()},
                                          {QStringLiteral("bytes_written_total"), received.size()},
                                      });
                });

        bool sawActive = false;
        QElapsedTimer waitTimer;
        waitTimer.start();
        while (waitTimer.elapsed() < 5000 && !sawActive) {
            if (!TestWaitUtils::waitForSpyGrowth(backpressureSpy, backpressureEventIndex, 500)) {
                continue;
            }
            const auto args = backpressureSpy.at(backpressureEventIndex++);
            if (!args.isEmpty() && args.at(0).toBool()) {
                sawActive = true;
            }
        }

        QVERIFY(sawActive);
        QVERIFY(reply->isBackpressureActive());

        recorder.addEvent(QStringLiteral("pause_req"),
                          timelineTransferMetrics(reply, received.size()));
        reply->pauseTransport(PauseMode::Recv);
        QTRY_COMPARE_WITH_TIMEOUT(reply->state(), ReplyState::Paused, 3000);

        const auto firstDrain = reply->readAll();
        if (firstDrain.has_value() && !firstDrain->isEmpty()) {
            if (!sawFirstByte) {
                sawFirstByte = true;
                recorder.addEvent(QStringLiteral("first_byte"),
                                  timelineTransferMetrics(reply, received.size(), 0));
            }
            received.append(*firstDrain);
            recorder.addEvent(QStringLiteral("body_chunk"),
                              timelineTransferMetrics(reply, received.size(), firstDrain->size()));
        }

        QTRY_VERIFY_WITH_TIMEOUT(!reply->isBackpressureActive(), 3000);

        const qint64 pausedBytes    = reply->bytesReceived();
        qint64 pausedBytesAfterWait = pausedBytes;
        QVERIFY2(TestWaitUtils::waitForStableValue([reply]() { return reply->bytesReceived(); },
                                                   150,
                                                   2000,
                                                   &pausedBytesAfterWait),
                 "reply->bytesReceived() did not stabilize after user pause");
        QVERIFY(pausedBytesAfterWait <= pausedBytes + static_cast<qint64>(kChunkSize * 2));
        recorder.addEvent(QStringLiteral("pause_effective"),
                          timelineTransferMetrics(reply, received.size()));

        connect(reply, &QCNetworkReply::readyRead, this, [&]() {
            const auto dataOpt = reply->readAll();
            if (dataOpt.has_value() && !dataOpt->isEmpty()) {
                if (!sawFirstByte) {
                    sawFirstByte = true;
                    recorder.addEvent(QStringLiteral("first_byte"),
                                      timelineTransferMetrics(reply, received.size(), 0));
                }
                received.append(*dataOpt);
                recorder.addEvent(QStringLiteral("body_chunk"),
                                  timelineTransferMetrics(reply, received.size(), dataOpt->size()));
            }
        });

        recorder.addEvent(QStringLiteral("resume_req"),
                          timelineTransferMetrics(reply, received.size()));
        reply->resumeTransport();
        QTRY_VERIFY_WITH_TIMEOUT(reply->state() == ReplyState::Running
                                     || reply->state() == ReplyState::Finished,
                                 3000);

        QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));

        const auto tailOpt = reply->readAll();
        if (tailOpt.has_value() && !tailOpt->isEmpty()) {
            received.append(*tailOpt);
            recorder.addEvent(QStringLiteral("body_chunk"),
                              timelineTransferMetrics(reply, received.size(), tailOpt->size()));
        }

        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(received.size(), payload.size());
        QCOMPARE(received, payload);
        recorder.addEvent(QStringLiteral("body_complete"),
                          timelineTransferMetrics(reply, received.size(), received.size()));
        recorder.addEvent(QStringLiteral("finished"),
                          QJsonObject{
                              {QStringLiteral("result"), QStringLiteral("pass")},
                              {QStringLiteral("status"), 200},
                              {QStringLiteral("body_len"), received.size()},
                          });

        bool sawPaused = false;
        for (const auto &args : stateSpy) {
            QVERIFY(!args.isEmpty());
            const ReplyState st = static_cast<ReplyState>(args.at(0).toInt());
            if (st == ReplyState::Paused) {
                sawPaused = true;
            }
        }
        QVERIFY(sawPaused);

        reply->deleteLater();
    }

    {
        constexpr qint64 kTinyLimitBytes  = 1024;
        constexpr qint64 kTinyResumeBytes = 512;

        QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:%1/bp_tiny").arg(port)));
        QCOMPARE(request.setBackpressureLimitBytes(kTinyLimitBytes),
                 QCNetworkConfigUpdateResult::Applied);
        QCOMPARE(request.setBackpressureResumeBytes(kTinyResumeBytes),
                 QCNetworkConfigUpdateResult::Applied);

        auto *reply = m_manager->get(request);

        QCOMPARE(reply->backpressureLimitBytes(), kTinyLimitBytes);
        QCOMPARE(reply->backpressureResumeBytes(), kTinyResumeBytes);

        QSignalSpy backpressureSpy(reply, &QCNetworkReply::backpressureStateChanged);
        QSignalSpy stateSpy(reply, &QCNetworkReply::stateChanged);
        QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);

        QByteArray received;
        int backpressureEventIndex = 0;

        bool sawActive = false;
        QElapsedTimer waitTimer;
        waitTimer.start();
        while (waitTimer.elapsed() < 5000 && !sawActive) {
            if (!TestWaitUtils::waitForSpyGrowth(backpressureSpy, backpressureEventIndex, 500)) {
                continue;
            }
            const auto args = backpressureSpy.at(backpressureEventIndex++);
            if (!args.isEmpty() && args.at(0).toBool()) {
                sawActive = true;
            }
        }

        QVERIFY(sawActive);
        QVERIFY(reply->isBackpressureActive());

        const auto firstDrain = reply->readAll();
        QVERIFY(firstDrain.has_value());
        QVERIFY(!firstDrain->isEmpty());
        received.append(*firstDrain);

        connect(reply, &QCNetworkReply::readyRead, this, [&]() {
            const auto dataOpt = reply->readAll();
            if (dataOpt.has_value() && !dataOpt->isEmpty()) {
                received.append(*dataOpt);
            }
        });

        bool sawInactive = false;
        waitTimer.restart();
        while (waitTimer.elapsed() < 5000 && !sawInactive) {
            if (!TestWaitUtils::waitForSpyGrowth(backpressureSpy, backpressureEventIndex, 500)) {
                continue;
            }
            const auto args = backpressureSpy.at(backpressureEventIndex++);
            if (!args.isEmpty() && !args.at(0).toBool()) {
                sawInactive = true;
            }
        }

        QVERIFY(sawInactive);
        QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));

        const auto tailOpt = reply->readAll();
        if (tailOpt.has_value() && !tailOpt->isEmpty()) {
            received.append(*tailOpt);
        }

        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(received.size(), payload.size());
        QCOMPARE(received, payload);
        for (const auto &args : stateSpy) {
            QVERIFY(!args.isEmpty());
            const ReplyState st = static_cast<ReplyState>(args.at(0).toInt());
            QVERIFY(st != ReplyState::Paused);
        }

        reply->deleteLater();
    }

    server.close();
}

void TestQCNetworkReply::testAsyncStreamingUploadPauseResume()
{
    class ChunkedUploadDevice : public QIODevice
    {
    public:
        explicit ChunkedUploadDevice(QObject *parent = nullptr)
            : QIODevice(parent)
        {}

        void appendChunk(const QByteArray &chunk)
        {
            if (chunk.isEmpty()) {
                return;
            }
            m_buffer.append(chunk);
            Q_EMIT readyRead();
        }

        void markFinished()
        {
            m_finished = true;
            Q_EMIT readyRead();
        }

        [[nodiscard]] int zeroReadCount() const { return m_zeroReads; }

        bool isSequential() const override { return true; }

        qint64 bytesAvailable() const override
        {
            return static_cast<qint64>(m_buffer.size()) + QIODevice::bytesAvailable();
        }

    protected:
        qint64 readData(char *data, qint64 maxlen) override
        {
            if (maxlen <= 0) {
                return 0;
            }

            if (m_buffer.isEmpty()) {
                if (!m_finished) {
                    ++m_zeroReads;
                }
                return 0;
            }

            const qint64 n = std::min<qint64>(maxlen, m_buffer.size());
            memcpy(data, m_buffer.constData(), static_cast<size_t>(n));
            m_buffer.remove(0, static_cast<int>(n));
            return n;
        }

        qint64 writeData(const char *, qint64) override { return -1; }

        bool atEnd() const override { return m_finished && m_buffer.isEmpty(); }

    private:
        QByteArray m_buffer;
        bool m_finished = false;
        int m_zeroReads = 0;
    };

    constexpr qsizetype kPayloadSize = 64 * 1024;
    const QByteArray payload(kPayloadSize, 'u');

    QTcpServer server;
    QVERIFY2(server.listen(QHostAddress::LocalHost, 0),
             "Cannot bind local port for test HTTP server");

    QByteArray requestBuffer;
    QByteArray receivedBody;
    bool headerParsed            = false;
    qint64 expectedContentLength = -1;

    connect(&server, &QTcpServer::newConnection, this, [&]() {
        QTcpSocket *socket = server.nextPendingConnection();
        if (!socket) {
            return;
        }

        connect(socket, &QTcpSocket::readyRead, this, [&, socket]() {
            requestBuffer.append(socket->readAll());

            if (!headerParsed) {
                const int headerEnd = requestBuffer.indexOf("\r\n\r\n");
                if (headerEnd < 0) {
                    return;
                }

                const QByteArray headers = requestBuffer.left(headerEnd + 4);
                requestBuffer.remove(0, headerEnd + 4);

                const QList<QByteArray> lines                = headers.split('\n');
                static const QByteArray kContentLengthPrefix = "content-length:";
                for (const QByteArray &line : lines) {
                    const QByteArray trimmed = line.trimmed();
                    const QByteArray lower   = trimmed.toLower();
                    if (lower.startsWith(kContentLengthPrefix)) {
                        const QByteArray value = trimmed.mid(kContentLengthPrefix.size()).trimmed();
                        bool ok                = false;
                        const qint64 v         = value.toLongLong(&ok);
                        if (ok) {
                            expectedContentLength = v;
                        }
                    }
                }

                headerParsed = true;
            }

            if (headerParsed && !requestBuffer.isEmpty()) {
                receivedBody.append(requestBuffer);
                requestBuffer.clear();
            }

            if (headerParsed && expectedContentLength >= 0
                && receivedBody.size() >= expectedContentLength) {
                const QByteArray response = "HTTP/1.1 200 OK\r\n"
                                            "Content-Length: 2\r\n"
                                            "Connection: close\r\n"
                                            "\r\n"
                                            "OK";
                socket->write(response);
                socket->flush();
                socket->disconnectFromHost();
            }
        });

        connect(socket, &QTcpSocket::disconnected, this, [socket]() { socket->deleteLater(); });
    });

    const quint16 port = server.serverPort();

    ChunkedUploadDevice device;
    QVERIFY(device.open(QIODevice::ReadOnly));

    const QByteArray chunk1 = payload.left(4096);
    const QByteArray chunk2 = payload.mid(4096, 4096);
    const QByteArray chunk3 = payload.mid(8192);

    device.appendChunk(chunk1);
    QTimer::singleShot(200, this, [&]() { device.appendChunk(chunk2); });
    QTimer::singleShot(400, this, [&]() {
        device.appendChunk(chunk3);
        device.markFinished();
    });

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:%1/upload").arg(port)));
    auto *reply = m_manager->put(request, &device, payload.size());
    QVERIFY(reply);

    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    QSignalSpy stateSpy(reply, &QCNetworkReply::stateChanged);
    QSignalSpy sendPausedSpy(reply, &QCNetworkReply::uploadSendPausedChanged);

    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 15000));
    QCOMPARE(reply->error(), NetworkError::NoError);

    for (const auto &args : stateSpy) {
        QVERIFY(!args.isEmpty());
        const ReplyState st = static_cast<ReplyState>(args.at(0).toInt());
        QVERIFY(st != ReplyState::Paused);
    }

    QCOMPARE(receivedBody.size(), payload.size());
    QCOMPARE(receivedBody, payload);
    QVERIFY(device.zeroReadCount() > 0);

    bool pauseSeen  = false;
    bool resumeSeen = false;
    for (const auto &args : sendPausedSpy) {
        QVERIFY(!args.isEmpty());
        const bool paused = args.at(0).toBool();
        if (paused) {
            pauseSeen = true;
        } else if (pauseSeen) {
            resumeSeen = true;
        }
    }
    QVERIFY(pauseSeen);
    QVERIFY(resumeSeen);

    reply->deleteLater();
    server.close();
}

// ============================================================================
// 数据访问测试
// ============================================================================

void TestQCNetworkReply::testReadAll()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);

    auto data = reply->readAll();
    QVERIFY(data.has_value());
    QVERIFY(data->size() > 0);
    QVERIFY(data->contains("\"url\""));

    reply->deleteLater();
}

void TestQCNetworkReply::testReadAllWaitedAsyncBody()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);

    auto body = reply->readAll();
    QVERIFY(body.has_value());
    QVERIFY(body->size() > 0);

    reply->deleteLater();
}

void TestQCNetworkReply::testReadAllDrainsFinishedBuffer()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    const QByteArray body = QByteArrayLiteral("drain-contract-body");
    QCNetworkRequest request(
        QUrl(m_httpbinBaseUrl + QStringLiteral("/base64/ZHJhaW4tY29udHJhY3QtYm9keQ==")));

    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);
    QVERIFY(reply != nullptr);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->bytesAvailable(), static_cast<qint64>(body.size()));

    const auto firstDrain = reply->readAll();
    QVERIFY(firstDrain.has_value());
    QCOMPARE(*firstDrain, body);
    QCOMPARE(reply->bytesAvailable(), 0);

    const auto secondDrain = reply->readAll();
    QVERIFY(secondDrain.has_value());
    QVERIFY(secondDrain->isEmpty());

    const auto bodyAliasDrain = reply->readAll();
    QVERIFY(bodyAliasDrain.has_value());
    QVERIFY(bodyAliasDrain->isEmpty());

    reply->deleteLater();
}

void TestQCNetworkReply::testReadAllEmptyBodyRepeatable()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/status/204"));

    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);
    QVERIFY(reply != nullptr);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->bytesAvailable(), 0);

    const auto firstBody = reply->readAll();
    QVERIFY(firstBody.has_value());
    QVERIFY(firstBody->isEmpty());

    const auto secondBody = reply->readAll();
    QVERIFY(secondBody.has_value());
    QVERIFY(secondBody->isEmpty());

    const auto tailDrain = reply->readAll();
    QVERIFY(tailDrain.has_value());
    QVERIFY(tailDrain->isEmpty());

    reply->deleteLater();
}

void TestQCNetworkReply::testRawHeaders()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);

    auto headers = reply->rawHeaders();
    QVERIFY(headers.size() > 0);

    // 查找 Content-Type header
    bool foundContentType = false;
    for (const auto &pair : headers) {
        if (pair.first.toLower() == "content-type") {
            foundContentType = true;
            QVERIFY(pair.second.contains("json") || pair.second.contains("html"));
            break;
        }
    }
    QVERIFY(foundContentType);

    reply->deleteLater();
}

void TestQCNetworkReply::testBytesAvailable()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);

    qint64 available = reply->bytesAvailable();
    QVERIFY(available > 0);

    auto data = reply->readAll();
    QVERIFY(data.has_value());
    QCOMPARE(available, data->size());

    reply->deleteLater();
}

// ============================================================================
// 错误处理测试
// ============================================================================

void TestQCNetworkReply::testInvalidUrl()
{
    QCNetworkRequest request(QUrl("not-a-valid-url"));
    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);

    QVERIFY(reply->error() != NetworkError::NoError);
    QVERIFY(!reply->errorString().isEmpty());

    reply->deleteLater();
}

void TestQCNetworkReply::testNetworkError()
{
    // 使用不存在的域名模拟网络错误
    QCNetworkRequest request(QUrl("http://this-domain-does-not-exist-123456789.com"));
    // 避免在网络受限/DNS 异常环境下长时间阻塞导致用例超时
    request.setConnectTimeout(std::chrono::milliseconds(1000));
    request.setTimeout(std::chrono::milliseconds(3000));
    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);

    QVERIFY(reply->error() != NetworkError::NoError);
    QVERIFY(isCurlError(reply->error()));

    reply->deleteLater();
}

void TestQCNetworkReply::testHttpError404()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/status/404"));
    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);

    // 注意：libcurl 的 CURLOPT_FAILONERROR 会将 HTTP 错误转为 curl 错误
    // 所以可能返回 CURLE_HTTP_RETURNED_ERROR
    QVERIFY(reply->error() != NetworkError::NoError);

    reply->deleteLater();
}

void TestQCNetworkReply::testErrorString()
{
    // 使用 RFC 保留域名（.invalid）避免 DNS 劫持/搜索建议导致的语义漂移
    QCNetworkRequest request(QUrl("http://this-host-does-not-exist-12345.invalid"));
    // 避免在网络受限/DNS 异常环境下长时间阻塞导致用例超时
    request.setConnectTimeout(std::chrono::milliseconds(1000));
    request.setTimeout(std::chrono::milliseconds(3000));
    auto *reply = TestSupport::sendWaitedAsyncTestReply(*m_manager, request);

    QString errStr = reply->errorString();
    QVERIFY(!errStr.isEmpty());
    qDebug() << "Error string:" << errStr;

    reply->deleteLater();
}

// ============================================================================
// 信号测试
// ============================================================================

void TestQCNetworkReply::testFinishedSignal()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = m_manager->get(request);

    QSignalSpy spy(reply, &QCNetworkReply::finished);

    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));
    QCOMPARE(spy.count(), 1);

    reply->deleteLater();
}

void TestQCNetworkReply::testErrorSignal()
{
    // 使用 RFC 保留域名（.invalid）避免 DNS 劫持/搜索建议导致的语义漂移
    QCNetworkRequest request(QUrl("http://this-host-does-not-exist-12345.invalid"));
    // 避免在网络受限/DNS 异常环境下长时间阻塞导致用例超时
    request.setConnectTimeout(std::chrono::milliseconds(1000));
    request.setTimeout(std::chrono::milliseconds(3000));
    auto *reply = m_manager->get(request);

    QSignalSpy errorSpy(reply, QMetaMethod::fromSignal(&QCNetworkReply::errorOccurred));
    QSignalSpy finishedSpy(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished));

    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));

    QCOMPARE(errorSpy.count(), 1);
    QCOMPARE(finishedSpy.count(), 1);

    reply->deleteLater();
}

void TestQCNetworkReply::testProgressSignal()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/bytes/10240")); // 下载 10KB
    auto *reply = m_manager->get(request);

    QSignalSpy progressSpy(reply, &QCNetworkReply::downloadProgress);

    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));

    // 应该有进度信号（可能不止一次）
    QVERIFY(progressSpy.count() >= 1);

    if (progressSpy.count() > 0) {
        auto args       = progressSpy.last();
        qint64 received = args.at(0).toLongLong();
        qint64 total    = args.at(1).toLongLong();
        qDebug() << "Progress: received=" << received << ", total=" << total;
        QVERIFY(received > 0);
    }

    reply->deleteLater();
}

void TestQCNetworkReply::testStateChangedSignal()
{
    QVERIFY2(m_isHttpbinReachable, "httpbin preflight failed in initTestCase");

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    auto *reply = m_manager->get(request);

    QSignalSpy stateSpy(reply, &QCNetworkReply::stateChanged);

    QVERIFY(waitForSignal(reply, QMetaMethod::fromSignal(&QCNetworkReply::finished), 10000));

    // 应该有状态变化：Idle → Running → Finished
    QVERIFY(stateSpy.count() >= 1);

    reply->deleteLater();
}

void TestQCNetworkReply::testTerminalSignalsSynchronousDeleteStopFollowUp()
{
    const QCNetworkRequest request(QUrl(QStringLiteral("http://example.com/signal-safety")));

    {
        auto *owner = new QObject;
        QPointer<QObject> safeOwner(owner);
        QPointer<QCNetworkReply> reply(new QCNetworkReply(QCNetworkReply::TestOnlyKey{},
                                                          request,
                                                          HttpMethod::Get,
                                                          QByteArray(),
                                                          owner));
        QStringList signals;
        connect(reply, &QCNetworkReply::stateChanged, this, [owner, &signals]() {
            signals.append(QStringLiteral("stateChanged"));
            delete owner;
        });
        connect(reply, &QCNetworkReply::cancelled, this, [&signals]() {
            signals.append(QStringLiteral("cancelled"));
        });
        connect(reply, &QCNetworkReply::finished, this, [&signals]() {
            signals.append(QStringLiteral("finished"));
        });

        reply->cancel();
        QVERIFY(reply.isNull());
        QVERIFY(safeOwner.isNull());
        QCOMPARE(signals, QStringList{QStringLiteral("stateChanged")});
    }

    {
        QPointer<QCNetworkReply> reply(
            new QCNetworkReply(QCNetworkReply::TestOnlyKey{}, request, HttpMethod::Get));
        QStringList signals;
        connect(reply, &QCNetworkReply::errorOccurred, this, [&reply, &signals]() {
            signals.append(QStringLiteral("error"));
            delete reply.data();
        });
        connect(reply, &QCNetworkReply::finished, this, [&signals]() {
            signals.append(QStringLiteral("finished"));
        });

        reply->abortWithError(NetworkError::InvalidRequest);
        QVERIFY(reply.isNull());
        QCOMPARE(signals, QStringList{QStringLiteral("error")});
    }

    {
        QPointer<QCNetworkReply> reply(
            new QCNetworkReply(QCNetworkReply::TestOnlyKey{}, request, HttpMethod::Get));
        QStringList signals;
        connect(reply, &QCNetworkReply::cancelled, this, [&reply, &signals]() {
            signals.append(QStringLiteral("cancelled"));
            delete reply.data();
        });
        connect(reply, &QCNetworkReply::finished, this, [&signals]() {
            signals.append(QStringLiteral("finished"));
        });

        reply->cancel();
        QVERIFY(reply.isNull());
        QCOMPARE(signals, QStringList{QStringLiteral("cancelled")});
    }
}

QTEST_MAIN(TestQCNetworkReply)
#include "tst_QCNetworkReply.moc"
