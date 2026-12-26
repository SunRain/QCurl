/**
 * @file tst_QCNetworkDiagnosticsLocal.cpp
 * @brief 本地 deterministic diagnostics gate
 *
 * 只依赖本进程内的 localhost fixture，覆盖 DNS、TLS、HTTP probe 和 diagnose
 * 的可复核合同，不使用公网探测。
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkCancelToken.h"
#include "QCNetworkDiagnostics.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "private/QCNetworkDiagnosticsOperation_p.h"
#include "private/QCNetworkMockProvider_p.h"
#include "private/QCNetworkPing_p.h"
#include "qcurl_tls_test_server.h"
#include "test_source_paths.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFuture>
#include <QFutureWatcher>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonDocument>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSharedPointer>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslError>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QtTest/QtTest>

#include <thread>
#include <type_traits>
#include <utility>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <csignal>
#endif

using namespace QCurl;

static_assert(std::is_same_v<decltype(QCNetworkDiagnostics::resolveDNS(
                                 QStringLiteral("localhost"), QCNetworkDiagnosticsOptions{})),
                             QFuture<DiagResult>>,
              "Diagnostics must expose QFuture<DiagResult>");
static_assert(std::is_nothrow_move_constructible_v<DiagResult>);
static_assert(std::is_nothrow_move_assignable_v<DiagResult>);
static_assert(QTypeInfo<DiagResult>::isRelocatable);
static_assert(!noexcept(std::declval<DiagResult &>().setSuccess(true)));
static_assert(!noexcept(std::declval<DiagResult &>().setDurationMs(1)));
static_assert(noexcept(std::declval<DiagResult &>().swap(std::declval<DiagResult &>())));
static_assert(std::is_nothrow_move_constructible_v<QCNetworkDiagnosticsOptions>);
static_assert(std::is_nothrow_move_assignable_v<QCNetworkDiagnosticsOptions>);
static_assert(QTypeInfo<QCNetworkDiagnosticsOptions>::isRelocatable);
static_assert(noexcept(std::declval<QCNetworkDiagnosticsOptions &>().swap(
    std::declval<QCNetworkDiagnosticsOptions &>())));

namespace {

namespace adl {

// 阻断外围作用域查找，且不引入 std::swap；值类型必须提供可由 ADL 找到的交换函数。
void swap() = delete;

template<typename T>
void swapValues(T &left, T &right) noexcept(noexcept(swap(left, right)))
{
    swap(left, right);
}

static_assert(noexcept(swapValues(std::declval<DiagResult &>(), std::declval<DiagResult &>())));
static_assert(noexcept(swapValues(std::declval<QCNetworkDiagnosticsOptions &>(),
                                  std::declval<QCNetworkDiagnosticsOptions &>())));

} // namespace adl

QCNetworkDiagnosticsOptions diagnosticsOptions(int timeoutMs)
{
    QCNetworkDiagnosticsOptions options;
    QString error;
    const bool ok = options.setTimeout(std::chrono::milliseconds{timeoutMs}, &error);
    Q_ASSERT_X(ok, "diagnosticsOptions", qPrintable(error));
    return options;
}

QCNetworkDiagnosticsOptions diagnosticsOptions(int timeoutMs, int port)
{
    QCNetworkDiagnosticsOptions options = diagnosticsOptions(timeoutMs);
    QString error;
    const bool ok = options.setPort(port, &error);
    Q_ASSERT_X(ok, "diagnosticsOptions", qPrintable(error));
    return options;
}

DiagResult awaitDiagnostics(QFuture<DiagResult> future, int timeoutMs = 10000)
{
    QFutureWatcher<DiagResult> watcher;
    QSignalSpy finishedSpy(&watcher, &QFutureWatcher<DiagResult>::finished);
    watcher.setFuture(future);
    if (!future.isFinished()) {
        finishedSpy.wait(timeoutMs);
    }

    if (future.resultCount() == 1) {
        return future.result();
    }

    DiagResult failure;
    failure.setSuccess(false);
    failure.setSummary(QStringLiteral("诊断 Future 未在 watchdog 内完成"));
    failure.setErrorString(QStringLiteral("TestWatchdogTimeout"));
    return failure;
}

QString diagMessage(const DiagResult &result)
{
    QString message = result.toString().trimmed();
    if (!result.details().isEmpty()) {
        const QJsonDocument detailsJson = QJsonDocument::fromVariant(result.details());
        if (!detailsJson.isNull()) {
            message += QStringLiteral("\nJSON details: %1")
                           .arg(QString::fromUtf8(detailsJson.toJson(QJsonDocument::Compact)));
        }
    }
    return message;
}

QByteArray buildHttpResponse(int statusCode, const QByteArray &reason, const QByteArray &body)
{
    QByteArray response;
    response += "HTTP/1.1 " + QByteArray::number(statusCode) + " " + reason + "\r\n";
    response += "Content-Type: text/plain\r\n";
    response += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    response += "Connection: close\r\n\r\n";
    response += body;
    return response;
}

class LocalHttpServer final : public QObject
{
    Q_OBJECT

public:
    explicit LocalHttpServer(int responseDelayMs = 0, QObject *parent = nullptr)
        : QObject(parent)
        , m_responseDelayMs(responseDelayMs)
    {
        QObject::connect(&m_server, &QTcpServer::newConnection, this, [this]() {
            while (m_server.hasPendingConnections()) {
                QTcpSocket *socket = m_server.nextPendingConnection();
                if (!socket) {
                    continue;
                }
                setupSocket(socket);
            }
        });
    }

    bool start() { return m_server.listen(QHostAddress::LocalHost, 0); }

    QUrl url(const QString &path) const
    {
        return QUrl(QStringLiteral("http://localhost:%1%2").arg(m_server.serverPort()).arg(path));
    }

    QString errorString() const { return m_server.errorString(); }
    int requestCount() const { return m_requestCount; }
    QByteArray lastPath() const { return m_lastPath; }
    QByteArray lastTarget() const { return m_lastTarget; }
    QTcpSocket *lastRequestSocket() const { return m_lastRequestSocket.data(); }

private:
    Q_DISABLE_COPY_MOVE(LocalHttpServer)

    QByteArray responseForPath(const QByteArray &path) const
    {
        if (path == QByteArrayLiteral("/start")) {
            QUrl location = url(QStringLiteral("/end?step=last#last-fragment"));
            location.setUserName(QStringLiteral("last-user"));
            return QByteArrayLiteral("HTTP/1.1 302 Found\r\nLocation: ") + location.toEncoded()
                   + QByteArrayLiteral("\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        }
        if (path == QByteArrayLiteral("/missing")) {
            return buildHttpResponse(404, "Not Found", "missing");
        }
        return buildHttpResponse(200, "OK", "ok");
    }

    void setupSocket(QTcpSocket *socket)
    {
        auto requestBuffer = QSharedPointer<QByteArray>::create();
        auto handled       = QSharedPointer<bool>::create(false);

        QObject::connect(socket,
                         &QTcpSocket::readyRead,
                         socket,
                         [this, socket, requestBuffer, handled]() {
                             if (*handled) {
                                 return;
                             }

                             requestBuffer->append(socket->readAll());
                             const int headerEnd = requestBuffer->indexOf("\r\n\r\n");
                             if (headerEnd < 0) {
                                 return;
                             }

                             *handled = true;

                             const QByteArray requestLine
                                 = requestBuffer->left(headerEnd).split('\n').value(0).trimmed();
                             QList<QByteArray> parts  = requestLine.split(' ');
                             const QByteArray rawPath = parts.size() >= 2 ? parts.at(1).trimmed()
                                                                          : QByteArrayLiteral("/");
                             const int queryPos       = rawPath.indexOf('?');
                             m_lastTarget             = rawPath;
                             m_lastPath          = queryPos >= 0 ? rawPath.left(queryPos) : rawPath;
                             m_lastRequestSocket = socket;
                             ++m_requestCount;

                             const auto response = responseForPath(m_lastPath);
                             QTimer::singleShot(m_responseDelayMs,
                                                Qt::PreciseTimer,
                                                socket,
                                                [socket, response]() {
                                                    socket->write(response);
                                                    socket->flush();
                                                    socket->disconnectFromHost();
                                                });
                         });
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    }

    QTcpServer m_server;
    QPointer<QTcpSocket> m_lastRequestSocket;
    int m_requestCount = 0;
    QByteArray m_lastPath;
    QByteArray m_lastTarget;
    int m_responseDelayMs = 0;
};

QString tlsFixturePath(const QString &fileName)
{
    const QString relativePath = QStringLiteral("tests/qcurl/testdata/http2/%1").arg(fileName);
    return TestSourcePaths::sourcePath(relativePath);
}

} // namespace

class tst_QCNetworkDiagnosticsLocal : public QObject
{
    Q_OBJECT

public:
    tst_QCNetworkDiagnosticsLocal() = default;

private Q_SLOTS:
    void initTestCase();

    void resultFormattingPreservesCallerText();
    void resultSnapshotsSurviveMovesAndDetach();
    void movedOptionsKeepIndependentConnectionTargets();
    void testResolveDNSLocalhost();
    void reverseDnsRequiresIp_data();
    void reverseDnsRequiresIp();
    void reverseDnsLookupResult_data();
    void reverseDnsLookupResult();
#ifdef Q_OS_UNIX
    void tracerouteOutputFixture_data();
    void tracerouteOutputFixture();
    void processStopDefersDeletion_data();
    void processStopDefersDeletion();
    void processShutdownReapsResources_data();
    void processShutdownReapsResources();
#endif
    void operationShutdownCompletes_data();
    void operationShutdownCompletes();
    void stopHandlerReentrancyCompletes_data();
    void stopHandlerReentrancyCompletes();
    void testProbeHTTPLocalSuccess();
    void testProbeHTTPRedirect();
    void testProbeHTTPLocalNotFound();
    void testDiagnoseLocalHTTP();
    void testDiagnoseSslWarningRedactsUrl();
    void testCheckSSLLocalFixture_data();
    void testCheckSSLLocalFixture();
    void negotiatedTlsVersionIsReported_data();
    void negotiatedTlsVersionIsReported();
    void missingDispatcherCompletes_data();
    void missingDispatcherCompletes();
    void testHeartbeatDuringHttpProbe();
    void testTimeoutCompletesOnce();
    void testCancellationAndOwnerDestroyCompleteOnce();
    void testFutureCancellationStopsOperation();
    void testFutureCancellationDisconnectsActiveRequest();
    void testConcurrentDiagnosticsCompleteOnce();
    void testProcessFailureCompletesOnce();
    void pingLoopback_data();
    void pingLoopback();
    void pingOutputClassification_data();
    void pingOutputClassification();
    void testStaticAsyncSourceContract();

private:
    Q_DISABLE_COPY_MOVE(tst_QCNetworkDiagnosticsLocal)

    QString m_certPath;
    QString m_keyPath;
};

void tst_QCNetworkDiagnosticsLocal::initTestCase()
{
    m_certPath = tlsFixturePath(QStringLiteral("localhost.crt"));
    m_keyPath  = tlsFixturePath(QStringLiteral("localhost.key"));

    QVERIFY2(QFile::exists(m_certPath),
             qPrintable(QStringLiteral("缺少 TLS 证书: %1").arg(m_certPath)));
    QVERIFY2(QFile::exists(m_keyPath),
             qPrintable(QStringLiteral("缺少 TLS 私钥: %1").arg(m_keyPath)));
}

void tst_QCNetworkDiagnosticsLocal::resultFormattingPreservesCallerText()
{
    DiagResult result;
    result.setSuccess(false);
    result.setSummary(QStringLiteral("调用方摘要"));
    result.setErrorString(QStringLiteral("调用方错误"));
    result.setDetail(QStringLiteral("业务备注"), QStringLiteral("保留中文值"));
    result.setDurationMs(12);

    QCOMPARE(result.toString(),
             QStringLiteral("❌ 调用方摘要\n"
                            "Details:\n"
                            "  业务备注: 保留中文值\n"
                            "Duration: 12ms\n"
                            "Error: 调用方错误\n"));
}

void tst_QCNetworkDiagnosticsLocal::resultSnapshotsSurviveMovesAndDetach()
{
    const auto future         = QCNetworkDiagnostics::resolveDNS(QStringLiteral("127.0.0.1"),
                                                                 diagnosticsOptions(1000));
    const DiagResult snapshot = awaitDiagnostics(future);
    QVERIFY2(snapshot.success(), qPrintable(diagMessage(snapshot)));

    DiagResult successUpdate(snapshot);
    successUpdate.setSuccess(false);
    DiagResult durationUpdate(snapshot);
    durationUpdate.setDurationMs(snapshot.durationMs() + 17);
    DiagResult moved(std::move(durationUpdate));
    DiagResult destination(successUpdate);
    destination = std::move(moved);
    destination.setDetail(QStringLiteral("consumerNote"), QStringLiteral("changed"));
    adl::swapValues(destination, successUpdate);
    DiagResult &self = successUpdate;
    successUpdate    = std::move(self);
    durationUpdate   = snapshot;

    QVERIFY(snapshot.success());
    QCOMPARE(snapshot.durationMs(), future.result().durationMs());
    QVERIFY(!future.result().details().contains(QStringLiteral("consumerNote")));
    QVERIFY(!destination.success());
    QCOMPARE(destination.durationMs(), snapshot.durationMs());
    QVERIFY(successUpdate.success());
    QCOMPARE(successUpdate.durationMs(), snapshot.durationMs() + 17);
    QCOMPARE(successUpdate.details().value(QStringLiteral("consumerNote")).toString(),
             QStringLiteral("changed"));
    QCOMPARE(durationUpdate.details(), snapshot.details());
}

void tst_QCNetworkDiagnosticsLocal::movedOptionsKeepIndependentConnectionTargets()
{
    QTcpServer firstServer;
    QTcpServer secondServer;
    QVERIFY2(firstServer.listen(QHostAddress::LocalHost), qPrintable(firstServer.errorString()));
    QVERIFY2(secondServer.listen(QHostAddress::LocalHost), qPrintable(secondServer.errorString()));
    QSignalSpy firstConnections(&firstServer, &QTcpServer::newConnection);
    QSignalSpy secondConnections(&secondServer, &QTcpServer::newConnection);

    const auto original = diagnosticsOptions(1000, firstServer.serverPort());
    QCNetworkDiagnosticsOptions configured(original);
    QVERIFY(configured.setPort(secondServer.serverPort()));
    QCNetworkDiagnosticsOptions moved(std::move(configured));
    QCNetworkDiagnosticsOptions destination(original);
    destination = std::move(moved);
    QCNetworkDiagnosticsOptions swapped(original);
    adl::swapValues(destination, swapped);
    QCNetworkDiagnosticsOptions &self = swapped;
    swapped                           = std::move(self);

    const QCNetworkDiagnosticsOptions *const optionsList[] = {&original, &destination, &swapped};
    for (const auto *options : optionsList) {
        const auto result = awaitDiagnostics(
            QCNetworkDiagnostics::testConnection(QStringLiteral("127.0.0.1"), *options));
        QVERIFY2(result.success(), qPrintable(diagMessage(result)));
        const int expectedPort = options == &swapped ? secondServer.serverPort()
                                                     : firstServer.serverPort();
        QCOMPARE(result.details().value(QStringLiteral("port")).toInt(), expectedPort);
    }
    QTRY_COMPARE_WITH_TIMEOUT(firstConnections.count(), 2, 1000);
    QTRY_COMPARE_WITH_TIMEOUT(secondConnections.count(), 1, 1000);
}

void tst_QCNetworkDiagnosticsLocal::pingLoopback_data()
{
    QTest::addColumn<int>("milliseconds");
    QTest::addColumn<QByteArray>("locale");
    QTest::newRow("default") << 5000 << QByteArray("C");
    QTest::newRow("subsecond") << 250 << QByteArray("C");
    QTest::newRow("chinese-locale") << 250 << QByteArray("zh_CN.UTF-8");
}

void tst_QCNetworkDiagnosticsLocal::pingLoopback()
{
    QFETCH(int, milliseconds);
    QFETCH(QByteArray, locale);
    const auto old     = qgetenv("LC_ALL");
    const auto restore = qScopeGuard([old] { qputenv("LC_ALL", old); });
    qputenv("LC_ALL", locale);
    auto options = diagnosticsOptions(milliseconds);
    QVERIFY(options.setPingCount(2));
    const auto result = awaitDiagnostics(QCNetworkDiagnostics::ping("127.0.0.1", options));
    QVERIFY2(result.success(), qPrintable(diagMessage(result)));
    QCOMPARE(result.details().value("packetsSent").toInt(), 2);
    QCOMPARE(result.details().value("packetsReceived").toInt(), 2);
    QCOMPARE(result.details().value("processExitCode").toInt(), 0);
    qInfo().noquote() << diagMessage(result);
}

void tst_QCNetworkDiagnosticsLocal::pingOutputClassification_data()
{
    QTest::addColumn<QByteArray>("output");
    QTest::addColumn<int>("exitCode");
    QTest::addColumn<int>("received");
    QTest::addColumn<qint64>("averageRtt");
    QTest::newRow("command-error") << QByteArray("ping: invalid argument") << 2 << -1 << qint64{-1};
    QTest::newRow("unparseable") << QByteArray("unknown format") << 0 << -1 << qint64{-1};
    QTest::newRow("real-loss") << QByteArray("2 packets transmitted, 0 received, 100% packet loss")
                               << 1 << 0 << qint64{-1};
    QTest::newRow("windows-english")
        << QByteArray("Reply from 127.0.0.1: bytes=32 time<1ms TTL=128\nReply from 127.0.0.1: "
                      "bytes=32 time=2ms TTL=128\nPackets: Sent = 2, Received = 2, Lost = 0")
        << 0 << 2 << qint64{1};
    QTest::newRow("windows-chinese")
        << QString::fromUtf8(
               "来自 127.0.0.1 的回复: 字节=32 时间<1ms TTL=128\n来自 127.0.0.1 的回复: 字节=32 "
               "时间=2ms TTL=128\n数据包: 已发送 = 2，已接收 = 2，丢失 = 0")
               .toUtf8()
        << 0 << 2 << qint64{1};
    QTest::newRow("fractional-rtt")
        << QByteArray("time=0.062 ms\ntime=12.987 ms\n2 packets transmitted, 2 received") << 0 << 2
        << qint64{6};
    QTest::newRow("integer-average-remainder")
        << QByteArray("time=1.9 ms\ntime=3.9 ms\n2 packets transmitted, 2 received") << 0 << 2
        << qint64{2};
    QTest::newRow("malformed-dot")
        << QByteArray("time=. ms\n1 packets transmitted, 1 received") << 0 << 1 << qint64{-1};
    QTest::newRow("malformed-multiple-dots")
        << QByteArray("time=1.2.3 ms\n1 packets transmitted, 1 received") << 0 << 1 << qint64{-1};
    QTest::newRow("rtt-int64-limit")
        << QByteArray("time=9223372036854775808 ms\n1 packets transmitted, 1 received") << 0 << 1
        << qint64{-1};
    QTest::newRow("rtt-int64-max-rounds-up")
        << QByteArray("time=9223372036854775807 ms\n1 packets transmitted, 1 received") << 0 << 1
        << qint64{-1};
    QTest::newRow("rtt-double-overflow") << (QByteArray("time=") + QByteArray(400, '9')
                                             + QByteArray(" ms\n1 packets transmitted, 1 received"))
                                         << 0 << 1 << qint64{-1};
    QTest::newRow("rtt-largest-double-in-range")
        << QByteArray("time=9223372036854774784 ms\n1 packets transmitted, 1 received") << 0 << 1
        << qint64{9223372036854774784LL};
    QTest::newRow("rtt-sum-overflow")
        << QByteArray("time=6000000000000000000 ms\ntime=6000000000000000000 ms\n"
                      "2 packets transmitted, 2 received")
        << 0 << 2 << qint64{6000000000000000000LL};
}

void tst_QCNetworkDiagnosticsLocal::pingOutputClassification()
{
    QFETCH(QByteArray, output);
    QFETCH(int, exitCode);
    QFETCH(int, received);
    QFETCH(qint64, averageRtt);
#ifdef Q_OS_UNIX
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QFile script(dir.filePath("ping"));
    QVERIFY(script.open(QIODevice::WriteOnly));
    const auto content = QByteArray("#!/bin/sh\n/bin/cat <<'QCURL_PING'\n") + output
                         + "\nQCURL_PING\nexit " + QByteArray::number(exitCode) + "\n";
    QCOMPARE(script.write(content), content.size());
    script.close();
    QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    const auto old     = qgetenv("PATH");
    const auto restore = qScopeGuard([old] { qputenv("PATH", old); });
    qputenv("PATH", dir.path().toUtf8());
    auto options = diagnosticsOptions(250);
    QVERIFY(options.setPingCount(2));
    const auto result = awaitDiagnostics(QCNetworkDiagnostics::ping("127.0.0.1", options));
#else
    const auto result = Internal::pingProcessResult("127.0.0.1",
                                                    "127.0.0.1",
                                                    QString::fromUtf8(output),
                                                    exitCode);
#endif
    QCOMPARE(result.success(), averageRtt >= 0);
    QCOMPARE(result.details().value("processExitCode").toInt(), exitCode);
    if (averageRtt >= 0) {
        QCOMPARE(result.details().value("avgRTT").toLongLong(), averageRtt);
    } else {
        QVERIFY(!result.details().contains("rttList"));
        QVERIFY(!result.details().contains("avgRTT"));
        if (received > 0) {
            QCOMPARE(result.errorString(), QStringLiteral("Failed to parse Ping RTT"));
        }
    }
    if (received < 0) {
        QVERIFY(!result.summary().contains("100%"));
        QVERIFY(!result.details().contains("lossRate"));
        QVERIFY(!result.errorString().isEmpty());
    } else {
        QCOMPARE(result.details().value("packetsReceived").toInt(), received);
        QCOMPARE(result.details().value("lossRate").toDouble(), received ? 0.0 : 100.0);
    }
}

void tst_QCNetworkDiagnosticsLocal::testResolveDNSLocalhost()
{
    const auto result = awaitDiagnostics(
        QCNetworkDiagnostics::resolveDNS(QStringLiteral("localhost"), diagnosticsOptions(1000)));

    QVERIFY2(result.success(), qPrintable(diagMessage(result)));
    QCOMPARE(result.details().value(QStringLiteral("hostname")).toString(),
             QStringLiteral("localhost"));
    QVERIFY(result.details()
                .value(QStringLiteral("ipv4"))
                .toStringList()
                .contains(QStringLiteral("127.0.0.1")));

    // CI/preflight 未配置 PTR。系统查询验证有界且只完成一次，名称分类由下方数据表覆盖。
    QFutureWatcher<DiagResult> watcher;
    QSignalSpy finished(&watcher, &QFutureWatcher<DiagResult>::finished);
    const auto future = QCNetworkDiagnostics::reverseDNS(QStringLiteral("127.0.0.1"),
                                                         diagnosticsOptions(1000));
    watcher.setFuture(future);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 2000);
    QVERIFY(future.isFinished());
    QCOMPARE(future.resultCount(), 1);
    const auto reverse = future.result();
    QVERIFY(reverse.durationMs() >= 0 && reverse.durationMs() < 2000);
    if (reverse.success()) {
        const auto name = reverse.details().value(QStringLiteral("hostname")).toString();
        QVERIFY(!name.isEmpty());
        QVERIFY(QHostAddress(name).isNull());
        QVERIFY(reverse.errorString().isEmpty());
    } else {
        QVERIFY(!reverse.errorString().isEmpty());
        QVERIFY(!reverse.summary().isEmpty());
    }
    QCoreApplication::processEvents();
    QCOMPARE(finished.size(), 1);
    QCOMPARE(future.resultCount(), 1);
    qInfo() << "system reverse DNS" << reverse.success() << reverse.errorString();
}

void tst_QCNetworkDiagnosticsLocal::reverseDnsRequiresIp_data()
{
    QTest::addColumn<QString>("target");
    QTest::newRow("hostname") << QStringLiteral("localhost");
    QTest::newRow("empty") << QString();
    QTest::newRow("invalid-ipv4") << QStringLiteral("256.256.256.256");
}

void tst_QCNetworkDiagnosticsLocal::reverseDnsRequiresIp()
{
    QFETCH(QString, target);
    const auto future = QCNetworkDiagnostics::reverseDNS(target, diagnosticsOptions(1000));
    const auto result = awaitDiagnostics(future);

    QVERIFY2(!result.success(), qPrintable(diagMessage(result)));
    QCOMPARE(result.errorString(), QStringLiteral("Invalid IP address"));
    QCOMPARE(result.details().value(QStringLiteral("ip")).toString(), target);
    QCOMPARE(future.resultCount(), 1);
}

void tst_QCNetworkDiagnosticsLocal::reverseDnsLookupResult_data()
{
    QTest::addColumn<QString>("ip");
    QTest::addColumn<QString>("hostname");
    QTest::addColumn<bool>("success");
    QTest::addColumn<int>("lookupError");
    QTest::newRow("ipv4-name") << QStringLiteral("127.0.0.1")
                               << QStringLiteral("loopback.example.test") << true
                               << int(QHostInfo::NoError);
    QTest::newRow("ipv6-name") << QStringLiteral("::1") << QStringLiteral("loopback6.example.test")
                               << true << int(QHostInfo::NoError);
    QTest::newRow("empty-name") << QStringLiteral("127.0.0.1") << QString() << false
                                << int(QHostInfo::NoError);
    QTest::newRow("numeric-ipv4") << QStringLiteral("127.0.0.1") << QStringLiteral("127.0.0.1")
                                  << false << int(QHostInfo::NoError);
    QTest::newRow("numeric-ipv6-alternate-spelling")
        << QStringLiteral("::1") << QStringLiteral("0:0:0:0:0:0:0:1") << false
        << int(QHostInfo::NoError);
    QTest::newRow("host-not-found")
        << QStringLiteral("127.0.0.1") << QString() << false << int(QHostInfo::HostNotFound);
    QTest::newRow("resolver-error")
        << QStringLiteral("::1") << QStringLiteral("ignored.example.test") << false
        << int(QHostInfo::UnknownError);
}

void tst_QCNetworkDiagnosticsLocal::reverseDnsLookupResult()
{
    QFETCH(QString, ip);
    QFETCH(QString, hostname);
    QFETCH(bool, success);
    QFETCH(int, lookupError);
    QHostInfo info;
    info.setHostName(hostname);
    info.setError(static_cast<QHostInfo::HostInfoError>(lookupError));
    if (lookupError != QHostInfo::NoError) {
        info.setErrorString(QStringLiteral("controlled resolver error"));
    }
    const auto result = Internal::dnsLookupResult(ip, info, true);
    QCOMPARE(result.success(), success);
    QCOMPARE(result.details().value(QStringLiteral("ip")).toString(), ip);
    if (success) {
        QCOMPARE(result.details().value(QStringLiteral("hostname")).toString(), hostname);
        QVERIFY(result.errorString().isEmpty());
    } else {
        QCOMPARE(result.errorString(),
                 lookupError == QHostInfo::NoError
                     ? QStringLiteral("No host name available for IP address")
                     : QStringLiteral("controlled resolver error"));
        QVERIFY(!result.details().contains(QStringLiteral("hostname")));
    }
}

#ifdef Q_OS_UNIX
void tst_QCNetworkDiagnosticsLocal::tracerouteOutputFixture_data()
{
    QTest::addColumn<QString>("target");
    QTest::addColumn<QByteArray>("output");
    QTest::addColumn<int>("exitCode");
    QTest::addColumn<bool>("success");
    QTest::newRow("ipv4") << QStringLiteral("127.0.0.1")
                          << QByteArrayLiteral(
                                 "traceroute to localhost (127.0.0.1), 30 hops max\n"
                                 " 1  localhost (127.0.0.1)  1.25 ms  2.50 ms  3.75 ms\n")
                          << 0 << true;
    QTest::newRow("ipv6-equivalent-address")
        << QStringLiteral("::1")
        << QByteArrayLiteral("traceroute to localhost (::1), 30 hops max\n"
                             " 1  localhost (0:0:0:0:0:0:0:1)  1.25 ms  2.50 ms  3.75 ms\n")
        << 0 << true;
    QTest::newRow("no-hops") << QStringLiteral("127.0.0.1")
                             << QByteArrayLiteral("unknown traceroute output\n") << 0 << false;
    QTest::newRow("invalid-address")
        << QStringLiteral("127.0.0.1")
        << QByteArrayLiteral(" 1  localhost (not-an-ip)  1 ms  2 ms  3 ms\n") << 0 << false;
    QTest::newRow("command-failure")
        << QStringLiteral("127.0.0.1")
        << QByteArrayLiteral(" 1  localhost (127.0.0.1)  1 ms  2 ms  3 ms\n") << 2 << false;
}

void tst_QCNetworkDiagnosticsLocal::tracerouteOutputFixture()
{
    QFETCH(QString, target);
    QFETCH(QByteArray, output);
    QFETCH(int, exitCode);
    QFETCH(bool, success);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QFile script(directory.filePath(QStringLiteral("traceroute")));
    QVERIFY(script.open(QIODevice::WriteOnly));
    const QByteArray content = QByteArrayLiteral("#!/bin/sh\n/bin/cat <<'QCURL_TRACEROUTE'\n")
                               + output + QByteArrayLiteral("QCURL_TRACEROUTE\nexit ")
                               + QByteArray::number(exitCode) + '\n';
    QCOMPARE(script.write(content), content.size());
    script.close();
    QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    const bool wasSet         = qEnvironmentVariableIsSet("PATH");
    const QByteArray previous = qgetenv("PATH");
    const auto restore        = qScopeGuard([wasSet, previous] {
        if (wasSet) {
            qputenv("PATH", previous);
        } else {
            qunsetenv("PATH");
        }
    });
    QVERIFY(qputenv("PATH", QFile::encodeName(directory.path())));
    auto options = diagnosticsOptions(250);
    QVERIFY(options.setTracerouteMaxHops(1));
    const auto future = QCNetworkDiagnostics::traceroute(target, options);
    const auto result = awaitDiagnostics(future, 3000);
    QVERIFY2(result.success() == success, qPrintable(diagMessage(result)));
    QCOMPARE(future.resultCount(), 1);
    QCOMPARE(result.details().value(QStringLiteral("processExitCode")).toInt(), exitCode);
    if (success) {
        const auto hops = result.details().value(QStringLiteral("hops")).value<QList<QVariantMap>>();
        QCOMPARE(hops.size(), 1);
        QCOMPARE(result.details().value(QStringLiteral("totalHops")).toInt(), 1);
        QVERIFY(result.details().value(QStringLiteral("reachedDestination")).toBool());
        const auto &hop = hops.first();
        QCOMPARE(QHostAddress(hop.value(QStringLiteral("ip")).toString()), QHostAddress(target));
        QCOMPARE(hop.value(QStringLiteral("hopNumber")).toInt(), 1);
        QCOMPARE(hop.value(QStringLiteral("hostname")).toString(), QStringLiteral("localhost"));
        QCOMPARE(hop.value(QStringLiteral("rtt1")).toLongLong(), qint64(1));
        QCOMPARE(hop.value(QStringLiteral("rtt2")).toLongLong(), qint64(2));
        QCOMPARE(hop.value(QStringLiteral("rtt3")).toLongLong(), qint64(3));
        QCOMPARE(hop.value(QStringLiteral("avgRTT")).toLongLong(), qint64(2));
        QVERIFY(result.errorString().isEmpty());
    } else if (exitCode == 0) {
        QCOMPARE(result.details().value(QStringLiteral("totalHops")).toInt(), 0);
        QCOMPARE(result.errorString(), QStringLiteral("Unable to parse traceroute output"));
    } else {
        QVERIFY(!result.details().contains(QStringLiteral("hops")));
        QVERIFY(result.errorString().contains(QStringLiteral("command failed")));
    }
}
#endif

void tst_QCNetworkDiagnosticsLocal::testProbeHTTPLocalSuccess()
{
    LocalHttpServer server;
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    const auto result = awaitDiagnostics(
        QCNetworkDiagnostics::probeHTTP(server.url(QStringLiteral("/health")),
                                        diagnosticsOptions(3000)));

    QVERIFY2(result.success(), qPrintable(diagMessage(result)));
    QCOMPARE(result.details().value(QStringLiteral("statusCode")).toInt(), 200);
    QCOMPARE(server.requestCount(), 1);
    QCOMPARE(server.lastPath(), QByteArrayLiteral("/health"));
}

void tst_QCNetworkDiagnosticsLocal::testProbeHTTPRedirect()
{
    LocalHttpServer server;
    QVERIFY2(server.start(), qPrintable(server.errorString()));
    QUrl start = server.url(QStringLiteral("/start?step=first#first-fragment"));
    start.setUserName(QStringLiteral("first-user"));

    const auto result = awaitDiagnostics(
        QCNetworkDiagnostics::probeHTTP(start, diagnosticsOptions(3000)));
    QVERIFY2(result.success(), qPrintable(diagMessage(result)));
    QCOMPARE(server.requestCount(), 2);
    QCOMPARE(server.lastTarget(), QByteArrayLiteral("/end?step=last"));
    QCOMPARE(result.details().value(QStringLiteral("statusCode")).toInt(), 200);
    QCOMPARE(result.details().value(QStringLiteral("url")).toString(),
             server.url(QStringLiteral("/start")).toString());
    QCOMPARE(result.details().value(QStringLiteral("finalURL")).toString(),
             server.url(QStringLiteral("/end")).toString());

    QCNetworkAccessManager manager;
    QCNetworkRequest request(start);
    request.setFollowLocation(true);
    auto *reply = manager.get(request);
    QVERIFY(reply);
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 3000);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(server.requestCount(), 4);
    QCOMPARE(server.lastTarget(), QByteArrayLiteral("/end?step=last"));
    QCOMPARE(reply->url(), start);
}

void tst_QCNetworkDiagnosticsLocal::testProbeHTTPLocalNotFound()
{
    LocalHttpServer server;
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    const auto result = awaitDiagnostics(
        QCNetworkDiagnostics::probeHTTP(server.url(QStringLiteral("/missing")),
                                        diagnosticsOptions(3000)));

    QVERIFY2(!result.success(), qPrintable(diagMessage(result)));
    QVERIFY2(result.summary().contains(QStringLiteral("HTTP probe failed")),
             qPrintable(diagMessage(result)));
    QCOMPARE(result.details().value(QStringLiteral("statusCode")).toInt(), 404);
    QCOMPARE(result.details().value(QStringLiteral("finalURL")).toString(),
             server.url(QStringLiteral("/missing")).toString());
    QCOMPARE(server.requestCount(), 1);
    QCOMPARE(server.lastPath(), QByteArrayLiteral("/missing"));
}

void tst_QCNetworkDiagnosticsLocal::testDiagnoseLocalHTTP()
{
    LocalHttpServer server;
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    QUrl diagnosticUrl = server.url(QStringLiteral("/diagnose"));
    diagnosticUrl.setUserName(QStringLiteral("probe-user"));
    diagnosticUrl.setPassword(QStringLiteral("probe-password"));
    diagnosticUrl.setQuery(QStringLiteral("token=probe-query"));
    diagnosticUrl.setFragment(QStringLiteral("probe-fragment"));
    const auto result = awaitDiagnostics(
        QCNetworkDiagnostics::diagnose(diagnosticUrl, diagnosticsOptions(3000)));

    QVERIFY2(result.success(), qPrintable(diagMessage(result)));
    QCOMPARE(result.details().value(QStringLiteral("overallHealth")).toString(),
             QStringLiteral("excellent"));
    QVERIFY(result.details().contains(QStringLiteral("dns")));
    QVERIFY(result.details().contains(QStringLiteral("connection")));
    QVERIFY(result.details().contains(QStringLiteral("http")));
    QVERIFY(!result.details().contains(QStringLiteral("ssl")));

    const QVariantMap dnsResult = result.details().value(QStringLiteral("dns")).toMap();
    const QVariantMap connectionResult = result.details().value(QStringLiteral("connection")).toMap();
    const QVariantMap httpResult = result.details().value(QStringLiteral("http")).toMap();
    QVERIFY2(dnsResult.value(QStringLiteral("success")).toBool(), qPrintable(diagMessage(result)));
    QVERIFY2(connectionResult.value(QStringLiteral("success")).toBool(),
             qPrintable(diagMessage(result)));
    QVERIFY2(httpResult.value(QStringLiteral("success")).toBool(), qPrintable(diagMessage(result)));
    QCOMPARE(httpResult.value(QStringLiteral("statusCode")).toInt(), 200);
    QVERIFY(!result.summary().contains(QStringLiteral("probe-user")));
    QVERIFY(!result.summary().contains(QStringLiteral("probe-password")));
    QVERIFY(!result.summary().contains(QStringLiteral("probe-query")));
    QVERIFY(!result.summary().contains(QStringLiteral("probe-fragment")));
    const QString nestedUrl = httpResult.value(QStringLiteral("url")).toString();
    QVERIFY(!nestedUrl.contains(QStringLiteral("probe-user")));
    QVERIFY(!nestedUrl.contains(QStringLiteral("probe-password")));
    QVERIFY(!nestedUrl.contains(QStringLiteral("probe-query")));
    QVERIFY(!nestedUrl.contains(QStringLiteral("probe-fragment")));
    QCOMPARE(server.lastTarget(), QByteArrayLiteral("/diagnose?token=probe-query"));
    QCOMPARE(server.lastPath(), QByteArrayLiteral("/diagnose"));
}

void tst_QCNetworkDiagnosticsLocal::testDiagnoseSslWarningRedactsUrl()
{
    // Real TCP/TLS probes reach an untrusted local certificate. Mock only the HTTP success.
    static bool enabled = false;
    static QUrl captured;
    static const Internal::QCNetworkMockProvider
        provider{[](const QCNetworkAccessManager *) -> void * {
                     return enabled ? &captured : nullptr;
                 },
                 [](void *) { return false; },
                 nullptr,
                 nullptr,
                 [](void *, HttpMethod, const QUrl &) { return true; },
                 [](void *, HttpMethod, const QUrl &url, Internal::QCNetworkMockData &data) {
                     captured        = url;
                     data.response   = "ok";
                     data.statusCode = 200;
                     return true;
                 },
                 [](void *) { return 0; }};
    QVERIFY(installNetworkMockProvider(&provider));
    enabled            = true;
    const auto restore = qScopeGuard([] { enabled = false; });
    LocalTlsServer server(m_certPath, m_keyPath);
    QVERIFY(server.start());
    QUrl url(QStringLiteral("https://localhost:%1/diagnose").arg(server.port()));
    url.setUserName("probe-user");
    url.setPassword("probe-password");
    url.setQuery("token=probe-query");
    url.setFragment("probe-fragment");
    const auto result = awaitDiagnostics(
        QCNetworkDiagnostics::diagnose(url, diagnosticsOptions(1000)));
    QVERIFY2(result.success(), qPrintable(diagMessage(result)));
    QCOMPARE(result.details().value("overallHealth").toString(), QStringLiteral("warning"));
    QVERIFY(!result.details().value("ssl").toMap().value("success").toBool());
    const auto http = result.details().value("http").toMap();
    // 模拟响应没有原生传输地址，不能把起始地址当成最终地址。
    QVERIFY(!http.contains(QStringLiteral("finalURL")));
    for (const auto &secret : {"probe-user", "probe-password", "probe-query", "probe-fragment"}) {
        QVERIFY(!result.summary().contains(QLatin1String(secret)));
        QVERIFY(!http.value("url").toString().contains(QLatin1String(secret)));
    }
    QCOMPARE(captured, url);
}

void tst_QCNetworkDiagnosticsLocal::testCheckSSLLocalFixture_data()
{
    QTest::addColumn<QString>("certificateName");
    QTest::addColumn<QSslError>("expectedError");
    QTest::newRow("trusted-valid")
        << QStringLiteral("diagnostics-valid.crt") << QSslError(QSslError::NoError);
    QTest::newRow("expired-leaf") << QStringLiteral("diagnostics-expired.crt")
                                  << QSslError(QSslError::CertificateExpired);
    QTest::newRow("untrusted-self-signed") << QStringLiteral("diagnostics-selfsigned.crt")
                                           << QSslError(QSslError::SelfSignedCertificate);
}

void tst_QCNetworkDiagnosticsLocal::testCheckSSLLocalFixture()
{
    QFETCH(QString, certificateName);
    QFETCH(QSslError, expectedError);
    const auto authorities = QSslCertificate::fromPath(
        tlsFixturePath(QStringLiteral("diagnostics-ca.crt")));
    const auto certificates = QSslCertificate::fromPath(tlsFixturePath(certificateName));
    QCOMPARE(authorities.size(), 1);
    QCOMPARE(certificates.size(), 1);
    const auto &certificate = certificates.first();
    const auto now          = QDateTime::currentDateTimeUtc();
    QVERIFY(authorities.first().effectiveDate() < now && authorities.first().expiryDate() > now);
    QVERIFY(certificate.effectiveDate() < now);
    QCOMPARE(certificate.expiryDate() < now, expectedError.error() == QSslError::CertificateExpired);
    QCOMPARE(certificate.issuerInfo(QSslCertificate::CommonName),
             expectedError.error() == QSslError::SelfSignedCertificate
                 ? certificate.subjectInfo(QSslCertificate::CommonName)
                 : authorities.first().subjectInfo(QSslCertificate::CommonName));
    QVERIFY(certificate.subjectAlternativeNames()
                .values(QSsl::DnsEntry)
                .contains(QStringLiteral("localhost")));

    const auto previous = QSslConfiguration::defaultConfiguration();
    const auto restore  = qScopeGuard(
        [previous] { QSslConfiguration::setDefaultConfiguration(previous); });
    auto configuration = previous;
    // 只信任夹具 CA，隔离系统信任库；不关闭被测客户端的证书校验。
    configuration.setCaCertificates(authorities);
    configuration.setPeerVerifyMode(QSslSocket::VerifyPeer);
    QSslConfiguration::setDefaultConfiguration(configuration);
    LocalTlsServer server(tlsFixturePath(certificateName), m_keyPath);
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    const auto result = awaitDiagnostics(
        QCNetworkDiagnostics::checkSSL(QStringLiteral("localhost"),
                                       diagnosticsOptions(4000, server.port())));
    QCOMPARE(server.connectionCount(), 1);
    QVERIFY(!result.details().value(QStringLiteral("timedOut")).toBool());
    const auto errors = result.details().value(QStringLiteral("sslErrors")).toStringList();
    if (expectedError.error() == QSslError::NoError) {
        QVERIFY2(result.success(), qPrintable(diagMessage(result)));
        QVERIFY(result.details().value(QStringLiteral("verified")).toBool());
        QVERIFY(!result.details().value(QStringLiteral("issuer")).toString().isEmpty());
        QVERIFY(!result.details().value(QStringLiteral("subject")).toString().isEmpty());
        QVERIFY(errors.isEmpty());
    } else {
        QVERIFY2(!result.success(), qPrintable(diagMessage(result)));
        QCOMPARE(errors, QStringList{expectedError.errorString()});
    }
}

void tst_QCNetworkDiagnosticsLocal::negotiatedTlsVersionIsReported_data()
{
    QTest::addColumn<QSsl::SslProtocol>("protocol");
    QTest::addColumn<QString>("version");
    // 旧版本仅用于本地诊断复现，不改变产品的 TLS 默认安全策略。
    QT_WARNING_PUSH
    QT_WARNING_DISABLE_DEPRECATED
    QTest::newRow("tls-1.0") << QSsl::TlsV1_0 << QStringLiteral("TLSv1.0");
    QTest::newRow("tls-1.1") << QSsl::TlsV1_1 << QStringLiteral("TLSv1.1");
    QT_WARNING_POP
    QTest::newRow("tls-1.2") << QSsl::TlsV1_2 << QStringLiteral("TLSv1.2");
    QTest::newRow("tls-1.3") << QSsl::TlsV1_3 << QStringLiteral("TLSv1.3");
}

void tst_QCNetworkDiagnosticsLocal::negotiatedTlsVersionIsReported()
{
    QFETCH(QSsl::SslProtocol, protocol);
    QFETCH(QString, version);
    QVERIFY(QSslSocket::supportsSsl());
    QFile certificateFile(m_certPath);
    QVERIFY(certificateFile.open(QIODevice::ReadOnly));
    const QSslCertificate certificate(certificateFile.readAll(), QSsl::Pem);
    QVERIFY(!certificate.isNull());

    const auto previous = QSslConfiguration::defaultConfiguration();
    const auto restore  = qScopeGuard(
        [previous] { QSslConfiguration::setDefaultConfiguration(previous); });
    auto configuration = previous;
    configuration.setCaCertificates({certificate});
    configuration.setProtocol(protocol);
    if (QSslSocket::activeBackend() == QStringLiteral("openssl")) {
        configuration.setBackendConfigurationOption(QByteArrayLiteral("CipherString"),
                                                    QByteArrayLiteral("DEFAULT:@SECLEVEL=0"));
    }
    QSslConfiguration::setDefaultConfiguration(configuration);
    configuration.setPeerVerifyMode(QSslSocket::VerifyNone);
    LocalTlsServer server(m_certPath, m_keyPath);
    server.setTlsConfiguration(configuration);
    // 保留服务端握手后立即关闭的行为，断连不应被报告为握手失败。
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    const auto future = QCNetworkDiagnostics::checkSSL(QStringLiteral("localhost"),
                                                       diagnosticsOptions(2000, server.port()));
    const auto result = awaitDiagnostics(future);
    QVERIFY2(result.success(), qPrintable(diagMessage(result)));
    QVERIFY(future.isFinished());
    QCOMPARE(future.resultCount(), 1);
    QVERIFY2(result.errorString().isEmpty(), qPrintable(diagMessage(result)));
    QVERIFY(result.details().value(QStringLiteral("verified")).toBool());
    QCOMPARE(result.details().value(QStringLiteral("tlsVersion")).toString(), version);
    QCOMPARE(server.connectionCount(), 1);
}

void tst_QCNetworkDiagnosticsLocal::missingDispatcherCompletes_data()
{
    QTest::addColumn<QString>("operation");
    QTest::addColumn<QString>("target");
    QTest::newRow("dns") << QStringLiteral("dns") << QStringLiteral("127.0.0.1");
    QTest::newRow("tcp") << QStringLiteral("tcp") << QStringLiteral("127.0.0.1:80");
    QTest::newRow("ping") << QStringLiteral("ping") << QStringLiteral("127.0.0.1");
}

void tst_QCNetworkDiagnosticsLocal::missingDispatcherCompletes()
{
    QFETCH(QString, operation);
    QFETCH(QString, target);
    QFuture<DiagResult> future;
    // 普通线程没有 Qt 事件分发器；不得启动底层 I/O 或留下未完成的 Future。
    std::thread caller([&] {
        const auto options = diagnosticsOptions(1000, 80);
        if (operation == QStringLiteral("dns")) {
            future = QCNetworkDiagnostics::resolveDNS(QStringLiteral("127.0.0.1"), options);
        } else if (operation == QStringLiteral("tcp")) {
            future = QCNetworkDiagnostics::testConnection(QStringLiteral("127.0.0.1"), options);
        } else {
            future = QCNetworkDiagnostics::ping(QStringLiteral("127.0.0.1"), options);
        }
    });
    caller.join();
    QVERIFY(future.isFinished());
    QCOMPARE(future.resultCount(), 1);
    const auto result = future.result();
    QVERIFY(!result.success());
    QCOMPARE(result.errorString(), QStringLiteral("DispatchFailed"));
    QCOMPARE(result.details().value(QStringLiteral("target")).toString(), target);
}

void tst_QCNetworkDiagnosticsLocal::testHeartbeatDuringHttpProbe()
{
    LocalHttpServer server(120);
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    int heartbeatCount = 0;
    QTimer heartbeat;
    heartbeat.setInterval(5);
    connect(&heartbeat, &QTimer::timeout, this, [&heartbeatCount]() { ++heartbeatCount; });
    heartbeat.start();

    auto future       = QCNetworkDiagnostics::probeHTTP(server.url(QStringLiteral("/heartbeat")),
                                                        diagnosticsOptions(1000));
    const auto result = awaitDiagnostics(future, 3000);
    heartbeat.stop();

    QVERIFY2(result.success(), qPrintable(diagMessage(result)));
    QVERIFY2(heartbeatCount >= 5, "异步 HTTP 诊断期间 GUI heartbeat 未持续运行");
    QCOMPARE(future.resultCount(), 1);
}

void tst_QCNetworkDiagnosticsLocal::testTimeoutCompletesOnce()
{
    LocalHttpServer server(300);
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    auto future       = QCNetworkDiagnostics::probeHTTP(server.url(QStringLiteral("/timeout")),
                                                        diagnosticsOptions(40));
    const auto result = awaitDiagnostics(future, 2000);

    QVERIFY(!result.success());
    QVERIFY(result.details().value(QStringLiteral("timedOut")).toBool());
    QCOMPARE(result.errorString(), QStringLiteral("Timeout"));
    QCOMPARE(future.resultCount(), 1);
}

void tst_QCNetworkDiagnosticsLocal::testCancellationAndOwnerDestroyCompleteOnce()
{
    LocalHttpServer server(300);
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    auto *owner       = new QObject;
    auto *cancelToken = new QCNetworkCancelToken(owner);
    auto future       = QCNetworkDiagnostics::probeHTTP(server.url(QStringLiteral("/cancel")),
                                                        diagnosticsOptions(1000),
                                                        cancelToken);
    delete owner;

    const auto result = awaitDiagnostics(future, 2000);
    QVERIFY(!result.success());
    QVERIFY(result.details().value(QStringLiteral("cancelled")).toBool());
    QCOMPARE(result.errorString(), QStringLiteral("Cancelled"));
    QCOMPARE(future.resultCount(), 1);
}

void tst_QCNetworkDiagnosticsLocal::testFutureCancellationStopsOperation()
{
    LocalHttpServer server(300);
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    auto future = QCNetworkDiagnostics::probeHTTP(server.url(QStringLiteral("/future-cancel")),
                                                  diagnosticsOptions(1000));
    future.cancel();

    QFutureWatcher<DiagResult> watcher;
    QSignalSpy finishedSpy(&watcher, &QFutureWatcher<DiagResult>::finished);
    watcher.setFuture(future);
    if (!future.isFinished()) {
        QVERIFY(finishedSpy.wait(2000));
    }
    QVERIFY(future.isCanceled());
    QVERIFY(future.isFinished());
    QCOMPARE(future.resultCount(), 0);
}

void tst_QCNetworkDiagnosticsLocal::testFutureCancellationDisconnectsActiveRequest()
{
    constexpr int kResponseDelayMs = 600;
    LocalHttpServer server(kResponseDelayMs);
    QVERIFY2(server.start(), qPrintable(server.errorString()));
    QElapsedTimer elapsed;
    elapsed.start();
    auto future = QCNetworkDiagnostics::probeHTTP(server.url(QStringLiteral("/in-flight")),
                                                  diagnosticsOptions(3000));
    QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 1, kResponseDelayMs);
    auto *socket = server.lastRequestSocket();
    QVERIFY(socket);
    QCOMPARE(socket->state(), QAbstractSocket::ConnectedState);
    QSignalSpy disconnected(socket, &QTcpSocket::disconnected);
    QSignalSpy written(socket, &QTcpSocket::bytesWritten);
    future.cancel();

    QTRY_COMPARE_WITH_TIMEOUT(disconnected.size(), 1, kResponseDelayMs);
    QCOMPARE(written.size(), 0);
    QVERIFY(elapsed.elapsed() < kResponseDelayMs);
    QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 1000);
    QVERIFY(future.isCanceled());
    QCOMPARE(future.resultCount(), 0);

    // 回包定时器随连接销毁；越过原定时刻只验证终态保持不变。
    QTest::qWait(kResponseDelayMs + 1);
    QVERIFY(future.isCanceled());
    QVERIFY(future.isFinished());
    QCOMPARE(future.resultCount(), 0);
    QCOMPARE(server.requestCount(), 1);
}

void tst_QCNetworkDiagnosticsLocal::testConcurrentDiagnosticsCompleteOnce()
{
    QList<QFuture<DiagResult>> futures;
    for (int index = 0; index < 8; ++index) {
        futures.append(QCNetworkDiagnostics::resolveDNS(QStringLiteral("localhost"),
                                                        diagnosticsOptions(1000)));
    }

    for (QFuture<DiagResult> &future : futures) {
        const auto result = awaitDiagnostics(future, 3000);
        QVERIFY2(result.success(), qPrintable(diagMessage(result)));
        QCOMPARE(future.resultCount(), 1);
    }
}

void tst_QCNetworkDiagnosticsLocal::testProcessFailureCompletesOnce()
{
    const QByteArray previousPath = qgetenv("PATH");
    qputenv("PATH", QByteArrayLiteral("/definitely-missing-qcurl-diagnostics"));
    auto future = QCNetworkDiagnostics::ping(QStringLiteral("localhost"), diagnosticsOptions(100));
    const auto result = awaitDiagnostics(future, 3000);
    qputenv("PATH", previousPath);

    QVERIFY(!result.success());
    QVERIFY(!result.errorString().isEmpty());
    QCOMPARE(future.resultCount(), 1);
}

#ifdef Q_OS_UNIX
void tst_QCNetworkDiagnosticsLocal::processShutdownReapsResources_data()
{
    QTest::addColumn<QString>("mode");
    QTest::addColumn<QString>("command");
    QTest::newRow("thread-ping") << QStringLiteral("thread") << QStringLiteral("ping");
    QTest::newRow("thread-traceroute") << QStringLiteral("thread") << QStringLiteral("traceroute");
    QTest::newRow("application-ping") << QStringLiteral("application") << QStringLiteral("ping");
    QTest::newRow("application-traceroute")
        << QStringLiteral("application") << QStringLiteral("traceroute");
    QTest::newRow("cancel-with-blocked-reaper")
        << QStringLiteral("cancel") << QStringLiteral("ping");
    QTest::newRow("global-pool-saturated-and-cleared")
        << QStringLiteral("saturated") << QStringLiteral("ping");
    QTest::newRow("cancel-starting-ping") << QStringLiteral("starting") << QStringLiteral("ping");
    QTest::newRow("cancel-starting-traceroute")
        << QStringLiteral("starting") << QStringLiteral("traceroute");
    QTest::newRow("worker-stops-after-application-destruction")
        << QStringLiteral("application-worker") << QStringLiteral("ping");
}

void tst_QCNetworkDiagnosticsLocal::processShutdownReapsResources()
{
    QFETCH(QString, mode);
    QFETCH(QString, command);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QFile script(directory.filePath(command));
    QVERIFY(script.open(QIODevice::WriteOnly));
    const QByteArray content = "#!/bin/sh\nprintf '%s\\n' \"$$\" > \"$0.started\"\n"
                               "exec /bin/sleep 30\n";
    QCOMPARE(script.write(content), content.size());
    script.close();
    QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("PATH"), directory.path());
    QProcess probe;
    probe.setProcessEnvironment(environment);
    // Starting 钩子的 PID 记录独立于子进程脚本，避免取消时两个写入方互相截断。
    const auto markerSuffix = mode == QStringLiteral("starting") ? QStringLiteral(".starting")
                                                                 : QStringLiteral(".started");
    probe.start(QCoreApplication::applicationDirPath()
                    + QStringLiteral("/qcnetwork_diagnostics_shutdown_probe"),
                {mode, script.fileName() + markerSuffix, command});
    QVERIFY(probe.waitForFinished(8000));
    const QByteArray output = probe.readAllStandardOutput() + probe.readAllStandardError();
    QVERIFY2(probe.exitStatus() == QProcess::NormalExit, output.constData());
    QVERIFY2(probe.exitCode() == 0, output.constData());
    QVERIFY2(output.contains("child_reaped=1 live_objects=0"), output.constData());
    QVERIFY2(!output.contains("QProcess: Destroyed while process"), output.constData());
}

void tst_QCNetworkDiagnosticsLocal::processStopDefersDeletion_data()
{
    QTest::addColumn<bool>("cancel");
    QTest::newRow("cancel-running-process") << true;
    QTest::newRow("timeout-running-process") << false;
}

void tst_QCNetworkDiagnosticsLocal::processStopDefersDeletion()
{
    QFETCH(bool, cancel);
    QTest::failOnWarning(
        QRegularExpression(QStringLiteral("^QProcess: Destroyed while process.*still running")));
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QFile script(directory.filePath(QStringLiteral("ping")));
    QVERIFY(script.open(QIODevice::WriteOnly));
    const QByteArray content = "#!/bin/sh\nprintf '%s\\n' \"$$\" > \"$0.started\"\n"
                               "exec /bin/sleep 30\n";
    QCOMPARE(script.write(content), content.size());
    script.close();
    QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    const bool pathWasSet         = qEnvironmentVariableIsSet("PATH");
    const QByteArray previousPath = qgetenv("PATH");
    const auto restore            = qScopeGuard([pathWasSet, previousPath] {
        if (pathWasSet) {
            qputenv("PATH", previousPath);
        } else {
            qunsetenv("PATH");
        }
    });
    QVERIFY(qputenv("PATH", QFile::encodeName(directory.path())));
    QCNetworkCancelToken token;
    auto options = diagnosticsOptions(1);
    QVERIFY(options.setPingCount(1));
    auto future = QCNetworkDiagnostics::ping(QStringLiteral("127.0.0.1"), options, &token);
    QFile marker(script.fileName() + QStringLiteral(".started"));
    QTRY_VERIFY_WITH_TIMEOUT(marker.exists(), 3000);
    QVERIFY(marker.open(QIODevice::ReadOnly));
    bool validPid = false;
    const int pid = marker.readAll().trimmed().toInt(&validPid);
    QVERIFY(validPid && pid > 0);
    marker.close();
    if (cancel) {
        QCOMPARE(token.cancel(), QCNetworkCancelToken::CommandResult::Applied);
        // 先处理 owner 的延迟删除，复现尚未收到进程退出通知的销毁窗口。
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    const auto result = awaitDiagnostics(future, 8000);
    QCOMPARE(result.errorString(), cancel ? QStringLiteral("Cancelled") : QStringLiteral("Timeout"));
    QVERIFY(result.details()
                .value(cancel ? QStringLiteral("cancelled") : QStringLiteral("timedOut"))
                .toBool());
    QCOMPARE(future.resultCount(), 1);
    QVERIFY(result.timestamp().isValid());
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QTRY_VERIFY_WITH_TIMEOUT(::kill(static_cast<pid_t>(pid), 0) == -1 && errno == ESRCH, 3000);
}
#endif

void tst_QCNetworkDiagnosticsLocal::operationShutdownCompletes_data()
{
    QTest::addColumn<QString>("shutdown");
    QTest::newRow("owner-thread-finished") << QStringLiteral("thread");
    QTest::newRow("application-about-to-quit") << QStringLiteral("application");
    QTest::newRow("unfinished-owner-destroyed") << QStringLiteral("destructor");
}

void tst_QCNetworkDiagnosticsLocal::operationShutdownCompletes()
{
    QFETCH(QString, shutdown);
    QFuture<DiagResult> future;
    int cancellations          = 0;
    bool finishedAtShutdown    = false;
    bool destroyed             = false;
    const auto createOperation = [&] {
        auto *state = new Internal::DiagnosticsOperation(QStringLiteral("Controlled"),
                                                         QStringLiteral("localhost"),
                                                         30000,
                                                         nullptr);
        future      = state->future();
        state->setCancelHandler([&, state] {
            ++cancellations;
            state->cancel();
        });
        connect(state, &QObject::destroyed, [&] { destroyed = true; });
        return state;
    };
    if (shutdown == QStringLiteral("thread")) {
        QThread ownerThread;
        auto *context = new QObject;
        context->moveToThread(&ownerThread);
        connect(&ownerThread, &QThread::finished, context, &QObject::deleteLater);
        connect(&ownerThread, &QThread::started, context, [&] {
            auto *state = createOperation();
            connect(&ownerThread, &QThread::finished, state, [&, state] {
                finishedAtShutdown = future.isFinished();
                // 先记录关闭结果，再清理尚未自动收尾的无父对象。
                state->deleteLater();
            });
            QTimer::singleShot(0, context, [&] { ownerThread.quit(); });
        });
        ownerThread.start();
        QVERIFY(ownerThread.wait(3000));
    } else {
        QPointer<Internal::DiagnosticsOperation> state(createOperation());
        if (shutdown == QStringLiteral("destructor")) {
            delete state.data();
        } else {
            QTimer::singleShot(0, QCoreApplication::instance(), &QCoreApplication::quit);
            QCOMPARE(QCoreApplication::exec(), 0);
        }
        finishedAtShutdown = future.isFinished();
        delete state.data();
    }
    QVERIFY(finishedAtShutdown);
    QVERIFY(destroyed);
    QCOMPARE(cancellations, 1);
    QCOMPARE(future.resultCount(), 1);
    const auto result = future.result();
    QCOMPARE(result.errorString(),
             shutdown == QStringLiteral("destructor") ? QStringLiteral("OwnerDestroyed")
                                                      : QStringLiteral("Cancelled"));
    QVERIFY(!result.success());
    QVERIFY(result.timestamp().isValid());
}

void tst_QCNetworkDiagnosticsLocal::stopHandlerReentrancyCompletes_data()
{
    QTest::addColumn<bool>("timeout");
    QTest::addColumn<QString>("action");
    QTest::newRow("cancel-reenters") << false << QStringLiteral("reenter");
    QTest::newRow("cancel-destroys") << false << QStringLiteral("destroy");
    QTest::newRow("cancel-finishes") << false << QStringLiteral("finish");
    QTest::newRow("timeout-reenters") << true << QStringLiteral("reenter");
    QTest::newRow("timeout-destroys") << true << QStringLiteral("destroy");
    QTest::newRow("timeout-finishes") << true << QStringLiteral("finish");
}

void tst_QCNetworkDiagnosticsLocal::stopHandlerReentrancyCompletes()
{
    QFETCH(bool, timeout);
    QFETCH(QString, action);
    QPointer<Internal::DiagnosticsOperation> state(
        new Internal::DiagnosticsOperation(QStringLiteral("Controlled"),
                                           QStringLiteral("localhost"),
                                           timeout ? 20 : 30000,
                                           nullptr));
    auto future                 = state->future();
    int handlerCalls            = 0;
    int destructorCancellations = 0;
    const auto handler          = [&, state] {
        ++handlerCalls;
        if (action == QStringLiteral("destroy")) {
            delete state.data();
        } else if (action == QStringLiteral("finish")) {
            DiagResult result;
            result.setSuccess(true);
            result.setSummary(QStringLiteral("由停止回调完成"));
            state->finish(std::move(result));
        } else {
            state->cancel();
        }
    };
    if (timeout) {
        state->setTimeoutHandler(handler);
        state->setCancelHandler([&] { ++destructorCancellations; });
    } else {
        state->setCancelHandler(handler);
        state->cancel();
    }
    const auto result = awaitDiagnostics(future, 1000);
    QCOMPARE(handlerCalls, 1);
    QCOMPARE(destructorCancellations, timeout && action == QStringLiteral("destroy") ? 1 : 0);
    QCOMPARE(future.resultCount(), 1);
    QVERIFY(result.timestamp().isValid());
    if (action == QStringLiteral("finish")) {
        QVERIFY(result.success());
        QCOMPARE(result.summary(), QStringLiteral("由停止回调完成"));
    } else {
        QCOMPARE(result.errorString(),
                 action == QStringLiteral("destroy") ? QStringLiteral("OwnerDestroyed")
                 : timeout                           ? QStringLiteral("Timeout")
                                                     : QStringLiteral("Cancelled"));
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(!state);
}

void tst_QCNetworkDiagnosticsLocal::testStaticAsyncSourceContract()
{
    const QStringList sourceFiles = {
        QStringLiteral("src/QCNetworkDiagnostics.cpp"),
        QStringLiteral("src/QCNetworkDiagnosticsConnectivity.cpp"),
        QStringLiteral("src/QCNetworkDiagnosticsProcess.cpp"),
        QStringLiteral("src/private/QCNetworkDiagnosticsOperation.cpp"),
    };

    QByteArray implementation;
    for (const QString &relativePath : sourceFiles) {
        QFile source(TestSourcePaths::sourcePath(relativePath));
        QVERIFY2(source.open(QIODevice::ReadOnly), qPrintable(source.errorString()));
        implementation.append(source.readAll());
    }

    QVERIFY(!implementation.contains("QEventLoop"));
    // 取消调用的非阻塞性与关闭后的最终释放由真实进程回归验证；后台收割允许同步等待。
    QVERIFY(!implementation.contains("QNetworkAccessManager"));
    QVERIFY(implementation.contains("QCNetworkAccessManager"));
    QVERIFY(implementation.contains("QHostInfo::lookupHost"));
    QVERIFY(implementation.contains("QProcess::finished"));
}

QTEST_MAIN(tst_QCNetworkDiagnosticsLocal)
#include "tst_QCNetworkDiagnosticsLocal.moc"
