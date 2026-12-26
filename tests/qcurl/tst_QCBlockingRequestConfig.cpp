/**
 * @file
 * @brief Blocking Extras 请求配置合同测试。
 */

#include "QCBlockingNetworkClient.h"
#include "QCCurlHandleManager.h"
#include "QCNetworkAccessManager.h"
#include "QCNetworkError.h"
#include "QCNetworkProxyConfig.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkTimeoutConfig.h"
#include "private/QCBlockingCurlRequestSetup_p.h"
#include "private/QCReplyCurlConfiguration_p.h"
#include "qcblocking_upload_echo_server.h"
#include "qcurl_http_script_server.h"

#include <QByteArrayView>
#include <QCoreApplication>
#include <QHostAddress>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QTcpServer>
#include <QtTest/QtTest>

#include <chrono>
#include <curl/curl.h>
#include <future>
#include <optional>

using namespace QCurl;

namespace {

class ScopedEnvVar final
{
public:
    ScopedEnvVar(const char *name, QByteArray value)
        : m_name(name)
        , m_hadValue(qEnvironmentVariableIsSet(name))
        , m_oldValue(qgetenv(name))
    {
        if (!qputenv(m_name, value)) {
            QTest::qFail("无法设置故障注入变量", __FILE__, __LINE__);
        }
    }

    ~ScopedEnvVar()
    {
        const bool restored = m_hadValue ? qputenv(m_name, m_oldValue) : qunsetenv(m_name);
        if (!restored) {
            QTest::qFail("无法恢复故障注入变量", __FILE__, __LINE__);
        }
    }

private:
    Q_DISABLE_COPY_MOVE(ScopedEnvVar)

    const char *m_name = nullptr;
    bool m_hadValue    = false;
    QByteArray m_oldValue;
};

QCBlockingNetworkClient makeClient()
{
    QCBlockingNetworkClient::Options options;
    options.setApplicationThreadPolicy(
        QCBlockingNetworkClient::ApplicationThreadPolicy::AllowForCliOrTests);
    return QCBlockingNetworkClient(options);
}

QCNetworkRequest makeRequest(const QUrl &url)
{
    QCNetworkRequest request(url);
    request.setRawHeader(QByteArrayLiteral("Expect"), QByteArray());
    // 非代理配置测试明确直连，不能因默认环境策略改变而误走开发机代理。
    QCNetworkProxyConfig proxy;
    proxy.setType(QCNetworkProxyConfig::ProxyType::None);
    request.setProxyConfig(proxy);
    return request;
}

QByteArray headerValue(const UploadEchoServer::RequestRecord &request, const QByteArray &name)
{
    for (const auto &header : request.headers) {
        if (header.first.compare(name, Qt::CaseInsensitive) == 0) {
            return header.second;
        }
    }
    return {};
}

constexpr char kProxyPolicyChild[]   = "QCURL_T11_POLICY_CHILD";
constexpr const char *kReuseBodies[] = {"origin", "environment", "explicit", "alternate"};

QProcessEnvironment isolatedPolicyEnvironment()
{
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto &key : environment.keys()) {
        if (key.endsWith(QStringLiteral("_proxy"), Qt::CaseInsensitive)
            || key.startsWith(QStringLiteral("QCURL_TEST_FORCE_"))) {
            environment.remove(key);
        }
    }
    environment.insert(QString::fromLatin1(kProxyPolicyChild), QStringLiteral("1"));
    return environment;
}

void runPolicyChild(const QProcessEnvironment &environment)
{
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
    const auto selector  = QString::fromLatin1(QTest::currentTestFunction()) + QLatin1Char(':')
                           + QString::fromLatin1(QTest::currentDataTag());
    child.start(QCoreApplication::applicationFilePath(), {selector, QStringLiteral("-v1")});
    QVERIFY2(child.waitForStarted(3000), qPrintable(child.errorString()));
    // 真实复用请求依赖父进程的四个本地端点，等待时必须继续处理事件。
    QTRY_VERIFY_WITH_TIMEOUT(child.state() == QProcess::NotRunning, 10000);
    const auto output = child.readAll();
    qInfo().noquote() << selector << output;
    QCOMPARE(child.exitStatus(), QProcess::NormalExit);
    QVERIFY2(child.exitCode() == 0, output.constData());
}

struct ProxyReuseStep
{
    const char *path;
    const char *mode;
    int destination;
    CURLcode nativeCode = CURLE_OK;
};

QList<ProxyReuseStep> proxyReuseSteps(bool bypass)
{
    const int environment = bypass ? 0 : 1;
    return {{"/authenticated", "credentials", 2},
            {"/anonymous", "anonymous", 2},
            {"/environment", "implicit", environment},
            {"/direct", "none", 0},
            {"/after-direct", "implicit", environment},
            {"/switched", "alternate", 3},
            {"/after-switched", "implicit", environment},
            {"/forced-again", "anonymous", 2},
            {"/after-explicit", "none", 0},
            {"/failed-socks", "socks", -1, CURLE_COULDNT_CONNECT},
            {"/after-socks", "implicit", environment}};
}

QCNetworkRequest proxyPolicyRequest(const QUrl &url, QByteArrayView mode, const QUrl &endpoint)
{
    QCNetworkRequest request(url);
    request.setTimeout(std::chrono::seconds(3));
    if (mode == "implicit") {
        return request;
    }
    QCNetworkProxyConfig proxy;
    proxy.setType(mode == "none"    ? QCNetworkProxyConfig::ProxyType::None
                  : mode == "socks" ? QCNetworkProxyConfig::ProxyType::Socks5Hostname
                                    : QCNetworkProxyConfig::ProxyType::Http);
    proxy.setHostName(endpoint.host());
    proxy.setPort(quint16(endpoint.port()));
    if (mode == "credentials") {
        proxy.setUserName(QStringLiteral("fixture-user"));
        proxy.setPassword(QStringLiteral("fixture-pass"));
    }
    request.setProxyConfig(proxy);
    return request;
}

size_t appendReuseBody(char *data, size_t size, size_t count, void *output)
{
    const auto bytes = size * count;
    static_cast<QByteArray *>(output)->append(data, static_cast<qsizetype>(bytes));
    return bytes;
}

void applyNativeReuseProxy(CURL *easy, const QCNetworkRequest &request)
{
    const auto proxy            = request.proxyConfig();
    const bool explicitEndpoint = proxy && proxy->type() != QCNetworkProxyConfig::ProxyType::None;
    const auto host             = explicitEndpoint ? proxy->hostName().toUtf8() : QByteArray{};
    const auto user             = explicitEndpoint ? proxy->userName().toUtf8() : QByteArray{};
    const auto password         = explicitEndpoint ? proxy->password().toUtf8() : QByteArray{};
    const char *endpoint        = explicitEndpoint ? host.constData() : proxy ? "" : nullptr;
    const char *bypass          = explicitEndpoint ? "" : nullptr;
    // 原生对照不调用 QCurl 的策略编译或 adapter；每次按公开原生选项独立设置。
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_PROXY, endpoint), CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_NOPROXY, bypass), CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_PROXYPORT, explicitEndpoint ? long(proxy->port()) : 0L),
             CURLE_OK);
    const auto type = proxy && proxy->type() == QCNetworkProxyConfig::ProxyType::Socks5Hostname
                          ? CURLPROXY_SOCKS5_HOSTNAME
                          : CURLPROXY_HTTP;
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_PROXYTYPE, static_cast<long>(type)), CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy,
                              CURLOPT_PROXYUSERNAME,
                              user.isEmpty() ? nullptr : user.constData()),
             CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy,
                              CURLOPT_PROXYPASSWORD,
                              password.isEmpty() ? nullptr : password.constData()),
             CURLE_OK);
    if (!explicitEndpoint) {
        QCOMPARE(curl_easy_setopt(easy, CURLOPT_PROXYAUTH, static_cast<long>(CURLAUTH_BASIC)),
                 CURLE_OK);
    } else if (!user.isEmpty()) {
        QCOMPARE(curl_easy_setopt(easy, CURLOPT_PROXYAUTH, static_cast<long>(CURLAUTH_ANY)),
                 CURLE_OK);
    }
}

void applyReuseProxy(CURL *easy, const QCNetworkRequest &request, QByteArrayView adapter)
{
    if (adapter == "native") {
        applyNativeReuseProxy(easy, request);
        return;
    }
    if (adapter == "blocking") {
        const auto compiled = Internal::compileRequestPolicy(request);
        QVERIFY2(compiled.policy, qPrintable(compiled.failure));
        Internal::RequestOptionStorage storage;
        QVERIFY2(Internal::configureProxyOptions(easy, *compiled.policy, &storage),
                 qPrintable(storage.failureMessage));
        return;
    }
    Internal::CurlPlan plan;
    plan.normalized.request = request;
    Internal::QCReplyCurlConfiguration configuration(std::move(plan));
    QVERIFY(!configuration.validationResult().failure);
    std::optional<Internal::ProxyTlsInput> tls;
    const auto result = configuration.applyAuthenticationAndProxy(easy, tls);
    QVERIFY2(!result.failure, qPrintable(result.failure.value_or(QString{})));
    const auto proxy            = request.proxyConfig();
    const bool explicitEndpoint = proxy && proxy->type() != QCNetworkProxyConfig::ProxyType::None;
    QCOMPARE(tls.has_value(), explicitEndpoint);
    if (tls) {
        QCOMPARE(tls->requestedType, proxy->type());
    }
}

void executeReuseStep(CURL *easy,
                      QByteArray &body,
                      const ProxyReuseStep &step,
                      QByteArrayView adapter)
{
    QUrl url(qEnvironmentVariable("QCURL_T11_REUSE_ORIGIN"));
    url.setPath(QString::fromLatin1(step.path));
    const QByteArrayView mode(step.mode);
    const char *endpointName = mode == "alternate" ? "QCURL_T11_REUSE_ALTERNATE"
                               : mode == "socks"   ? "QCURL_T11_REUSE_CLOSED"
                                                   : "QCURL_T11_REUSE_EXPLICIT";
    const QUrl endpoint(qEnvironmentVariable(endpointName));
    const auto request = proxyPolicyRequest(url, step.mode, endpoint);
    applyReuseProxy(easy, request, adapter);
    if (QTest::currentTestFailed()) {
        return;
    }
    body.clear();
    const auto encoded = url.toEncoded();
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_URL, encoded.constData()), CURLE_OK);
    const auto code = curl_easy_perform(easy);
    long status     = 0;
    QCOMPARE(curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status), CURLE_OK);
    qInfo().noquote() << "T11 reuse adapter=" << adapter.toByteArray() << "step=" << step.path
                      << "HTTP=" << status << "native=" << int(code) << "body=" << body;
    QCOMPARE(code, step.nativeCode);
    QCOMPARE(status, step.nativeCode == CURLE_OK ? 200L : 0L);
    const auto expectedBody = step.destination >= 0 ? QByteArray(kReuseBodies[step.destination])
                                                    : QByteArray{};
    QCOMPARE(body, expectedBody);
}

void verifyReuseChild(QByteArrayView adapter, bool bypass)
{
    QByteArray body;
    Internal::CurlOptions::CurlSlistOwner headers(
        curl_slist_append(nullptr, "X-T11-Reuse: local-only"));
    QVERIFY(headers);
    // 本用例只创建这一个 easy，整个序列不 reset、cleanup 或重新创建。
    QCCurlHandleManager owner;
    QVERIFY2(owner.isValid(), qPrintable(owner.initializationError()));
    auto *const easy = owner.handle();
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, appendReuseBody), CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_WRITEDATA, &body), CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 3000L), CURLE_OK);
    QCOMPARE(curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers.get()), CURLE_OK);
    for (const auto &step : proxyReuseSteps(bypass)) {
        QCOMPARE(owner.handle(), easy);
        executeReuseStep(easy, body, step, adapter);
        if (QTest::currentTestFailed()) {
            return;
        }
    }
}

struct ProxyReuseServers
{
    HttpScriptServer origin{{HttpScriptServer::response(200, "origin")}};
    HttpScriptServer environment{{HttpScriptServer::response(200, "environment")}};
    HttpScriptServer explicitProxy{
        {HttpScriptServer::response(407, "", "Proxy-Authenticate: Basic realm=\"reuse\"\r\n"),
         HttpScriptServer::response(200, "explicit")}};
    HttpScriptServer alternate{{HttpScriptServer::response(200, "alternate")}};
};

void verifyReuseRequests(const HttpScriptServer &server,
                         int destination,
                         const QUrl &origin,
                         bool bypass)
{
    const auto requests = server.requests();
    qsizetype index     = 0;
    for (const auto &step : proxyReuseSteps(bypass)) {
        if (step.destination != destination) {
            continue;
        }
        QUrl target = origin;
        target.setPath(QString::fromLatin1(step.path));
        const auto requestTarget = destination == 0 ? QByteArray(step.path) : target.toEncoded();
        const bool authenticate  = QByteArrayView(step.mode) == "credentials";
        for (int attempt = 0; attempt < (authenticate ? 2 : 1); ++attempt) {
            QVERIFY(index < requests.size());
            const auto &wire = requests.at(index++);
            QVERIFY2(wire.startsWith("GET " + requestTarget + " HTTP/1.1\r\n"), wire.constData());
            QVERIFY(wire.contains("\r\nX-T11-Reuse: local-only\r\n"));
            const bool authorized = authenticate && attempt == 1;
            QCOMPARE(wire.toLower().contains("\r\nproxy-authorization:"), authorized);
            if (authorized) {
                QVERIFY(wire.contains("Proxy-Authorization: Basic "
                                      + QByteArray("fixture-user:fixture-pass").toBase64()));
            }
            qInfo().noquote() << "T11 reuse server=" << kReuseBodies[destination]
                              << "request=" << wire.first(wire.indexOf("\r\n"))
                              << "proxyAuthorization=" << authorized;
        }
    }
    QCOMPARE(index, requests.size());
    QCOMPARE(server.connectionCount(), requests.size());
}

void verifyReuseParent(bool bypass)
{
    ProxyReuseServers servers;
    QVERIFY(servers.origin.start());
    QVERIFY(servers.environment.start());
    QVERIFY(servers.explicitProxy.start());
    QVERIFY(servers.alternate.start());
    QTcpServer closedEndpoint;
    QVERIFY(closedEndpoint.listen(QHostAddress::LocalHost, 0));
    QUrl closedUrl = servers.origin.url();
    closedUrl.setPort(closedEndpoint.serverPort());
    closedEndpoint.close();
    auto environment = isolatedPolicyEnvironment();
    // 不带 scheme 的原生环境端点可暴露上一次 SOCKS 类型没有被清除的错误。
    environment.insert(QStringLiteral("http_proxy"), servers.environment.url().authority());
    environment.insert(QStringLiteral("QCURL_T11_REUSE_CLOSED"), closedUrl.toString());
    environment.insert(QStringLiteral("no_proxy"), bypass ? QStringLiteral("127.0.0.1") : QString{});
    environment.insert(QStringLiteral("QCURL_T11_REUSE_ORIGIN"), servers.origin.url().toString());
    environment.insert(QStringLiteral("QCURL_T11_REUSE_EXPLICIT"),
                       servers.explicitProxy.url().toString());
    environment.insert(QStringLiteral("QCURL_T11_REUSE_ALTERNATE"),
                       servers.alternate.url().toString());
    qInfo().noquote() << "T11 reuse http_proxy=" << environment.value(QStringLiteral("http_proxy"))
                      << "no_proxy=" << environment.value(QStringLiteral("no_proxy"));
    runPolicyChild(environment);
    if (QTest::currentTestFailed()) {
        return;
    }
    verifyReuseRequests(servers.origin, 0, servers.origin.url(), bypass);
    verifyReuseRequests(servers.environment, 1, servers.origin.url(), bypass);
    verifyReuseRequests(servers.explicitProxy, 2, servers.origin.url(), bypass);
    verifyReuseRequests(servers.alternate, 3, servers.origin.url(), bypass);
}

} // namespace

class tst_QCBlockingRequestConfig : public QObject
{
    Q_OBJECT

public:
    tst_QCBlockingRequestConfig() = default;

private Q_SLOTS:
    void appliesResolveOverride_data();
    void appliesResolveOverride();
    void appliesTransferRequestHeaders();
    void legalRawHeaderValues_data();
    void legalRawHeaderValues();
    void rejectsStructuredProxyHost_data();
    void rejectsStructuredProxyHost();
    void preservesExplicitHeadersOverRequestConfig();
    void rejectsUnsupportedAllowedProtocolsByDefault();
    void rejectsNonHttpCoreUrls();
    void rejectsHttpRedirectToFtp();
    void rejectsSlistAppendFailure();
    void rejectsHeaderAppendFailure();
    void rejectsRequiredSetoptFailure();
    void commonNativePolicy_data();
    void commonNativePolicy();
    void proxyEasyReuse_data();
    void proxyEasyReuse();
    void lowSpeedValidation_data();
    void lowSpeedValidation();

private:
    Q_DISABLE_COPY_MOVE(tst_QCBlockingRequestConfig)
};

void tst_QCBlockingRequestConfig::appliesResolveOverride_data()
{
    QTest::addColumn<QString>("host");
    QTest::newRow("ascii") << QStringLiteral("original.invalid");
    QTest::newRow("internal") << QStringLiteral("internal_name");
    QTest::newRow("unicode") << QStringLiteral("bücher.invalid");
    QTest::newRow("unicode-normalization") << QStringLiteral("bu\u0308cher.invalid");
    QTest::newRow("ace") << QStringLiteral("xn--bcher-kva.invalid");
    QTest::newRow("uppercase") << QStringLiteral("BÜCHER.INVALID");
}

void tst_QCBlockingRequestConfig::appliesResolveOverride()
{
    QFETCH(QString, host);
    UploadEchoServer::ResponsePlan plan;
    plan.body = QByteArrayLiteral("resolved");
    UploadEchoServer server(plan);
    QVERIFY(server.start());
    auto url = server.url(QStringLiteral("/resolve"));
    url.setHost(host);
    QCNetworkRequest request = makeRequest(url);
    QCOMPARE(request.setResolveOverride(
                 {QStringLiteral("%1:%2:127.0.0.1").arg(host).arg(url.port())}),
             QCNetworkConfigUpdateResult::Applied);
    const QByteArray aceHost = QUrl::toAce(url.host());
    QCOMPARE(request.resolveOverride().value(),
             QStringList{QString::fromLatin1(aceHost)
                         + QStringLiteral(":%1:127.0.0.1").arg(url.port())});
    const auto result = makeClient().get(request);
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(result.body(), QByteArrayLiteral("resolved"));
    QCOMPARE(headerValue(server.lastRequest(), QByteArrayLiteral("Host")),
             aceHost + ':' + QByteArray::number(url.port()));
}

void tst_QCBlockingRequestConfig::appliesTransferRequestHeaders()
{
    UploadEchoServer server;
    QVERIFY(server.start());

    QCNetworkRequest request = makeRequest(server.url(QStringLiteral("/headers")));
    request.setReferer(QStringLiteral("https://origin.example/source"));
    request.setAcceptedEncodings({QStringLiteral("gzip"), QStringLiteral("br")});
    QCOMPARE(request.setMaxDownloadBytesPerSec(1024 * 1024), QCNetworkConfigUpdateResult::Applied);

    const auto result = makeClient().get(request);
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));

    const auto captured = server.lastRequest();
    QCOMPARE(headerValue(captured, QByteArrayLiteral("Referer")),
             QByteArrayLiteral("https://origin.example/source"));
    QCOMPARE(headerValue(captured, QByteArrayLiteral("Accept-Encoding")),
             QByteArrayLiteral("gzip,br"));
}

void tst_QCBlockingRequestConfig::legalRawHeaderValues_data()
{
    QTest::addColumn<QByteArray>("value");
    QTest::newRow("empty-suppresses-default") << QByteArray();
    QTest::newRow("horizontal-tab") << QByteArrayLiteral("left\tright");
    QTest::newRow("high-bytes") << QByteArray::fromHex("6180ff62");
}

void tst_QCBlockingRequestConfig::legalRawHeaderValues()
{
    QFETCH(QByteArray, value);
    HttpScriptServer server({HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    auto request          = makeRequest(server.url());
    const QByteArray name = value.isEmpty() ? QByteArrayLiteral("Accept")
                                            : QByteArrayLiteral("X-Bytes");
    request.setRawHeader(name, value);
    request.setTimeout(std::chrono::seconds(3));
    auto pending = std::async(std::launch::async,
                              [request] { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(server.requests().size(), 1);
    const auto wire = server.requests().constFirst();
    if (value.isEmpty()) {
        QVERIFY(!wire.toLower().contains("\r\naccept:"));
    } else {
        QVERIFY(wire.contains("\r\nX-Bytes: " + value + "\r\n"));
    }
}

void tst_QCBlockingRequestConfig::rejectsStructuredProxyHost_data()
{
    QTest::addColumn<QString>("host");
    QTest::newRow("scheme") << QStringLiteral("http://127.0.0.1");
    QTest::newRow("userinfo") << QStringLiteral("user@127.0.0.1");
    QTest::newRow("port") << QStringLiteral("127.0.0.1:8080");
    QTest::newRow("path") << QStringLiteral("127.0.0.1/resource");
    QTest::newRow("query") << QStringLiteral("127.0.0.1?query");
    QTest::newRow("fragment") << QStringLiteral("127.0.0.1#fragment");
    QTest::newRow("ipv6-with-port") << QStringLiteral("[::1]:8080");
}

void tst_QCBlockingRequestConfig::rejectsStructuredProxyHost()
{
    QFETCH(QString, host);
    HttpScriptServer server({HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    QCNetworkProxyConfig proxy;
    proxy.setType(QCNetworkProxyConfig::ProxyType::Http);
    proxy.setHostName(host);
    proxy.setPort(quint16(server.url().port()));
    QVERIFY(!proxy.isValid());
    auto request = makeRequest(server.url());
    request.setProxyConfig(proxy);
    request.setTimeout(std::chrono::seconds(3));
    auto pending = std::async(std::launch::async,
                              [request] { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QCOMPARE(result.error(), NetworkError::InvalidRequest);
    QVERIFY2(result.errorMessage().contains(QStringLiteral("explicit proxy")),
             qPrintable(result.errorMessage()));
    QCOMPARE(server.connectionCount(), 0);
}

void tst_QCBlockingRequestConfig::preservesExplicitHeadersOverRequestConfig()
{
    UploadEchoServer server;
    QVERIFY(server.start());

    QCNetworkRequest request = makeRequest(server.url(QStringLiteral("/explicit")));
    request.setRawHeader(QByteArrayLiteral("Referer"),
                         QByteArrayLiteral("https://header.example/source"));
    request.setRawHeader(QByteArrayLiteral("Accept-Encoding"), QByteArrayLiteral("identity"));
    request.setReferer(QStringLiteral("https://config.example/source"));
    request.setAcceptedEncodings({QStringLiteral("gzip")});

    const auto result = makeClient().get(request);
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));

    const auto captured = server.lastRequest();
    QCOMPARE(headerValue(captured, QByteArrayLiteral("Referer")),
             QByteArrayLiteral("https://header.example/source"));
    QCOMPARE(headerValue(captured, QByteArrayLiteral("Accept-Encoding")),
             QByteArrayLiteral("identity"));
}

void tst_QCBlockingRequestConfig::rejectsUnsupportedAllowedProtocolsByDefault()
{
    ScopedEnvVar forcedCapabilityError("QCURL_TEST_FORCE_CAPABILITY_ERROR",
                                       QByteArrayLiteral("CURLOPT_PROTOCOLS_STR"));

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:1/blocked")));
    request.setAllowedProtocols(QCurl::QCNetworkProtocol::Http);

    const auto result = makeClient().get(request);
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::UnsupportedCapability);
    QVERIFY2(result.errorMessage().contains(QStringLiteral("CURLOPT_PROTOCOLS_STR")),
             qPrintable(result.errorMessage()));
}

void tst_QCBlockingRequestConfig::rejectsNonHttpCoreUrls()
{
    const QList<QUrl> urls{
        QUrl(QStringLiteral("file:///tmp/qcurl-core-protocol-test")),
        QUrl(QStringLiteral("ftp://127.0.0.1:1/resource")),
        QUrl(QStringLiteral("ftps://127.0.0.1:1/resource")),
    };

    for (const QUrl &url : urls) {
        const auto result = makeClient().get(makeRequest(url));
        QVERIFY2(!result.isSuccess(), qPrintable(url.toString()));
        QCOMPARE(result.error(), NetworkError::InvalidRequest);
        QVERIFY2(result.errorMessage().contains(QStringLiteral("HTTP/HTTPS")),
                 qPrintable(result.errorMessage()));
    }
}

void tst_QCBlockingRequestConfig::rejectsHttpRedirectToFtp()
{
    UploadEchoServer::ResponsePlan plan;
    plan.statusLine   = QByteArrayLiteral("HTTP/1.1 302 Found");
    plan.extraHeaders = {QByteArrayLiteral("Location: ftp://127.0.0.1:1/resource")};
    UploadEchoServer server(std::move(plan));
    QVERIFY(server.start());

    auto request = makeRequest(server.url(QStringLiteral("/redirect")));
    request.setFollowLocation(true);
    const auto result = makeClient().get(request);
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.diagnosticCurlCode(), static_cast<int>(CURLE_UNSUPPORTED_PROTOCOL));
}

void tst_QCBlockingRequestConfig::rejectsSlistAppendFailure()
{
    ScopedEnvVar forcedSlistError("QCURL_TEST_FORCE_SLIST_APPEND_ERROR",
                                  QByteArrayLiteral("CURLOPT_RESOLVE:2"));

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:1/blocked")));
    QCOMPARE(request.setResolveOverride(QStringList{
                 QStringLiteral("example.com:80:127.0.0.1"),
                 QStringLiteral("example.net:80:127.0.0.1"),
             }),
             QCNetworkConfigUpdateResult::Applied);

    const auto result = makeClient().get(request);
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::InvalidRequest);
    QVERIFY2(result.errorMessage().contains(QStringLiteral("CURLOPT_RESOLVE")),
             qPrintable(result.errorMessage()));
}

void tst_QCBlockingRequestConfig::rejectsHeaderAppendFailure()
{
    ScopedEnvVar forcedSlistError("QCURL_TEST_FORCE_SLIST_APPEND_ERROR",
                                  QByteArrayLiteral("CURLOPT_HTTPHEADER"));

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:1/blocked")));
    request.setRawHeader(QByteArrayLiteral("Authorization"), QByteArrayLiteral("redacted"));

    const auto result = makeClient().get(request);
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::InvalidRequest);
    QVERIFY2(result.errorMessage().contains(QStringLiteral("CURLOPT_HTTPHEADER")),
             qPrintable(result.errorMessage()));
}

void tst_QCBlockingRequestConfig::rejectsRequiredSetoptFailure()
{
    ScopedEnvVar forcedSetoptError("QCURL_TEST_FORCE_SETOPT_ERROR",
                                   QByteArrayLiteral("CURLOPT_WRITEFUNCTION"));

    QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:1/blocked")));
    const auto result = makeClient().get(request);

    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::InvalidRequest);
    QVERIFY2(result.errorMessage().contains(QStringLiteral("CURLOPT_WRITEFUNCTION")),
             qPrintable(result.errorMessage()));
}

namespace {
QCNetworkRequest nativePolicyRequest(const QUrl &url, const QByteArray &option, bool effective)
{
    auto request = makeRequest(url);
    if (!effective) {
        request.setFollowLocation(false);
        request.setTimeout(std::chrono::milliseconds(0));
        request.setConnectTimeout(std::chrono::milliseconds(0));
        request.setReferer(QStringLiteral("private-marker"));
        request.setRawHeader("Referer", {});
        request.setAcceptedEncodings({QStringLiteral("gzip")});
        request.setRawHeader("Accept-Encoding", {});
        QCNetworkHttpAuthConfig auth;
        auth.setUserName(QStringLiteral("private-marker"));
        request.setHttpAuth(auth);
        request.setRawHeader("Authorization", {});
        return request;
    }
    request.setFollowLocation(true);
    request.setReferer(QStringLiteral("private-marker"));
    request.setAutoDecompressionEnabled(true);
    Q_UNUSED(request.setMaxRedirects(3));
    request.setPostRedirectPolicy(QCNetworkPostRedirectPolicy::KeepPostAll);
    request.setAutoRefererEnabled(true);
    request.setTimeout(std::chrono::seconds(3));
    request.setConnectTimeout(std::chrono::seconds(1));
    Q_UNUSED(request.setMaxDownloadBytesPerSec(1024));
    Q_UNUSED(request.setMaxUploadBytesPerSec(1024));
    request.setRange(1, 3);
    request.setRawHeader("Authorization", "private-marker");
    request.setAllowUnrestrictedSensitiveHeadersOnRedirect(true);
    if (option == "CURLOPT_CAINFO") {
        auto tls = request.sslConfig();
        tls.setCaCertPath(QStringLiteral("private-marker"));
        request.setSslConfig(tls);
    }
    return request;
}

void addCommonOptionRows()
{
    const QList<QByteArray> required = {"CURLOPT_PROTOCOLS_STR",
                                        "CURLOPT_REDIR_PROTOCOLS_STR",
                                        "CURLOPT_FOLLOWLOCATION",
                                        "CURLOPT_MAXREDIRS",
                                        "CURLOPT_POSTREDIR",
                                        "CURLOPT_AUTOREFERER",
                                        "CURLOPT_REFERER",
                                        "CURLOPT_ACCEPT_ENCODING",
                                        "CURLOPT_RANGE",
                                        "CURLOPT_MAX_RECV_SPEED_LARGE",
                                        "CURLOPT_MAX_SEND_SPEED_LARGE",
                                        "CURLOPT_UNRESTRICTED_AUTH",
                                        "CURLOPT_SSL_VERIFYPEER",
                                        "CURLOPT_SSL_VERIFYHOST",
                                        "CURLOPT_CAINFO",
                                        "CURLOPT_CONNECTTIMEOUT_MS",
                                        "CURLOPT_TIMEOUT_MS"};
    for (const auto &option : required) {
        for (bool capability : {false, true}) {
            QTest::newRow(option + (capability ? "-capability" : "-argument"))
                << option << true << capability << QByteArray{};
        }
    }
    for (const auto &option : {"CURLOPT_HTTP_VERSION",
                               "CURLOPT_CAINFO",
                               "CURLOPT_CONNECTTIMEOUT_MS",
                               "CURLOPT_TIMEOUT_MS",
                               "CURLOPT_MAXREDIRS",
                               "CURLOPT_REDIR_PROTOCOLS_STR",
                               "CURLOPT_REFERER",
                               "CURLOPT_ACCEPT_ENCODING",
                               "CURLOPT_USERNAME",
                               "CURLOPT_HTTPAUTH",
                               "CURLOPT_UNRESTRICTED_AUTH"}) {
        QTest::newRow(QByteArray(option) + "-inactive")
            << QByteArray(option) << false << false << QByteArray{};
    }
}

void addProxyOptionRows()
{
    for (const auto mode : {"implicit", "none", "anonymous", "credentials"}) {
        for (const auto option : {"CURLOPT_PROXY",
                                  "CURLOPT_NOPROXY",
                                  "CURLOPT_PROXYPORT",
                                  "CURLOPT_PROXYTYPE",
                                  "CURLOPT_PROXYUSERNAME",
                                  "CURLOPT_PROXYPASSWORD",
                                  "CURLOPT_PROXYAUTH"}) {
            const bool effective = QByteArray(mode) != "anonymous"
                                   || QByteArray(option) != "CURLOPT_PROXYAUTH";
            for (bool capability : {false, true}) {
                auto name = QByteArray(option) + '-' + mode
                            + (capability ? "-capability" : "-argument");
                QTest::newRow(name)
                    << QByteArray(option) << effective << capability << QByteArray(mode);
            }
        }
    }
}

void verifyOptionFailure(const QCBlockingNetworkResult &result,
                         const QCNetworkReply *reply,
                         const QByteArray &option,
                         bool capability)
{
    const bool protocol = option == "CURLOPT_PROTOCOLS_STR"
                          || option == "CURLOPT_REDIR_PROTOCOLS_STR";
    QCOMPARE(result.error(),
             capability && protocol ? NetworkError::UnsupportedCapability
                                    : NetworkError::InvalidRequest);
    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY2(result.errorMessage().contains(QString::fromLatin1(option)),
             qPrintable(result.errorMessage()));
    QVERIFY2(reply->errorString().contains(QString::fromLatin1(option)),
             qPrintable(reply->errorString()));
    QVERIFY(!result.errorMessage().contains(QStringLiteral("private-")));
    QVERIFY(!reply->errorString().contains(QStringLiteral("private-")));
    QCOMPARE(result.statusCode(), 0);
    QCOMPARE(reply->httpStatusCode(), 0);
    QCOMPARE(result.diagnosticCurlCode(), std::optional<int>{});
    QCOMPARE(reply->diagnosticCurlCode(), std::optional<int>{});
}

void verifyInactiveOption(const QCBlockingNetworkResult &result,
                          QCNetworkReply *reply,
                          const HttpScriptServer &server)
{
    QCOMPARE(result.statusCode(), 200);
    QCOMPARE(reply->httpStatusCode(), 200);
    QCOMPARE(result.diagnosticCurlCode(), std::optional<int>{CURLE_OK});
    QCOMPARE(reply->diagnosticCurlCode(), std::optional<int>{CURLE_OK});
    QCOMPARE(result.body(), QByteArray("ok"));
    QCOMPARE(reply->readAll().value_or(QByteArray{}), QByteArray("ok"));
    QCOMPARE(server.connectionCount(), 2);
    QCOMPARE(server.requests().size(), 2);
    for (const auto &wire : server.requests()) {
        QVERIFY(!wire.toLower().contains("\r\nreferer:"));
        QVERIFY(!wire.toLower().contains("\r\naccept-encoding:"));
        QVERIFY(!wire.toLower().contains("\r\nauthorization:"));
        QVERIFY(!wire.toLower().contains("\r\nproxy-authorization:"));
    }
}

} // namespace

void tst_QCBlockingRequestConfig::commonNativePolicy_data()
{
    QTest::addColumn<QByteArray>("option");
    QTest::addColumn<bool>("effective");
    QTest::addColumn<bool>("capability");
    QTest::addColumn<QByteArray>("proxyMode");
    addCommonOptionRows();
    addProxyOptionRows();
}

void tst_QCBlockingRequestConfig::commonNativePolicy()
{
    QFETCH(QByteArray, option);
    QFETCH(bool, effective);
    QFETCH(bool, capability);
    QFETCH(QByteArray, proxyMode);
    if (!qEnvironmentVariableIsSet(kProxyPolicyChild)) {
        runPolicyChild(isolatedPolicyEnvironment());
        return;
    }
    ScopedEnvVar forced(capability ? "QCURL_TEST_FORCE_CAPABILITY_ERROR"
                                   : "QCURL_TEST_FORCE_SETOPT_ERROR",
                        option);
    HttpScriptServer server({HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    const auto request = proxyMode.isEmpty()
                             ? nativePolicyRequest(server.url(), option, effective)
                             : proxyPolicyRequest(server.url(), proxyMode, server.url());
    auto pending       = std::async(std::launch::async,
                                    [request]() { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QCNetworkAccessManager manager;
    auto *reply = manager.get(request);
    QVERIFY(reply);
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 5000);
    QCOMPARE(result.isSuccess(), !effective);
    QCOMPARE(reply->error() == NetworkError::NoError, !effective);
    if (effective) {
        verifyOptionFailure(result, reply, option, capability);
        QCOMPARE(server.connectionCount(), 0);
        QCOMPARE(server.requests().size(), 0);
    } else {
        verifyInactiveOption(result, reply, server);
    }
}

void tst_QCBlockingRequestConfig::proxyEasyReuse_data()
{
    QTest::addColumn<QByteArray>("adapter");
    QTest::addColumn<bool>("bypass");
    for (const auto adapter : {"native", "core", "blocking"}) {
        for (const bool bypass : {false, true}) {
            QTest::newRow(QByteArray(adapter) + (bypass ? "-bypass" : "-environment"))
                << QByteArray(adapter) << bypass;
        }
    }
}

void tst_QCBlockingRequestConfig::proxyEasyReuse()
{
    QFETCH(QByteArray, adapter);
    QFETCH(bool, bypass);
    if (qEnvironmentVariableIsSet(kProxyPolicyChild)) {
        verifyReuseChild(adapter, bypass);
    } else {
        verifyReuseParent(bypass);
    }
}

void tst_QCBlockingRequestConfig::lowSpeedValidation_data()
{
    QTest::addColumn<int>("seconds");
    QTest::addColumn<long>("rate");
    QTest::addColumn<bool>("valid");
    QTest::newRow("negative-time") << -1 << 1L << false;
    QTest::newRow("negative-rate") << 1 << -1L << false;
    QTest::newRow("zero") << 0 << 0L << true;
    QTest::newRow("unset") << -2 << -2L << true;
}

void tst_QCBlockingRequestConfig::lowSpeedValidation()
{
    QFETCH(int, seconds);
    QFETCH(long, rate);
    QFETCH(bool, valid);
    HttpScriptServer server({HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    auto request = makeRequest(server.url());
    auto timeout = request.timeoutConfig();
    if (seconds != -2) {
        timeout.setLowSpeedTime(std::chrono::seconds(seconds));
        timeout.setLowSpeedLimit(rate);
    }
    request.setTimeoutConfig(timeout);
    auto pending = std::async(std::launch::async,
                              [request] { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    QCOMPARE(pending.get().error(), valid ? NetworkError::NoError : NetworkError::InvalidRequest);
    QCOMPARE(server.connectionCount(), valid ? 1 : 0);
}

QTEST_MAIN(tst_QCBlockingRequestConfig)
#include "tst_QCBlockingRequestConfig.moc"
