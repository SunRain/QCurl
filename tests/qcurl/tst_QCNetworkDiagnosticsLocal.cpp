/**
 * @file tst_QCNetworkDiagnosticsLocal.cpp
 * @brief 本地 deterministic diagnostics gate
 *
 * 只依赖本进程内的 localhost fixture，覆盖 DNS、TLS、HTTP probe 和 diagnose
 * 的可复核合同，不使用公网探测。
 */

#include "QCNetworkCancelToken.h"
#include "QCNetworkDiagnostics.h"
#include "private/QCNetworkDiagnosticsOperation_p.h"
#include "private/QCNetworkMockProvider_p.h"
#include "private/QCNetworkPing_p.h"
#include "qcurl_tls_test_server.h"
#include "test_source_paths.h"

#include <QByteArray>
#include <QFile>
#include <QFuture>
#include <QFutureWatcher>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QSharedPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest/QtTest>

#include <type_traits>

using namespace QCurl;

static_assert(std::is_same_v<decltype(QCNetworkDiagnostics::resolveDNS(
                                 QStringLiteral("localhost"), QCNetworkDiagnosticsOptions{})),
                             QFuture<DiagResult>>,
              "Diagnostics must expose QFuture<DiagResult>");

namespace {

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

private:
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
                             m_lastPath = queryPos >= 0 ? rawPath.left(queryPos) : rawPath;
                             ++m_requestCount;

                             const QByteArray path = m_lastPath;
                             QTimer::singleShot(m_responseDelayMs, socket, [socket, path]() {
                                 const bool notFound = path == QByteArrayLiteral("/missing");
                                 const QByteArray response
                                     = notFound ? buildHttpResponse(404, "Not Found", "missing")
                                                : buildHttpResponse(200, "OK", "ok");
                                 socket->write(response);
                                 socket->flush();
                                 socket->disconnectFromHost();
                             });
                         });
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    }

    QTcpServer m_server;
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

private Q_SLOTS:
    void initTestCase();

    void testResolveDNSLocalhost();
    void reverseDnsRequiresIp_data();
    void reverseDnsRequiresIp();
    void reverseDnsLookupResult_data();
    void reverseDnsLookupResult();
#ifdef Q_OS_UNIX
    void tracerouteOutputFixture_data();
    void tracerouteOutputFixture();
#endif
    void testProbeHTTPLocalSuccess();
    void testProbeHTTPLocalNotFound();
    void testDiagnoseLocalHTTP();
    void testDiagnoseSslWarningRedactsUrl();
    void testCheckSSLLocalFixture();
    void testHeartbeatDuringHttpProbe();
    void testTimeoutCompletesOnce();
    void testCancellationAndOwnerDestroyCompleteOnce();
    void testFutureCancellationStopsOperation();
    void testConcurrentDiagnosticsCompleteOnce();
    void testProcessFailureCompletesOnce();
    void pingLoopback_data();
    void pingLoopback();
    void pingOutputClassification_data();
    void pingOutputClassification();
    void testStaticAsyncSourceContract();

private:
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
    QTest::newRow("command-error") << QByteArray("ping: invalid argument") << 2 << -1;
    QTest::newRow("unparseable") << QByteArray("unknown format") << 0 << -1;
    QTest::newRow("real-loss") << QByteArray("2 packets transmitted, 0 received, 100% packet loss")
                               << 1 << 0;
    QTest::newRow("windows-english")
        << QByteArray("Reply from 127.0.0.1: bytes=32 time<1ms TTL=128\nReply from 127.0.0.1: "
                      "bytes=32 time=2ms TTL=128\nPackets: Sent = 2, Received = 2, Lost = 0")
        << 0 << 2;
    QTest::newRow("windows-chinese")
        << QString::fromUtf8(
               "来自 127.0.0.1 的回复: 字节=32 时间<1ms TTL=128\n来自 127.0.0.1 的回复: 字节=32 "
               "时间=2ms TTL=128\n数据包: 已发送 = 2，已接收 = 2，丢失 = 0")
               .toUtf8()
        << 0 << 2;
}

void tst_QCNetworkDiagnosticsLocal::pingOutputClassification()
{
    QFETCH(QByteArray, output);
    QFETCH(int, exitCode);
    QFETCH(int, received);
    const auto parsed = Internal::pingProcessResult("127.0.0.1",
                                                    "127.0.0.1",
                                                    QString::fromUtf8(output),
                                                    exitCode);
    QCOMPARE(parsed.success(), received > 0);
    if (received > 0) {
        QCOMPARE(parsed.details().value("avgRTT").toLongLong(), 1);
    }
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
    const auto result = parsed;
#endif
    QCOMPARE(result.success(), received > 0);
    QCOMPARE(result.details().value("processExitCode").toInt(), exitCode);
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
        QCOMPARE(result.errorString(), QStringLiteral("无法解析路由信息"));
    } else {
        QVERIFY(!result.details().contains(QStringLiteral("hops")));
        QVERIFY(result.errorString().contains(QStringLiteral("命令执行失败")));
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

void tst_QCNetworkDiagnosticsLocal::testProbeHTTPLocalNotFound()
{
    LocalHttpServer server;
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    const auto result = awaitDiagnostics(
        QCNetworkDiagnostics::probeHTTP(server.url(QStringLiteral("/missing")),
                                        diagnosticsOptions(3000)));

    QVERIFY2(!result.success(), qPrintable(diagMessage(result)));
    QVERIFY2(result.summary().contains(QStringLiteral("HTTP 探测失败")),
             qPrintable(diagMessage(result)));
    QCOMPARE(result.details().value(QStringLiteral("statusCode")).toInt(), 404);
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
    for (const auto &secret : {"probe-user", "probe-password", "probe-query", "probe-fragment"}) {
        QVERIFY(!result.summary().contains(QLatin1String(secret)));
        QVERIFY(!http.value("url").toString().contains(QLatin1String(secret)));
    }
    QCOMPARE(captured, url);
}

void tst_QCNetworkDiagnosticsLocal::testCheckSSLLocalFixture()
{
    LocalTlsServer server(m_certPath, m_keyPath);
    QVERIFY2(server.start(), qPrintable(server.errorString()));

    const auto result = awaitDiagnostics(
        QCNetworkDiagnostics::checkSSL(QStringLiteral("localhost"),
                                       diagnosticsOptions(4000, server.port())));

    QVERIFY2(server.connectionCount() > 0, "本地 TLS fixture 未收到任何连接");
    QVERIFY(!result.details().value(QStringLiteral("timedOut")).toBool());

    if (result.success()) {
        QVERIFY2(result.details().value(QStringLiteral("verified")).toBool(),
                 qPrintable(diagMessage(result)));
        QVERIFY(!result.details().value(QStringLiteral("issuer")).toString().isEmpty());
        QVERIFY(!result.details().value(QStringLiteral("subject")).toString().isEmpty());
        return;
    }

    QVERIFY2(result.summary().contains(QStringLiteral("SSL 握手失败")),
             qPrintable(diagMessage(result)));
    QVERIFY(result.details().contains(QStringLiteral("sslErrors"))
            || !result.errorString().isEmpty());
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
    QVERIFY(!implementation.contains("waitFor"));
    QVERIFY(!implementation.contains("QNetworkAccessManager"));
    QVERIFY(implementation.contains("QCNetworkAccessManager"));
    QVERIFY(implementation.contains("QHostInfo::lookupHost"));
    QVERIFY(implementation.contains("QProcess::finished"));
}

QTEST_MAIN(tst_QCNetworkDiagnosticsLocal)
#include "tst_QCNetworkDiagnosticsLocal.moc"
