/**
 * @file tst_QCNetworkProxy.cpp
 * @brief 验证代理配置、TLS 选项和错误路径的稳定合同。
 *
 * 该套件覆盖本地 TLS/HTTPS proxy 正负控制、配置值语义、能力策略及连接失败。
 */

#include "tst_QCNetworkProxy.h"

#include "QCBlockingNetworkClient.h"
#include "QCCurlHandleManager.h"
#include "QCNetworkAccessManager.h"
#include "QCNetworkError.h"
#include "QCNetworkProxyConfig.h"
#include "QCNetworkReply.h"
#include "QCNetworkReply_p.h"
#include "QCNetworkRequest.h"
#include "QCNetworkSslConfig.h"
#include "QCNetworkTimeoutConfig.h"
#include "private/QCCurlOptionAdapter_p.h"
#include "private/QCNetworkRequestPolicy_p.h"
#include "qcnetwork_connect_test_proxy.h"
#include "qcurl_http_script_server.h"
#include "test_source_paths.h"

#include <QCoreApplication>
#include <QHostAddress>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QtTest>

#include <chrono>
#include <curl/curl.h>
#include <optional>

using namespace QCurl;

namespace {

constexpr char kCapabilityError[] = "QCURL_TEST_FORCE_CAPABILITY_ERROR";

[[nodiscard]] auto preserveCapabilityError()
{
    return qScopeGuard([previous = qgetenv(kCapabilityError)]() {
        const bool restored = previous.isNull() ? qunsetenv(kCapabilityError)
                                                : qputenv(kCapabilityError, previous);
        if (!restored) {
            QTest::qFail("无法恢复代理能力注入变量", __FILE__, __LINE__);
        }
    });
}

constexpr char kProxyChild[] = "QCURL_T11_PROXY_CHILD";

/// 预期来自本地线路，客户端返回值和两端实收必须各自独立成立。
struct ProxyPathCase
{
    const char *name;
    const char *mode;
    const char *bypass;
    int originRequests;
    int environmentRequests;
    int explicitRequests;
    int status         = 200;
    NetworkError error = NetworkError::NoError;
    int nativeCode     = CURLE_OK;
};

struct ProxyPathServers
{
    explicit ProxyPathServers(int status)
        : origin({HttpScriptServer::response(status, "origin")})
        , environment({HttpScriptServer::response(status, "environment")})
        , explicitProxy({HttpScriptServer::response(status, "explicit")})
    {}

    HttpScriptServer origin;
    HttpScriptServer environment;
    HttpScriptServer explicitProxy;
};

QProcessEnvironment isolatedProxyEnvironment()
{
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto &key : environment.keys()) {
        if (key.endsWith(QStringLiteral("_proxy"), Qt::CaseInsensitive)
            || key.startsWith(QStringLiteral("QCURL_TEST_FORCE_"))) {
            environment.remove(key);
        }
    }
    return environment;
}

QCNetworkRequest proxyChildRequest()
{
    QCNetworkRequest request(QUrl(qEnvironmentVariable("QCURL_T11_ORIGIN")));
    request.setTimeout(std::chrono::seconds(3));
    request.setRawHeader("X-T11-Path", "local-only");
    const auto mode = qgetenv("QCURL_T11_MODE");
    if (mode == "implicit") {
        return request;
    }
    const QUrl endpoint(qEnvironmentVariable("QCURL_T11_EXPLICIT"));
    QCNetworkProxyConfig proxy;
    proxy.setType(mode == "none" ? QCNetworkProxyConfig::ProxyType::None
                                 : QCNetworkProxyConfig::ProxyType::Http);
    proxy.setHostName(mode == "invalid-host" ? endpoint.toString() : endpoint.host());
    proxy.setPort(mode == "invalid-port" ? 0 : quint16(endpoint.port()));
    if (mode == "invalid-type") {
        proxy.setType(static_cast<QCNetworkProxyConfig::ProxyType>(999));
    }
    request.setProxyConfig(proxy);
    return request;
}

size_t appendNativeProxyBody(char *data, size_t size, size_t count, void *output)
{
    const auto bytes = size * count;
    static_cast<QByteArray *>(output)->append(data, static_cast<qsizetype>(bytes));
    return bytes;
}

void verifyProxyObservation(NetworkError error,
                            int status,
                            const std::optional<int> &nativeCode,
                            const QByteArray &body)
{
    qInfo().noquote() << "T11 client=" << qEnvironmentVariable(kProxyChild) << "HTTP=" << status
                      << "error=" << static_cast<int>(error) << "native="
                      << (nativeCode ? QString::number(*nativeCode) : QStringLiteral("null"))
                      << "body=" << body;
    QCOMPARE(status, qEnvironmentVariableIntValue("QCURL_T11_STATUS"));
    QCOMPARE(static_cast<int>(error), qEnvironmentVariableIntValue("QCURL_T11_ERROR"));
    const bool rejected     = qgetenv("QCURL_T11_MODE").startsWith("invalid-");
    const auto expectedCode = rejected ? std::optional<int>{}
                                       : std::optional<int>{
                                             qEnvironmentVariableIntValue("QCURL_T11_NATIVE")};
    QCOMPARE(nativeCode, expectedCode);
    QCOMPARE(body, qgetenv("QCURL_T11_BODY"));
}

void configureNativeProxyChild(CURL *easy, const QCNetworkRequest &request)
{
    if (const auto proxy = request.proxyConfig()) {
        const bool direct = proxy->type() == QCNetworkProxyConfig::ProxyType::None;
        const auto host   = proxy->hostName().toUtf8();
        QCOMPARE(curl_easy_setopt(easy, CURLOPT_PROXY, direct ? "" : host.constData()), CURLE_OK);
        if (!direct) {
            QCOMPARE(curl_easy_setopt(easy, CURLOPT_PROXYPORT, long(proxy->port())), CURLE_OK);
            QCOMPARE(curl_easy_setopt(easy, CURLOPT_NOPROXY, ""), CURLE_OK);
        }
    }
}

void verifyNativeProxyChild(const QCNetworkRequest &request)
{
    // easy 先析构，避免 cleanup 仍持有已释放的 header list 或回调存储。
    QByteArray body;
    Internal::CurlOptions::CurlSlistOwner headers(
        curl_slist_append(nullptr, "X-T11-Path: local-only"));
    QVERIFY(headers);
    QCCurlHandleManager owner;
    QVERIFY2(owner.isValid(), qPrintable(owner.initializationError()));
    auto *easy     = owner.handle();
    const auto url = request.url().toEncoded();
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_URL, url.constData()), CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 3000L), CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, appendNativeProxyBody), CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_WRITEDATA, &body), CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers.get()), CURLE_OK);
    configureNativeProxyChild(easy, request);
    if (QTest::currentTestFailed()) {
        return;
    }
    const auto code = curl_easy_perform(easy);
    long status     = 0;
    QCOMPARE(curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status), CURLE_OK);
    const auto error = code == CURLE_OK ? fromHttpCode(status) : fromCurlCode(code);
    verifyProxyObservation(error, int(status), int(code), body);
}

void verifyPublicProxyChild(const QCNetworkRequest &request)
{
    if (qgetenv(kProxyChild) == "blocking") {
        QCBlockingNetworkClient::Options options;
        options.setApplicationThreadPolicy(
            QCBlockingNetworkClient::ApplicationThreadPolicy::AllowForCliOrTests);
        const auto result = QCBlockingNetworkClient(options).get(request);
        verifyProxyObservation(result.error(),
                               result.statusCode(),
                               result.diagnosticCurlCode(),
                               result.body());
        return;
    }
    QCNetworkAccessManager manager;
    auto *reply = manager.get(request);
    QVERIFY(reply);
    const auto destroy = qScopeGuard([reply] { reply->deleteLater(); });
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 5000);
    verifyProxyObservation(reply->error(),
                           reply->httpStatusCode(),
                           reply->diagnosticCurlCode(),
                           reply->readAll().value_or(QByteArray{}));
}

quint16 closedLoopbackPort()
{
    QTcpServer listener;
    if (!listener.listen(QHostAddress::LocalHost, 0)) {
        return 0;
    }
    return listener.serverPort();
}

QProcessEnvironment proxyPathEnvironment(const ProxyPathCase &path,
                                         const QUrl &url,
                                         const QUrl &environmentUrl,
                                         const QUrl &explicitUrl)
{
    auto environment = isolatedProxyEnvironment();
    environment.insert(QStringLiteral("http_proxy"), environmentUrl.toString());
    environment.insert(QStringLiteral("no_proxy"), QString::fromLatin1(path.bypass));
    if (QByteArray(path.name) == "upper-case-bypass") {
        environment.remove(QStringLiteral("no_proxy"));
        environment.insert(QStringLiteral("NO_PROXY"), QString::fromLatin1(path.bypass));
    } else if (QByteArray(path.name) == "all-proxy-fallback") {
        environment.remove(QStringLiteral("http_proxy"));
        environment.insert(QStringLiteral("all_proxy"), environmentUrl.toString());
    }
    environment.insert(QStringLiteral("QCURL_T11_ORIGIN"), url.toString());
    environment.insert(QStringLiteral("QCURL_T11_EXPLICIT"), explicitUrl.toString());
    environment.insert(QStringLiteral("QCURL_T11_MODE"), QString::fromLatin1(path.mode));
    environment.insert(QStringLiteral("QCURL_T11_STATUS"), QString::number(path.status));
    environment.insert(QStringLiteral("QCURL_T11_ERROR"),
                       QString::number(static_cast<int>(path.error)));
    environment.insert(QStringLiteral("QCURL_T11_NATIVE"), QString::number(path.nativeCode));
    const auto body = path.originRequests        ? QStringLiteral("origin")
                      : path.environmentRequests ? QStringLiteral("environment")
                      : path.explicitRequests    ? QStringLiteral("explicit")
                                                 : QString{};
    environment.insert(QStringLiteral("QCURL_T11_BODY"), body);
    return environment;
}

void runProxyPathChild(const ProxyPathCase &path,
                       const char *executor,
                       QProcessEnvironment environment)
{
    environment.insert(QString::fromLatin1(kProxyChild), QString::fromLatin1(executor));
    QProcess child;
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.setProcessEnvironment(environment);
    const auto stopChild = qScopeGuard([&child] {
        if (child.state() != QProcess::NotRunning) {
            child.kill();
            if (!child.waitForFinished(3000)) {
                QTest::qFail("代理测试子进程未能退出", __FILE__, __LINE__);
            }
        }
    });
    child.start(QCoreApplication::applicationFilePath(),
                {QStringLiteral("testProxyEnvironmentDisabledByDefault"), QStringLiteral("-v1")});
    QVERIFY2(child.waitForStarted(3000), qPrintable(child.errorString()));
    // 父进程继续处理本地服务器事件；不能阻塞等待子进程的网络请求。
    QTRY_VERIFY_WITH_TIMEOUT(child.state() == QProcess::NotRunning, 7000);
    const auto output = child.readAll();
    qInfo().noquote() << path.name << executor << output;
    QCOMPARE(child.exitStatus(), QProcess::NormalExit);
    QVERIFY2(child.exitCode() == 0, output.constData());
}

void verifyProxyPathRequests(const HttpScriptServer &server,
                             qsizetype offset,
                             int expected,
                             const QByteArray &target)
{
    const auto requests = server.requests();
    QCOMPARE(requests.size() - offset, expected);
    QCOMPARE(server.connectionCount(), requests.size());
    for (const auto &wire : requests.sliced(offset)) {
        QVERIFY2(wire.startsWith("GET " + target + " HTTP/1.1\r\n"), wire.constData());
        QVERIFY(wire.contains("\r\nX-T11-Path: local-only\r\n"));
        QVERIFY(!wire.toLower().contains("\r\nproxy-authorization:"));
        qInfo().noquote() << "T11 server=" << server.url()
                          << "request-target=" << wire.first(wire.indexOf("\r\n"));
    }
}

void runProxyPathExecutors(const ProxyPathCase &path,
                           const QUrl &url,
                           const QProcessEnvironment &environment,
                           const ProxyPathServers &servers)
{
    for (const auto executor : {"native", "core", "blocking"}) {
        // 无效配置属于 QCurl 前置校验，不冒充原生传输结果。
        if (QByteArray(path.mode).startsWith("invalid-") && QByteArray(executor) == "native") {
            continue;
        }
        const auto originOffset      = servers.origin.requests().size();
        const auto environmentOffset = servers.environment.requests().size();
        const auto explicitOffset    = servers.explicitProxy.requests().size();
        runProxyPathChild(path, executor, environment);
        if (QTest::currentTestFailed()) {
            return;
        }
        verifyProxyPathRequests(servers.origin, originOffset, path.originRequests, "/resource");
        verifyProxyPathRequests(servers.environment,
                                environmentOffset,
                                path.environmentRequests,
                                url.toEncoded());
        verifyProxyPathRequests(servers.explicitProxy,
                                explicitOffset,
                                path.explicitRequests,
                                url.toEncoded());
        qInfo().noquote() << "T11 path=" << path.name << "client=" << executor
                          << "origin=" << servers.origin.requests().size() - originOffset
                          << "environmentProxy="
                          << servers.environment.requests().size() - environmentOffset
                          << "explicitProxy="
                          << servers.explicitProxy.requests().size() - explicitOffset;
        if (QTest::currentTestFailed()) {
            return;
        }
    }
}

void runProxyPathCase(const ProxyPathCase &path)
{
    ProxyPathServers servers(path.status);
    QVERIFY(servers.origin.start());
    QVERIFY(servers.environment.start());
    QVERIFY(servers.explicitProxy.start());
    auto url            = servers.origin.url();
    auto environmentUrl = servers.environment.url();
    const QByteArray name(path.name);
    if (name == "source-connect-failure" || name == "proxy-connect-failure") {
        const auto port = closedLoopbackPort();
        QVERIFY(port);
        (name == "source-connect-failure" ? url : environmentUrl).setPort(port);
    }
    const auto environment = proxyPathEnvironment(path,
                                                  url,
                                                  environmentUrl,
                                                  servers.explicitProxy.url());
    qInfo().noquote() << "T11 environment=" << environment.value(QStringLiteral("http_proxy"))
                      << "all_proxy=" << environment.value(QStringLiteral("all_proxy"))
                      << "no_proxy=" << path.bypass << "target=" << url;
    runProxyPathExecutors(path, url, environment, servers);
}

QList<ProxyPathCase> proxyPathCases()
{
    return {{"environment-hit", "implicit", "", 0, 1, 0},
            {"environment-bypass", "implicit", "127.0.0.1", 1, 0, 0},
            {"upper-case-bypass", "implicit", "127.0.0.1", 1, 0, 0},
            {"all-proxy-fallback", "implicit", "", 0, 1, 0},
            {"explicit-none", "none", "", 1, 0, 0},
            {"explicit-proxy", "explicit", "*", 0, 0, 1},
            {"invalid-host", "invalid-host", "", 0, 0, 0, 0, NetworkError::InvalidRequest},
            {"invalid-port", "invalid-port", "", 0, 0, 0, 0, NetworkError::InvalidRequest},
            {"invalid-type", "invalid-type", "", 0, 0, 0, 0, NetworkError::InvalidRequest},
            {"proxy-connect-failure",
             "implicit",
             "",
             0,
             0,
             0,
             0,
             NetworkError::ConnectionRefused,
             CURLE_COULDNT_CONNECT},
            {"source-connect-failure",
             "none",
             "",
             0,
             0,
             0,
             0,
             NetworkError::ConnectionRefused,
             CURLE_COULDNT_CONNECT},
            {"source-http-error", "none", "", 1, 0, 0, 404, NetworkError::HttpNotFound},
            {"proxy-http-error", "implicit", "", 0, 1, 0, 502, NetworkError::HttpBadGateway}};
}

} // namespace

void TestQCNetworkProxy::initTestCase()
{
    qDebug() << "Contract: proxy 配置、真实 TLS 应用与错误路径";
    const auto *runtime = curl_version_info(CURLVERSION_NOW);
    qInfo().noquote() << "libcurl compile=" << LIBCURL_VERSION << "runtime=" << runtime->version
                      << "TLS=" << runtime->ssl_version;

    m_manager = new QCNetworkAccessManager(this);
}

void TestQCNetworkProxy::cleanupTestCase()
{
    m_manager = nullptr;
}

void TestQCNetworkProxy::init()
{
    // 每个测试前的准备
}

void TestQCNetworkProxy::cleanup()
{
    // 每个测试后的清理
}

bool TestQCNetworkProxy::waitForReply(QCNetworkReply *reply, int timeout)
{
    if (!reply) {
        return false;
    }

    QSignalSpy spy(reply, &QCNetworkReply::finished);
    return spy.wait(timeout);
}

void TestQCNetworkProxy::testProxyConfigBasic()
{
    qDebug() << "Verifying request-level proxy config storage";

    // 创建代理配置
    QCNetworkProxyConfig proxyConfig;
    proxyConfig.setType(QCNetworkProxyConfig::ProxyType::Http);
    proxyConfig.setHostName("proxy.example.com");
    proxyConfig.setPort(8080);

    // 创建请求并设置代理
    QCNetworkRequest request(QUrl("http://httpbin.org/get"));
    request.setProxyConfig(proxyConfig);

    // 验证代理配置已设置
    QVERIFY(request.proxyConfig().has_value());

    auto proxyConfigOpt = request.proxyConfig();
    if (proxyConfigOpt) {
        QCOMPARE(proxyConfigOpt->type(), QCNetworkProxyConfig::ProxyType::Http);
        QCOMPARE(proxyConfigOpt->hostName(), QStringLiteral("proxy.example.com"));
        QCOMPARE(proxyConfigOpt->port(), quint16(8080));
    }

    qDebug() << "Request-level proxy config verified";
}

void TestQCNetworkProxy::testProxyTypeValidation()
{
    qDebug() << "Verifying supported proxy type round-trip";

    // 测试所有支持的代理类型
    QList<QCNetworkProxyConfig::ProxyType> types = {QCNetworkProxyConfig::ProxyType::None,
                                                    QCNetworkProxyConfig::ProxyType::Http,
                                                    QCNetworkProxyConfig::ProxyType::Https,
                                                    QCNetworkProxyConfig::ProxyType::Socks4,
                                                    QCNetworkProxyConfig::ProxyType::Socks4A,
                                                    QCNetworkProxyConfig::ProxyType::Socks5,
                                                    QCNetworkProxyConfig::ProxyType::Socks5Hostname};

    for (auto type : types) {
        QCNetworkProxyConfig proxyConfig;
        proxyConfig.setType(type);
        proxyConfig.setHostName("proxy.test.com");
        proxyConfig.setPort(1080);
        QVERIFY(proxyConfig.isValid());

        QCNetworkRequest request(QUrl("http://httpbin.org/get"));
        request.setProxyConfig(proxyConfig);

        QVERIFY(request.proxyConfig().has_value());
        if (request.proxyConfig()) {
            QCOMPARE(request.proxyConfig()->type(), type);
        }
    }

    QCNetworkProxyConfig config;
    config.setType(QCNetworkProxyConfig::ProxyType::Https);
    config.setPort(443);
    const QList<QPair<QString, QByteArray>> hosts{
        {QStringLiteral("proxy.example."), "proxy.example."},
        {QStringLiteral("bücher.example"), "xn--bcher-kva.example"},
        {QStringLiteral("127.0.0.1"), "127.0.0.1"},
        {QStringLiteral("[::1]"), "[::1]"},
        {QStringLiteral("::1"), "[::1]"},
        {QStringLiteral("fe80::1%lo"), "[fe80::1%lo]"},
    };
    for (const auto &[host, expected] : hosts) {
        config.setHostName(host);
        QCNetworkRequest request(QUrl(QStringLiteral("http://localhost/")));
        request.setProxyConfig(config);
        const auto compiled = Internal::compileRequestPolicy(request);
        QVERIFY2(compiled.policy && compiled.policy->proxy, qPrintable(compiled.failure));
        QCOMPARE(compiled.policy->proxy->host, expected);
        QCOMPARE(compiled.policy->proxy->port, 443L);
        QCOMPARE(compiled.policy->proxy->type, long(CURLPROXY_HTTPS));
    }
    config.setPort(0);
    QVERIFY(!config.isValid());

    qDebug() << "Supported proxy types verified";
}

void TestQCNetworkProxy::testProxyAuthentication()
{
    qDebug() << "Verifying proxy authentication fields";

    // 创建带认证的代理配置
    QCNetworkProxyConfig proxyConfig;
    proxyConfig.setType(QCNetworkProxyConfig::ProxyType::Http);
    proxyConfig.setHostName("auth-proxy.example.com");
    proxyConfig.setPort(8080);
    proxyConfig.setUserName("testuser");
    proxyConfig.setPassword("testpass");

    QCNetworkRequest request(QUrl("http://httpbin.org/get"));
    request.setProxyConfig(proxyConfig);

    // 验证认证信息
    QVERIFY(request.proxyConfig().has_value());
    auto proxyConfigOpt = request.proxyConfig();
    if (proxyConfigOpt) {
        QCOMPARE(proxyConfigOpt->userName(), QStringLiteral("testuser"));
        QCOMPARE(proxyConfigOpt->password(), QStringLiteral("testpass"));
    }

    qDebug() << "Proxy authentication fields verified";
}

void TestQCNetworkProxy::testProxyAppliedToCurlHandle()
{
    const QString prefix = TestSourcePaths::sourcePath(
        QStringLiteral("tests/qcurl/testdata/http2/"));
    LocalTlsServer server(prefix + QStringLiteral("localhost.crt"),
                          prefix + QStringLiteral("localhost.key"));
    server.setHttpResponseEnabled(true);
    server.setHttpResponseHeaders("Retry-After: 3\r\nX-Origin-Marker: origin-only\r\n");
    QVERIFY2(server.start(), qPrintable(server.errorString()));
    ConnectTestProxy proxy(server.port());
    proxy.setResponseHeaders("Retry-After: 1\r\nX-Proxy-Marker: proxy-only\r\n");
    QVERIFY(proxy.start());
    QCNetworkProxyConfig config;
    config.setType(QCNetworkProxyConfig::ProxyType::Http);
    config.setHostName(QStringLiteral("127.0.0.1"));
    config.setPort(proxy.port());
    config.setUserName(QStringLiteral("user"));
    config.setPassword(QStringLiteral("fixture-password"));
    QCNetworkRequest request(QUrl(QStringLiteral("https://localhost:%1/").arg(server.port())));
    QCNetworkSslConfig ssl;
    ssl.setCaCertPath(prefix + QStringLiteral("localhost.crt"));
    request.setSslConfig(ssl);
    request.setProxyConfig(config);
    auto *reply        = m_manager->get(request);
    bool sawOriginBody = false;
    connect(reply, &QCNetworkReply::readyRead, reply, [&] {
        sawOriginBody = true;
        QCOMPARE(reply->httpStatusCode(), 200);
        QCOMPARE(reply->finalResponseRetryAfter(), std::optional(std::chrono::milliseconds(3000)));
        QVERIFY(reply->rawHeader("X-Proxy-Marker").isEmpty());
        QVERIFY(!reply->libcurlRetryAfterSeconds());
    });
    QVERIFY(waitForReply(reply));
    QCOMPARE(reply->error(), NetworkError::NoError);
    QVERIFY(sawOriginBody);
    QCOMPARE(reply->readAll().value(), QByteArray("tls-ok"));
    QCOMPARE(reply->rawHeader("Retry-After"), QByteArray("3"));
    QCOMPARE(reply->rawHeader("X-Origin-Marker"), QByteArray("origin-only"));
    QVERIFY(reply->rawHeader("X-Proxy-Marker").isEmpty());
    QVERIFY(reply->rawHeaderData().contains("Retry-After: 1\r\n"));
    QVERIFY(reply->rawHeaderData().contains("Retry-After: 3\r\n"));
    QCOMPARE(reply->finalResponseRetryAfter(), std::optional(std::chrono::milliseconds(3000)));
    QCOMPARE(reply->libcurlRetryAfterSeconds(), std::optional(std::chrono::seconds(3)));
    QCOMPARE(reply->diagnosticCurlCode(), std::optional<int>{CURLE_OK});
    QCOMPARE(server.requests().size(), 1);
    const auto requests = proxy.requests();
    QCOMPARE(requests.size(), 2);
    QVERIFY(!requests.first().toLower().contains("\r\nproxy-authorization:"));
    const QByteArray credentials = QByteArrayLiteral("user:fixture-password").toBase64();
    QVERIFY(
        requests.last().contains(QByteArrayLiteral("Proxy-Authorization: Basic ") + credentials));
    reply->deleteLater();
}

void TestQCNetworkProxy::testProxyEnvironmentDisabledByDefault()
{
    // 复用既有测试入口，但不再把未配置误判为显式直连。
    if (qEnvironmentVariableIsSet(kProxyChild)) {
        const auto request = proxyChildRequest();
        if (qgetenv(kProxyChild) == "native") {
            verifyNativeProxyChild(request);
        } else {
            verifyPublicProxyChild(request);
        }
        return;
    }
    for (const auto &path : proxyPathCases()) {
        runProxyPathCase(path);
        if (QTest::currentTestFailed()) {
            return;
        }
    }
}

void TestQCNetworkProxy::testSslConfigValueSemantics()
{
    QCNetworkSslConfig sslConfig;
    sslConfig.setVerifyPeer(true);
    sslConfig.setCaCertPath(QStringLiteral("/tmp/ca.pem"));
    sslConfig.setPinnedPublicKey(QStringLiteral("sha256//first"));

    QCNetworkSslConfig copied(sslConfig);
    sslConfig.setVerifyPeer(false);
    sslConfig.setCaCertPath(QStringLiteral("/tmp/other-ca.pem"));
    sslConfig.setPinnedPublicKey(QStringLiteral("sha256//second"));

    QVERIFY(copied.verifyPeer());
    QCOMPARE(copied.caCertPath(), QStringLiteral("/tmp/ca.pem"));
    QCOMPARE(copied.pinnedPublicKey(), QStringLiteral("sha256//first"));
}

void TestQCNetworkProxy::testTimeoutConfigOptionalLifecycle()
{
    QCNetworkTimeoutConfig timeoutConfig;
    timeoutConfig.setConnectTimeout(std::chrono::seconds(3));
    timeoutConfig.setTotalTimeout(std::chrono::seconds(15));

    QCNetworkTimeoutConfig copied(timeoutConfig);
    timeoutConfig.setConnectTimeout(std::nullopt);
    timeoutConfig.setTotalTimeout(std::nullopt);

    QVERIFY(!timeoutConfig.connectTimeout().has_value());
    QVERIFY(!timeoutConfig.totalTimeout().has_value());
    QVERIFY(copied.connectTimeout().has_value());
    QVERIFY(copied.totalTimeout().has_value());
    QCOMPARE(copied.connectTimeout()->count(), std::chrono::milliseconds(3000).count());
    QCOMPARE(copied.totalTimeout()->count(), std::chrono::milliseconds(15000).count());
}

void TestQCNetworkProxy::testProxyTlsConfigOptionalLifecycle()
{
    QCNetworkProxyConfig::ProxyTlsConfig tlsConfig;
    tlsConfig.setVerifyPeer(true);
    tlsConfig.setVerifyHost(true);
    tlsConfig.setCaCertPath(QStringLiteral("/tmp/proxy-ca.pem"));
    tlsConfig.setCipherList(QStringLiteral("TLS_AES_128_GCM_SHA256"));

    QCNetworkProxyConfig proxyConfig;
    proxyConfig.setType(QCNetworkProxyConfig::ProxyType::Https);
    proxyConfig.setHostName(QStringLiteral("proxy.example.com"));
    proxyConfig.setPort(443);
    proxyConfig.setTlsConfig(tlsConfig);

    QCNetworkProxyConfig copied(proxyConfig);
    proxyConfig.clearTlsConfig();

    QVERIFY(!proxyConfig.tlsConfig().has_value());
    QVERIFY(copied.tlsConfig().has_value());
    QCOMPARE(copied.tlsConfig()->caCertPath(), QStringLiteral("/tmp/proxy-ca.pem"));
    QCOMPARE(copied.tlsConfig()->cipherList(), QStringLiteral("TLS_AES_128_GCM_SHA256"));
    QVERIFY(copied.tlsConfig()->verifyPeer());
    QVERIFY(copied.tlsConfig()->verifyHost());
}

void TestQCNetworkProxy::testProxyTlsConfigBraceInitSetter()
{
    QCNetworkProxyConfig proxyConfig;

    proxyConfig.setTlsConfig({});
    QVERIFY(proxyConfig.tlsConfig().has_value());
    QVERIFY(proxyConfig.tlsConfig()->verifyPeer());
    QVERIFY(proxyConfig.tlsConfig()->verifyHost());

    proxyConfig.clearTlsConfig();
    QVERIFY(!proxyConfig.tlsConfig().has_value());
}

void TestQCNetworkProxy::testProxyWithSsl()
{
    qDebug() << "Verifying proxy and SSL config can coexist on one request";

    // HTTPS 代理配置
    QCNetworkProxyConfig proxyConfig;
    proxyConfig.setType(QCNetworkProxyConfig::ProxyType::Https);
    proxyConfig.setHostName("secure-proxy.example.com");
    proxyConfig.setPort(443);

    // SSL 配置
    QCNetworkSslConfig sslConfig = QCNetworkSslConfig::defaultConfig();
    sslConfig.setVerifyPeer(true);
    sslConfig.setVerifyHost(true);

    // 同时设置代理和 SSL
    QCNetworkRequest request(QUrl("https://httpbin.org/get"));
    request.setProxyConfig(proxyConfig);
    request.setSslConfig(sslConfig);

    // 验证两者都已设置
    QVERIFY(request.proxyConfig().has_value());
    QVERIFY(request.sslConfig().verifyPeer());
    QVERIFY(request.sslConfig().verifyHost());

    auto proxyConfigOpt = request.proxyConfig();
    if (proxyConfigOpt) {
        QCOMPARE(proxyConfigOpt->type(), QCNetworkProxyConfig::ProxyType::Https);
    }

    qDebug() << "Proxy + SSL request contract verified";
}

void TestQCNetworkProxy::testProxyTlsUnsupportedFail()
{
    qDebug() << "Verifying proxy TLS capability failure path";

    const auto restore = preserveCapabilityError();
    QVERIFY(qputenv(kCapabilityError, "CURLOPT_PROXY_SSL_CIPHER_LIST"));

    QCNetworkRequest request(QUrl("https://example.com"));
    QCNetworkProxyConfig proxy;
    proxy.setType(QCNetworkProxyConfig::ProxyType::Https);
    proxy.setHostName("proxy.example.com");
    proxy.setPort(443);

    QCNetworkProxyConfig::ProxyTlsConfig tls;
    tls.setCipherList("TLS_AES_128_GCM_SHA256");
    tls.setUnsupportedSecurityPolicy(QCUnsupportedSecurityOptionPolicy::Fail);
    proxy.setTlsConfig(tls);
    request.setProxyConfig(proxy);

    QCNetworkReplyPrivate replyPrivate(nullptr,
                                       request,
                                       HttpMethod::Get,
                                       Internal::makeEmptyRequestBody());

    QVERIFY(!replyPrivate.configureCurlOptions());
    QCOMPARE(replyPrivate.transferState->lifecycle.error(), NetworkError::InvalidRequest);
    QVERIFY(replyPrivate.transferState->lifecycle.errorMessage().contains(
        "CURLOPT_PROXY_SSL_CIPHER_LIST"));
    QVERIFY(replyPrivate.transferState->lifecycle.errorMessage().contains(
        QStringLiteral("libcurl does not support")));
}

void TestQCNetworkProxy::testProxyTlsUnsupportedWarn()
{
    qDebug() << "Verifying proxy TLS capability warning path";

    const auto restore = preserveCapabilityError();
    QVERIFY(qputenv(kCapabilityError, "CURLOPT_PROXY_SSL_CIPHER_LIST"));

    QCNetworkRequest request(QUrl("https://example.com"));
    QCNetworkProxyConfig proxy;
    proxy.setType(QCNetworkProxyConfig::ProxyType::Https);
    proxy.setHostName("proxy.example.com");
    proxy.setPort(443);

    QCNetworkProxyConfig::ProxyTlsConfig tls;
    tls.setCipherList("TLS_AES_128_GCM_SHA256");
    tls.setUnsupportedSecurityPolicy(QCUnsupportedSecurityOptionPolicy::Warn);
    proxy.setTlsConfig(tls);
    request.setProxyConfig(proxy);

    QCNetworkReplyPrivate replyPrivate(nullptr,
                                       request,
                                       HttpMethod::Get,
                                       Internal::makeEmptyRequestBody());

    QVERIFY(replyPrivate.configureCurlOptions());
    QCOMPARE(replyPrivate.transferState->lifecycle.error(), NetworkError::NoError);
    const auto warnings = replyPrivate.transferState->lifecycle.warnings().join("\n");
    QVERIFY(warnings.contains("CURLOPT_PROXY_SSL_CIPHER_LIST"));
    QVERIFY(warnings.contains(QStringLiteral("libcurl does not support")));
}

void TestQCNetworkProxy::testProxyConnectionFailed()
{
    qDebug() << "Verifying proxy connection failure error path";

    // 取证口径：避免依赖固定端口/外网 DNS 的非确定性前提。
    // 使用本机临时端口并立即释放，获得更稳定的“连接失败”场景。
    QTcpServer portPicker;
    QVERIFY2(portPicker.listen(QHostAddress::LocalHost, 0),
             "无法绑定本机端口用于生成确定性 proxy connection failure 场景");
    const quint16 port = portPicker.serverPort();
    portPicker.close();

    // 使用本地无 listener 的 proxy endpoint（确保失败）
    QCNetworkProxyConfig proxyConfig;
    proxyConfig.setType(QCNetworkProxyConfig::ProxyType::Http);
    proxyConfig.setHostName("127.0.0.1");
    proxyConfig.setPort(port);

    // 目标 URL 在 proxy 连接失败前不应成为变量；使用本机 URL 避免外网依赖。
    QCNetworkRequest request(QUrl("http://127.0.0.1/"));
    request.setProxyConfig(proxyConfig);

    // 设置短超时，快速失败
    QCNetworkTimeoutConfig timeoutConfig;
    timeoutConfig.setConnectTimeout(std::chrono::seconds(2));
    timeoutConfig.setTotalTimeout(std::chrono::seconds(3));
    request.setTimeoutConfig(timeoutConfig);

    auto *reply = m_manager->get(request);
    QVERIFY(reply != nullptr);

    // 等待请求完成（应该失败）
    bool finished = waitForReply(reply, 5000);
    QVERIFY(finished); // 应该超时或连接失败

    // 验证错误码
    NetworkError error = reply->error();
    qDebug() << "  错误码:" << static_cast<int>(error);
    qDebug() << "  错误信息:" << reply->errorString();

    // 应该是连接失败、超时或主机不可达
    QVERIFY(error != NetworkError::NoError);
    QVERIFY(error == NetworkError::ConnectionRefused
            || static_cast<int>(error) >= 1000); // CURLcode 错误（包含代理错误）

    reply->deleteLater();

    qDebug() << "Proxy connection failure path verified";
}

QTEST_MAIN(TestQCNetworkProxy)
// 测试类的元对象由独立头文件生成。
