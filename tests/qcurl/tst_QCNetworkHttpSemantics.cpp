#include "QCBlockingNetworkClient.h"
#include "QCNetworkAccessManager.h"
#include "QCNetworkProxyConfig.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkTimeoutConfig.h"
#include "qcnetwork_retry_policy_test_helper.h"
#include "qcurl_http_script_server.h"

#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>

#include <chrono>
#include <curl/curl.h>
#include <future>
#include <memory>

using namespace QCurl;

namespace {
bool nativeRequest(const QUrl &url,
                   const QByteArray &method,
                   const QList<RawHeaderPair> &fields = {{"accept", "second"}})
{
    CURL *handle = curl_easy_init();
    if (!handle) {
        return false;
    }
    const QByteArray encoded = url.toEncoded();
    curl_slist *headers      = nullptr;
    for (const auto &[name, value] : fields) {
        headers = curl_slist_append(headers, (name + ": " + value).constData());
    }
    curl_easy_setopt(handle, CURLOPT_URL, encoded.constData());
    curl_easy_setopt(handle, CURLOPT_PROXY, "");
    curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, method.constData());
    curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(
        handle, CURLOPT_WRITEFUNCTION, +[](char *, size_t size, size_t count, void *) {
            return size * count;
        });
    curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, 5000L);
    const auto code = curl_easy_perform(handle);
    curl_easy_cleanup(handle);
    curl_slist_free_all(headers);
    return code == CURLE_OK;
}
} // namespace

class tst_QCNetworkHttpSemantics : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY_MOVE(tst_QCNetworkHttpSemantics)

public:
    tst_QCNetworkHttpSemantics() = default;

private Q_SLOTS:
    void methodAndHeaders_data();
    void methodAndHeaders();
    void headSemantics_data();
    void headSemantics();
    void httpStatusMapping_data();
    void httpStatusMapping();
    void invalidProxyType();
    void rangeAndRawHeaderBytes_data();
    void rangeAndRawHeaderBytes();
    void orderedRawHeaders_data();
    void orderedRawHeaders();
    void invalidRawHeaders_data();
    void invalidRawHeaders();
    void lowSpeedValidation_data();
    void lowSpeedValidation();
    void redirectCredentials_data();
    void redirectCredentials();
    void redirectFollowLocation_data();
    void redirectFollowLocation();
    void connectResponseHeadersAreNotOriginHeaders_data();
    void connectResponseHeadersAreNotOriginHeaders();
};

void tst_QCNetworkHttpSemantics::methodAndHeaders_data()
{
    QTest::addColumn<QByteArray>("method");
    QTest::newRow("mixed-case") << QByteArray("mIxEd");
    QTest::newRow("lowercase-standard-name") << QByteArray("get");
    QTest::newRow("lowercase-head") << QByteArray("head");
    QTest::newRow("extension-token") << QByteArray("X!TOKEN");
}

void tst_QCNetworkHttpSemantics::methodAndHeaders()
{
    QFETCH(QByteArray, method);
    HttpScriptServer server({HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    QCNetworkRequest request(server.url());
    request.setRawHeader("Accept", "first");
    request.setRawHeader("accept", "second");
    QCOMPARE(request.rawHeaders().size(), 1);
    QCOMPARE(request.rawHeader("ACCEPT"), QByteArray("second"));
    QCNetworkAccessManager manager;
    auto *reply = manager.sendCustomRequest(request, method);
    QSignalSpy firstDone(reply, &QCNetworkReply::finished);
    QVERIFY(firstDone.wait());
    QCOMPARE(reply->error(), NetworkError::NoError);
    manager.enableRequestScheduler(true);
    reply = manager.sendCustomRequest(request, method);
    QSignalSpy secondDone(reply, &QCNetworkReply::finished);
    QVERIFY(secondDone.wait());
    QCOMPARE(reply->error(), NetworkError::NoError);
    auto blocking = std::async(std::launch::async, [request, method]() {
        return QCBlockingNetworkClient().sendCustomRequest(request, method);
    });
    QTRY_VERIFY(blocking.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    QCOMPARE(blocking.get().error(), NetworkError::NoError);
    auto native = std::async(std::launch::async,
                             [url = server.url(), method]() { return nativeRequest(url, method); });
    QTRY_VERIFY(native.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    QVERIFY(native.get());
    QCOMPARE(server.requests().size(), 4);
    for (const auto &wireRequest : server.requests()) {
        QCOMPARE(wireRequest.split(' ').first(), method);
        int headerCount = 0;
        for (const auto &line : wireRequest.split('\n')) {
            if (line.toLower().startsWith("accept:")) {
                ++headerCount;
                QCOMPARE(line.mid(line.indexOf(':') + 1).trimmed(), QByteArray("second"));
            }
        }
        QCOMPARE(headerCount, 1);
    }
}

void tst_QCNetworkHttpSemantics::headSemantics_data()
{
    QTest::addColumn<bool>("custom");
    QTest::addColumn<QByteArray>("payload");
    QTest::newRow("builtin") << false << QByteArray();
    QTest::newRow("custom") << true << QByteArray();
    QTest::newRow("custom-empty") << true << QByteArray("");
    QTest::newRow("custom-payload") << true << QByteArray("request-body");
}

void tst_QCNetworkHttpSemantics::headSemantics()
{
    QFETCH(bool, custom);
    QFETCH(QByteArray, payload);
    // HEAD 的 Content-Length 描述 GET 时的正文长度，线上并不返回这些字节。
    auto response = HttpScriptServer::response(200, payload.isEmpty() ? "abcdef" : "");
    response.body.clear();
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QCNetworkRequest request(server.url());
    request.setTimeout(std::chrono::milliseconds(3000));
    const auto send = [&](auto &client) {
        if (!custom) {
            return client.head(request);
        }
        return payload.isNull() ? client.sendCustomRequest(request, "HEAD")
                                : client.sendCustomRequest(request, "HEAD", payload);
    };
    QCNetworkAccessManager manager;
    auto *reply = send(manager);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait());
    auto pending = std::async(std::launch::async, [&send] {
        QCBlockingNetworkClient client;
        return send(client);
    });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QCOMPARE(server.requests().size(), 2);
    for (const auto &wire : server.requests()) {
        QVERIFY(wire.startsWith("HEAD "));
        QCOMPARE(wire.mid(wire.indexOf("\r\n\r\n") + 4), payload);
    }
    QCOMPARE(reply->httpStatusCode(), 200);
    QCOMPARE(result.statusCode(), 200);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(result.error(), NetworkError::NoError);
}

void tst_QCNetworkHttpSemantics::httpStatusMapping_data()
{
    QTest::addColumn<int>("status");
    QTest::addColumn<bool>("truncated");
    QTest::addColumn<NetworkError>("expected");
    QTest::newRow("success") << 200 << false << NetworkError::NoError;
    QTest::newRow("last-server-error") << 599 << false << static_cast<NetworkError>(599);
    QTest::newRow("out-of-range") << 600 << false << NetworkError::Unknown;
    QTest::newRow("truncated") << 600 << true << fromCurlCode(CURLE_PARTIAL_FILE);
}

void tst_QCNetworkHttpSemantics::httpStatusMapping()
{
    QFETCH(int, status);
    QFETCH(bool, truncated);
    QFETCH(NetworkError, expected);
    auto response = HttpScriptServer::response(status, "body");
    if (truncated) {
        response.body.chop(1);
    }
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    auto *reply = manager.get(QCNetworkRequest(server.url()));
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait());
    QCOMPARE(reply->httpStatusCode(), status);
    QCOMPARE(reply->error(), expected);
    QCOMPARE(reply->state(), status == 200 ? ReplyState::Finished : ReplyState::Error);
}

void tst_QCNetworkHttpSemantics::invalidProxyType()
{
    HttpScriptServer server({HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    using Type = QCNetworkProxyConfig::ProxyType;
    QCNetworkProxyConfig proxy;
    QVERIFY(proxy.isValid());
    proxy.setHostName(server.url().host());
    proxy.setPort(static_cast<quint16>(server.url().port()));
    for (const auto type :
         {Type::Http, Type::Https, Type::Socks4, Type::Socks4A, Type::Socks5, Type::Socks5Hostname}) {
        proxy.setType(type);
        QVERIFY(proxy.isValid());
    }
    proxy.setType(static_cast<Type>(999));
    QCNetworkRequest request(server.url());
    request.setProxyConfig(proxy);
    request.setTimeout(std::chrono::milliseconds(3000));
    QCNetworkAccessManager manager;
    auto *reply = manager.get(request);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(reply->isFinished() || done.wait());
    auto pending = std::async(std::launch::async,
                              [request] { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    QCOMPARE(server.connectionCount(), 0);
    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QCOMPARE(pending.get().error(), NetworkError::InvalidRequest);
    QVERIFY(!proxy.isValid());
}

void tst_QCNetworkHttpSemantics::rangeAndRawHeaderBytes_data()
{
    QTest::addColumn<int>("end");
    QTest::newRow("no-range") << -1;
    QTest::newRow("one-byte") << 4;
    QTest::newRow("multiple-bytes") << 6;
}

void tst_QCNetworkHttpSemantics::rangeAndRawHeaderBytes()
{
    QFETCH(int, end);
    const QByteArray body(end < 0 ? 10 : end - 3, 'r');
    HttpScriptServer server({HttpScriptServer::response(end < 0 ? 200 : 206, body)});
    QVERIFY(server.start());
    QCNetworkRequest request(server.url());
    if (end >= 0) {
        request.setRange(4, end);
    }
    const QByteArray value = end == 4 ? QByteArray("ascii") : QByteArray("raw-") + char(0xe9);
    request.setRawHeader("X-Raw", value);
    request.setRawHeader("X-Ascii", "ascii");
    QCNetworkAccessManager manager;
    auto *reply = manager.get(request);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait());
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->httpStatusCode(), end < 0 ? 200 : 206);
    QCOMPARE(reply->readAll().value(), body);
    const auto wire = server.requests().constFirst();
    QVERIFY(wire.contains("X-Raw: " + value + "\r\n"));
    QVERIFY(wire.contains("X-Ascii: ascii\r\n"));
    if (end >= 0) {
        QVERIFY(wire.contains("Range: bytes=4-" + QByteArray::number(end) + "\r\n"));
    } else {
        QVERIFY(!wire.toLower().contains("\r\nrange:"));
    }
    reply->deleteLater();
}

void tst_QCNetworkHttpSemantics::orderedRawHeaders_data()
{
    QTest::addColumn<bool>("replace");
    QTest::addColumn<bool>("retry");
    QTest::addColumn<QList<QByteArray>>("expected");
    QTest::newRow("append") << false << false
                            << QList<QByteArray>{"X-Z: a\r", "X-A: b\r", "x-z: c\r"};
    QTest::newRow("replace") << true << false << QList<QByteArray>{"x-Z: d\r", "X-A: b\r"};
    QTest::newRow("append-retry-503-to-200")
        << false << true << QList<QByteArray>{"X-Z: a\r", "X-A: b\r", "x-z: c\r"};
}

void tst_QCNetworkHttpSemantics::orderedRawHeaders()
{
    QFETCH(bool, replace);
    QFETCH(bool, retry);
    QFETCH(QList<QByteArray>, expected);
    HttpScriptServer server({HttpScriptServer::response(retry ? 503 : 200, "ok"),
                             HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    QCNetworkRequest request(server.url());
    request.appendRawHeader("X-Z", "a").appendRawHeader("X-A", "b").appendRawHeader("x-z", "c");
    request.appendRawHeader("X-Empty", {});
    if (replace) {
        request.setRawHeader("x-Z", "d");
    }
    if (retry) {
        request.setRetryPolicy(TestSupport::makeRetryPolicyOrFail(1, std::chrono::milliseconds{10}));
    }
    QCNetworkAccessManager manager;
    auto *reply = manager.get(request);
    QTRY_VERIFY(reply->isFinished());
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->httpStatusCode(), 200);
    QCOMPARE(reply->retryAttemptCount(), retry ? 1 : 0);
    if (!retry) {
        manager.enableRequestScheduler(true);
        reply = manager.get(request);
        QTRY_VERIFY(reply->isFinished());
        QCOMPARE(reply->error(), NetworkError::NoError);
        auto blocking = std::async(std::launch::async,
                                   [request] { return QCBlockingNetworkClient().get(request); });
        QTRY_VERIFY(blocking.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
        QCOMPARE(blocking.get().error(), NetworkError::NoError);
        const QList<RawHeaderPair> fields
            = replace
                  ? QList<RawHeaderPair>{{"x-Z", "d"}, {"X-A", "b"}, {"X-Empty", {}}}
                  : QList<RawHeaderPair>{{"X-Z", "a"}, {"X-A", "b"}, {"x-z", "c"}, {"X-Empty", {}}};
        auto native = std::async(std::launch::async, [url = server.url(), fields] {
            return nativeRequest(url, "GET", fields);
        });
        QTRY_VERIFY(native.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
        QVERIFY(native.get());
    }
    QCOMPARE(server.requests().size(), retry ? 2 : 4);
    // 重试行逐次核对服务端实收字节，不能用本地请求对象或按名回查代替。
    for (const auto &wire : server.requests()) {
        QList<QByteArray> actual;
        for (const auto &line : wire.split('\n')) {
            if (line.toLower().startsWith("x-")) {
                actual.append(line);
            }
        }
        QCOMPARE(actual, expected);
    }
}

void tst_QCNetworkHttpSemantics::invalidRawHeaders_data()
{
    QTest::addColumn<QByteArray>("name");
    QTest::addColumn<QByteArray>("value");
    QTest::newRow("duplicate-host") << QByteArray("Host") << QByteArray("localhost");
    QTest::newRow("conflicting-length") << QByteArray("Content-Length") << QByteArray("0");
    QTest::newRow("name-colon") << QByteArray("X:") << QByteArray("test");
    QTest::newRow("name-space") << QByteArray("X Bad") << QByteArray("test");
    QTest::newRow("name-empty") << QByteArray() << QByteArray("test");
    QTest::newRow("name-nul") << QByteArray("X\0Bad", 5) << QByteArray("test");
    QTest::newRow("value-cr") << QByteArray("X-Test") << QByteArray("\r");
    QTest::newRow("value-lf") << QByteArray("X-Test") << QByteArray("\n");
    QTest::newRow("value-nul") << QByteArray("X-Test") << QByteArray("test\0rest", 9);
    QTest::newRow("value-control") << QByteArray("X-Test") << QByteArray(1, char(0x1f));
}

void tst_QCNetworkHttpSemantics::invalidRawHeaders()
{
    QFETCH(QByteArray, name);
    QFETCH(QByteArray, value);
    HttpScriptServer server({HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    QCNetworkRequest request(server.url());
    request.appendRawHeader(name, value);
    if (name == "Host") {
        request.appendRawHeader("host", value);
    } else if (name == "Content-Length") {
        request.appendRawHeader("content-length", "1");
    } else {
        // 末条合法也不能掩盖前面的无效值。
        request.appendRawHeader("X-Test", "valid");
    }
    QCNetworkAccessManager manager;
    auto *reply = manager.get(request);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(reply->isFinished() || done.wait(3000));
    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    auto blocking = std::async(std::launch::async,
                               [request]() { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(blocking.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    QCOMPARE(blocking.get().error(), NetworkError::InvalidRequest);
    QCOMPARE(server.connectionCount(), 0);
}

void tst_QCNetworkHttpSemantics::lowSpeedValidation_data()
{
    QTest::addColumn<int>("seconds");
    QTest::addColumn<long>("rate");
    QTest::addColumn<bool>("valid");
    QTest::newRow("negative-time") << -1 << 1L << false;
    QTest::newRow("negative-rate") << 1 << -1L << false;
    QTest::newRow("zero") << 0 << 0L << true;
    QTest::newRow("unset") << -2 << -2L << true;
    QTest::newRow("positive-timeout") << 1 << 1024L << true;
}

void tst_QCNetworkHttpSemantics::lowSpeedValidation()
{
    QFETCH(int, seconds);
    QFETCH(long, rate);
    QFETCH(bool, valid);
    auto response = HttpScriptServer::response(200, "ok");
    if (seconds == 1 && rate > 0) {
        response.delayMs = 2200;
    }
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QCNetworkRequest request(server.url());
    auto timeout = request.timeoutConfig();
    if (seconds != -2) {
        timeout.setLowSpeedTime(std::chrono::seconds(seconds));
        timeout.setLowSpeedLimit(rate);
    }
    request.setTimeoutConfig(timeout);
    QCNetworkAccessManager manager;
    auto *reply = manager.get(request);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait(5000));
    const auto expected = !valid         ? NetworkError::InvalidRequest
                          : seconds == 1 ? NetworkError::ConnectionTimeout
                                         : NetworkError::NoError;
    QCOMPARE(reply->error(), expected);
    QCOMPARE(server.connectionCount(), valid ? 1 : 0);
    reply->deleteLater();
}

void tst_QCNetworkHttpSemantics::redirectFollowLocation_data()
{
    QTest::addColumn<bool>("blocking");
    QTest::addColumn<int>("followMode");
    QTest::newRow("core-default") << false << -1;
    QTest::newRow("core-explicit-off") << false << 0;
    QTest::newRow("core-explicit-on") << false << 1;
    QTest::newRow("blocking-default") << true << -1;
    QTest::newRow("blocking-explicit-off") << true << 0;
    QTest::newRow("blocking-explicit-on") << true << 1;
}

void tst_QCNetworkHttpSemantics::redirectFollowLocation()
{
    QFETCH(bool, blocking);
    QFETCH(int, followMode);
    const bool follows            = followMode == 1;
    const QByteArray redirectBody = QByteArrayLiteral("redirect-page");
    HttpScriptServer server({
        HttpScriptServer::response(302, redirectBody, QByteArrayLiteral("Location: /target\r\n")),
        HttpScriptServer::response(200, QByteArrayLiteral("final-body")),
    });
    QVERIFY(server.start());
    QCNetworkRequest request(server.url());
    request.setTimeout(std::chrono::milliseconds(3000));
    if (followMode >= 0) {
        request.setFollowLocation(follows);
    }
    const int expectedStatus      = follows ? 200 : 302;
    const QByteArray expectedBody = follows ? QByteArrayLiteral("final-body") : redirectBody;

    if (blocking) {
        auto pending = std::async(std::launch::async,
                                  [request]() { return QCBlockingNetworkClient().get(request); });
        QTRY_VERIFY_WITH_TIMEOUT(pending.wait_for(std::chrono::milliseconds(0))
                                     == std::future_status::ready,
                                 4000);
        const auto result = pending.get();
        QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
        QCOMPARE(result.statusCode(), expectedStatus);
        QCOMPARE(result.body(), expectedBody);
    } else {
        QCNetworkAccessManager manager;
        auto *reply = manager.get(request);
        QSignalSpy done(reply, &QCNetworkReply::finished);
        QVERIFY(reply->isFinished() || done.wait(4000));
        QCOMPARE(reply->httpStatusCode(), expectedStatus);
        QCOMPARE(reply->error(), NetworkError::NoError);
        const auto body = reply->readAll();
        QVERIFY(body.has_value());
        QCOMPARE(body.value(), expectedBody);
        reply->deleteLater();
    }

    QCOMPARE(server.requests().size(), follows ? 2 : 1);
}

void tst_QCNetworkHttpSemantics::redirectCredentials_data()
{
    QTest::addColumn<bool>("authorized");
    QTest::addColumn<bool>("configuredAuth");
    for (bool authorized : {false, true}) {
        for (bool configuredAuth : {false, true}) {
            QTest::newRow(QByteArray(authorized ? "authorized" : "restricted")
                          + (configuredAuth ? "-configured" : "-raw"))
                << authorized << configuredAuth;
        }
    }
}

void tst_QCNetworkHttpSemantics::redirectCredentials()
{
    QFETCH(bool, authorized);
    QFETCH(bool, configuredAuth);
    HttpScriptServer target({HttpScriptServer::response(200, "ok")});
    QVERIFY(target.start());
    HttpScriptServer origin(
        {HttpScriptServer::response(302, "", "Location: " + target.url().toEncoded() + "\r\n")});
    QVERIFY(origin.start());
    QCNetworkRequest request(origin.url());
    request.setFollowLocation(true);
    request.setRawHeader("Cookie", "session=private-marker");
    request.setAllowUnrestrictedSensitiveHeadersOnRedirect(authorized);
    if (configuredAuth) {
        QCNetworkHttpAuthConfig auth;
        auth.setUserName(QStringLiteral("user"));
        auth.setPassword(QStringLiteral("private-marker"));
        request.setHttpAuth(auth);
    } else {
        request.setRawHeader("Authorization", "Bearer private-marker");
    }
    QCNetworkAccessManager manager;
    auto *reply = manager.get(request);
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait());
    QCOMPARE(reply->error(), NetworkError::NoError);
    auto pending = std::async(std::launch::async,
                              [request]() { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(origin.requests().size(), 2);
    QCOMPARE(target.requests().size(), 2);
    for (const auto &wire : origin.requests()) {
        QVERIFY(wire.toLower().contains("\r\nauthorization:"));
        QVERIFY(wire.contains("session=private-marker"));
    }
    for (const auto &wire : target.requests()) {
        QCOMPARE(wire.toLower().contains("\r\nauthorization:"), authorized);
        QCOMPARE(wire.contains("session=private-marker"), authorized);
    }
}

void tst_QCNetworkHttpSemantics::connectResponseHeadersAreNotOriginHeaders_data()
{
    QTest::addColumn<bool>("blocking");
    QTest::addColumn<int>("proxyStatus");
    QTest::addColumn<bool>("redirectFirst");
    for (const bool blocking : {false, true}) {
        for (const bool redirectFirst : {false, true}) {
            const QByteArray prefix = QByteArray(blocking ? "blocking" : "core")
                                      + (redirectFirst ? "-redirect" : "-direct");
            QTest::newRow(prefix + "-connect-forbidden") << blocking << 403 << redirectFirst;
            QTest::newRow(prefix + "-connect-redirect-rejected")
                << blocking << 302 << redirectFirst;
            QTest::newRow(prefix + "-connect-accepted-then-disconnected")
                << blocking << 200 << redirectFirst;
        }
    }
}

void tst_QCNetworkHttpSemantics::connectResponseHeadersAreNotOriginHeaders()
{
    QFETCH(bool, blocking);
    QFETCH(int, proxyStatus);
    QFETCH(bool, redirectFirst);

    const QByteArray redirectHeaders = QByteArrayLiteral(
        "HTTP/1.1 302 Found\r\nLocation: https://origin.invalid/resource\r\n"
        "Content-Length: 0\r\nConnection: close\r\n\r\n");
    const QByteArray proxyHeaders = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(proxyStatus)
                                    + (proxyStatus == 200
                                           ? QByteArrayLiteral(" Connection Established\r\n")
                                           : QByteArrayLiteral(" Forbidden\r\n"))
                                    + QByteArrayLiteral(
                                        "X-Proxy-Marker: proxy-only\r\nRetry-After: 1\r\n")
                                    + (proxyStatus == 200
                                           ? QByteArrayLiteral("\r\n")
                                           : QByteArrayLiteral("Content-Length: 0\r\n"
                                                               "Connection: close\r\n\r\n"));

    int redirectRequests = 0;
    int connectRequests  = 0;
    QByteArray connectRequest;
    QPointer<QTcpSocket> tunnelSocket;
    QTcpServer proxyServer;
    QVERIFY(proxyServer.listen(QHostAddress::LocalHost, 0));
    connect(&proxyServer, &QTcpServer::newConnection, &proxyServer, [&]() {
        while (auto *socket = proxyServer.nextPendingConnection()) {
            auto received     = std::make_shared<QByteArray>();
            auto replied      = std::make_shared<bool>(false);
            const auto answer = [&, socket, received, replied, proxyHeaders]() {
                received->append(socket->readAll());
                if (*replied || !received->contains("\r\n\r\n")) {
                    return;
                }
                *replied = true;
                if (redirectFirst && received->startsWith("GET http://redirect.invalid/")) {
                    ++redirectRequests;
                    socket->write(redirectHeaders);
                    socket->disconnectFromHost();
                    return;
                }
                ++connectRequests;
                connectRequest = *received;
                socket->write(proxyHeaders);
                if (!blocking && proxyStatus == 200) {
                    tunnelSocket = socket;
                } else {
                    socket->disconnectFromHost();
                }
            };
            connect(socket, &QTcpSocket::readyRead, socket, answer);
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            if (socket->bytesAvailable() > 0) {
                answer();
            }
        }
    });

    const QByteArray expectedRaw = redirectFirst ? redirectHeaders + proxyHeaders : proxyHeaders;
    QCNetworkRequest request(QUrl(redirectFirst
                                      ? QStringLiteral("http://redirect.invalid/start")
                                      : QStringLiteral("https://origin.invalid/resource")));
    request.setFollowLocation(redirectFirst);
    request.setTimeout(std::chrono::milliseconds(3000));
    QCNetworkProxyConfig proxy;
    proxy.setType(QCNetworkProxyConfig::ProxyType::Http);
    proxy.setHostName(QStringLiteral("127.0.0.1"));
    proxy.setPort(static_cast<quint16>(proxyServer.serverPort()));
    request.setProxyConfig(proxy);

    if (blocking) {
        auto pending = std::async(std::launch::async,
                                  [request]() { return QCBlockingNetworkClient().get(request); });
        QTRY_VERIFY_WITH_TIMEOUT(pending.wait_for(std::chrono::milliseconds(0))
                                     == std::future_status::ready,
                                 5000);
        const auto result = pending.get();
        QCOMPARE(result.statusCode(), 0);
        QVERIFY(result.rawHeaders().isEmpty());
    } else {
        QCNetworkAccessManager manager;
        auto *reply = manager.get(request);
        QSignalSpy done(reply, &QCNetworkReply::finished);
        if (proxyStatus == 200) {
            // 暂不关闭隧道，验证在途普通头隔离，排除仅 completion 清理造成的假通过。
            QTRY_COMPARE_WITH_TIMEOUT(reply->rawHeaderData(), expectedRaw, 2000);
            QVERIFY(!reply->isFinished());
            QVERIFY(reply->rawHeaders().isEmpty());
            QVERIFY(!reply->finalResponseRetryAfter());
            QVERIFY(tunnelSocket);
            tunnelSocket->disconnectFromHost();
        }
        QVERIFY(reply->isFinished() || done.wait(5000));
        QCOMPARE(reply->httpStatusCode(), 0);
        QVERIFY(reply->rawHeaders().isEmpty());
        QVERIFY(reply->rawHeader(QByteArrayLiteral("X-Proxy-Marker")).isEmpty());
        QVERIFY(reply->rawHeader(QByteArrayLiteral("Retry-After")).isEmpty());
        QVERIFY(!reply->finalResponseRetryAfter());
        QCOMPARE(reply->rawHeaderData(), expectedRaw);
        reply->deleteLater();
    }

    QCOMPARE(redirectRequests, redirectFirst ? 1 : 0);
    QCOMPARE(connectRequests, 1);
    QVERIFY(connectRequest.startsWith("CONNECT origin.invalid:443 HTTP/1.1\r\n"));
}

QTEST_GUILESS_MAIN(tst_QCNetworkHttpSemantics)
#include "tst_QCNetworkHttpSemantics.moc"
