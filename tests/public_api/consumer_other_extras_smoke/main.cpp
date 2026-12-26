#include <QCNetworkAccessManager.h>
#include <QCNetworkCachePolicy.h>
#include <QCNetworkDefaultLogger.h>
#include <QCNetworkDiagnosticQueryPolicy.h>
#include <QCNetworkDiagnostics.h>
#include <QCNetworkMemoryCache.h>
#include <QCNetworkMiddlewareExtras.h>
#include <QCNetworkReply.h>
#include <QCNetworkRequest.h>

#ifdef QCURL_WEBSOCKET_SUPPORT
#include <QCWebSocket.h>
#include <QCWebSocketCommandResult.h>
#include <QCWebSocketPool.h>
#endif

#include <QCoreApplication>
#include <QDebug>
#include <QEventLoop>
#include <QFuture>
#include <QFutureWatcher>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QMetaProperty>
#include <QSet>
#include <QString>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>

#include <chrono>
#include <type_traits>

int runOtherValueSemanticsProbe();

// 使用 OnlyCache 未命中产生本地终态，走完整的安装后 OtherExtras 日志链而不访问网络。
static bool diagnosticQueryPolicyContract(QCurl::QCNetworkDiagnosticQueryPolicy policy)
{
    QCurl::QCRedactingLoggingMiddleware logging;
    QCurl::QCObservabilityMiddleware observability;
    QCurl::QCNetworkMemoryCache cache;
    QCurl::QCNetworkAccessManager manager;
    QCurl::QCNetworkDefaultLogger *capture = nullptr;
    const auto logger = QCurl::QCNetworkLoggerHandle::createWithBorrow(&capture);
    capture->enableConsoleOutput(false);
    capture->setMinLogLevel(QCurl::NetworkLogLevel::Debug);
    manager.setLogger(logger);
    manager.setCache(&cache);
    manager.addMiddleware(&logging);
    manager.addMiddleware(&observability);

    const QUrl url(QStringLiteral("http://synthetic-user:synthetic-secret@example.invalid/"
                                  "route?page=2&encoded=%2B#fragment-marker"));
    QCurl::QCNetworkRequest request(url);
    request.setCachePolicy(QCurl::QCNetworkCachePolicy::OnlyCache);
    request.setDiagnosticQueryPolicy(policy);
    auto *reply = manager.get(request);
    request.setDiagnosticQueryPolicy(policy == QCurl::QCNetworkDiagnosticQueryPolicy::Full
                                         ? QCurl::QCNetworkDiagnosticQueryPolicy::Redacted
                                         : QCurl::QCNetworkDiagnosticQueryPolicy::Full);
    if (!reply->isFinished()) {
        QEventLoop loop;
        QObject::connect(reply, &QCurl::QCNetworkReply::finished, &loop, &QEventLoop::quit);
        QTimer::singleShot(2000, &loop, &QEventLoop::quit);
        loop.exec();
    }
    if (!reply->isFinished() || reply->error() == QCurl::NetworkError::NoError
        || reply->url() != url || reply->diagnosticQueryPolicy() != policy) {
        qWarning() << "diagnostic policy smoke: terminal/snapshot mismatch" << reply->isFinished()
                   << static_cast<int>(reply->error()) << (reply->url() == url)
                   << (reply->diagnosticQueryPolicy() == policy);
        return false;
    }

    const QString safeUrl = policy == QCurl::QCNetworkDiagnosticQueryPolicy::Full
                                ? QStringLiteral("http://example.invalid/route?page=2&encoded=%2B")
                                : QStringLiteral("http://example.invalid/route?[REDACTED]");
    QSet<QString> categories;
    for (const auto &entry : capture->entries()) {
        const QString message = entry.message();
        if (message.contains(QStringLiteral("synthetic-user"))
            || message.contains(QStringLiteral("synthetic-secret"))
            || message.contains(QStringLiteral("fragment-marker"))) {
            qWarning() << "diagnostic policy smoke: credential/fragment leak" << entry.category();
            return false;
        }
        categories.insert(entry.category());
        if (entry.category() == QStringLiteral("Observability")) {
            const auto object = QJsonDocument::fromJson(message.toUtf8()).object();
            if (object.value(QStringLiteral("url")).toString() != safeUrl) {
                qWarning() << "diagnostic policy smoke: observability URL mismatch";
                return false;
            }
        } else if (entry.category() == QStringLiteral("Request")
                   || entry.category() == QStringLiteral("Response")) {
            if (!message.contains(QStringLiteral("url=") + safeUrl)) {
                qWarning() << "diagnostic policy smoke: URL field mismatch" << entry.category();
                return false;
            }
            if (entry.category() == QStringLiteral("Response")
                && !message.endsWith(QStringLiteral("error=")
                                     + QString::number(static_cast<int>(reply->error())))) {
                qWarning() << "diagnostic policy smoke: response error field mismatch";
                return false;
            }
        }
    }
    const bool complete = categories.contains(QStringLiteral("Request"))
                          && categories.contains(QStringLiteral("Response"))
                          && categories.contains(QStringLiteral("Observability"));
    if (!complete) {
        qWarning() << "diagnostic policy smoke: missing log categories" << categories;
    }
    return complete;
}

static void serveRedirect(QTcpSocket *socket, QList<QByteArray> &targets)
{
    QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, &targets]() {
        if (!socket->peek(socket->bytesAvailable()).contains("\r\n\r\n")) {
            return;
        }
        const auto target = socket->readAll().split(' ').value(1);
        targets.append(target);
        const auto response = target == QByteArrayLiteral("/start?step=first")
                                  ? QByteArrayLiteral(
                                        "HTTP/1.1 302 Found\r\nLocation: /end?step=last#finish\r\n")
                                  : QByteArrayLiteral("HTTP/1.1 200 OK\r\n");
        socket->write(response
                      + QByteArrayLiteral("Content-Length: 0\r\nConnection: close\r\n\r\n"));
        socket->disconnectFromHost();
    });
}

// 只有实际走过两次回环请求，才能验证 Core 与 Other Extras 之间的最终地址传递。
static bool httpProbeRedirectContract()
{
    QList<QByteArray> targets;
    QTcpServer server;
    if (!server.listen(QHostAddress::LocalHost, 0)) {
        qWarning() << "HTTP 探测回环监听失败" << server.errorString();
        return false;
    }
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&server, &targets]() {
        while (auto *socket = server.nextPendingConnection()) {
            serveRedirect(socket, targets);
        }
    });

    const QString base = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    QUrl start(base + QStringLiteral("/start?step=first#begin"));
    start.setUserName(QStringLiteral("probe-user"));
    QEventLoop loop;
    QFutureWatcher<QCurl::DiagResult> watcher;
    QObject::connect(&watcher,
                     &QFutureWatcher<QCurl::DiagResult>::finished,
                     &loop,
                     &QEventLoop::quit);
    watcher.setFuture(QCurl::QCNetworkDiagnostics::probeHTTP(start, {}));
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);
    if (!watcher.isFinished()) {
        loop.exec();
    }
    if (!watcher.isFinished() || watcher.future().resultCount() != 1) {
        watcher.cancel();
        return false;
    }
    const auto result  = watcher.result();
    const auto details = result.details();
    return result.success() && details.value(QStringLiteral("statusCode")).toInt() == 200
           && targets == QList<QByteArray>{"/start?step=first", "/end?step=last"}
           && details.value(QStringLiteral("url")).toString() == base + QStringLiteral("/start")
           && details.value(QStringLiteral("finalURL")).toString() == base + QStringLiteral("/end");
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCurl::QCNetworkRequest defaultRequest;
    QCurl::QCNetworkRedirectConfig defaultRedirectConfig;
    if (defaultRequest.followLocation() || defaultRedirectConfig.followLocation()
        || static_cast<int>(QCurl::NetworkError::RedirectNotFollowed) != 206
        || QCurl::errorString(QCurl::NetworkError::RedirectNotFollowed)
               != QStringLiteral("Download job did not follow the HTTP redirect")) {
        return 14;
    }
    if (const int result = runOtherValueSemanticsProbe(); result != 0) {
        return result;
    }

    if (!diagnosticQueryPolicyContract(QCurl::QCNetworkDiagnosticQueryPolicy::Redacted)
        || !diagnosticQueryPolicyContract(QCurl::QCNetworkDiagnosticQueryPolicy::Full)) {
        return 11;
    }
    if (!httpProbeRedirectContract()) {
        qWarning() << "HTTP 探测的重定向或地址脱敏不符合预期";
        return 13;
    }

    QCurl::DiagResult result;
    result.setSuccess(true);
    result.setSummary(QStringLiteral("other-extras"));
    result.setDetail(QStringLiteral("scope"), QStringLiteral("diagnostics"));
    result.setDurationMs(1);
    result.setTimestamp(QDateTime::currentDateTimeUtc());

    const auto printable = result.toString();
    if (!printable.contains(QStringLiteral("other-extras"))
        || !result.details().contains(QStringLiteral("scope"))) {
        return 1;
    }

    QString optionError;
    QCurl::QCNetworkDiagnosticsOptions diagnosticsOptions;
    if (!diagnosticsOptions.setTimeout(std::chrono::milliseconds{2500}, &optionError)
        || !diagnosticsOptions.setPort(443, &optionError)
        || !diagnosticsOptions.setPingCount(2, &optionError)
        || !diagnosticsOptions.setTracerouteMaxHops(8, &optionError)
        || diagnosticsOptions.timeout() != std::chrono::milliseconds{2500}
        || diagnosticsOptions.port() != 443 || diagnosticsOptions.pingCount() != 2
        || diagnosticsOptions.tracerouteMaxHops() != 8) {
        return 2;
    }
    if (diagnosticsOptions.setTimeout(std::chrono::milliseconds{60001}, &optionError)
        || diagnosticsOptions.setPingCount(101, &optionError)
        || diagnosticsOptions.setTracerouteMaxHops(256, &optionError)) {
        return 7;
    }

    static_assert(
        std::is_same_v<decltype(QCurl::QCNetworkDiagnostics::resolveDNS(QStringLiteral("localhost"),
                                                                        diagnosticsOptions)),
                       QFuture<QCurl::DiagResult>>);

    QCurl::QCRedactingLoggingMiddleware redactingLog;
    QCurl::QCObservabilityMiddleware observability;
    if (redactingLog.name() != QStringLiteral("QCRedactingLoggingMiddleware")
        || observability.name() != QStringLiteral("QCObservabilityMiddleware")) {
        return 3;
    }

#ifdef QCURL_WEBSOCKET_SUPPORT
    QCurl::QCWebSocketOptions socketOptions;
    if (!socketOptions.setConnectTimeout(std::chrono::seconds{3}, &optionError)
        || !socketOptions.setMaxFrameBytes(1024 * 1024, &optionError)
        || !socketOptions.setMaxMessageBytes(2 * 1024 * 1024, &optionError)
        || !socketOptions.setMaxPendingSendBytes(512 * 1024, &optionError)
        || !socketOptions.setMaxReceiveBufferBytes(2 * 1024 * 1024, &optionError)
        || !socketOptions.setCloseHandshakeTimeout(std::chrono::seconds{2}, &optionError)) {
        return 4;
    }
    socketOptions.setAutoPongEnabled(false);
    QCurl::QCWebSocket socket(QUrl(QStringLiteral("wss://example.invalid")), socketOptions);
    static_assert(std::is_same_v<decltype(socket.open()), QCurl::QCWebSocketCommandResult>);
    static_assert(std::is_same_v<decltype(socket.close()), QCurl::QCWebSocketCommandResult>);
    static_assert(
        std::is_same_v<decltype(socket.sendTextMessage(QString{})), QCurl::QCWebSocketCommandResult>);
    static_assert(std::is_same_v<decltype(socket.sendBinaryMessage(QByteArray{})),
                                 QCurl::QCWebSocketCommandResult>);
    static_assert(std::is_same_v<decltype(socket.ping()), QCurl::QCWebSocketCommandResult>);
    static_assert(std::is_same_v<decltype(socket.pong()), QCurl::QCWebSocketCommandResult>);
    if (socket.options().connectTimeout() != std::chrono::seconds{3}
        || socket.options().maxFrameBytes() != 1024 * 1024
        || socket.options().maxMessageBytes() != 2 * 1024 * 1024
        || socket.options().maxPendingSendBytes() != 512 * 1024
        || socket.options().maxReceiveBufferBytes() != 2 * 1024 * 1024
        || socket.options().closeHandshakeTimeout() != std::chrono::seconds{2}
        || socket.options().autoPongEnabled()
        || socket.state() != QCurl::QCWebSocket::State::Unconnected) {
        return 5;
    }
    const QMetaObject *socketMeta = socket.metaObject();
    const int closeSignalIndex    = socketMeta->indexOfSignal(
        QMetaObject::normalizedSignature("closeReceived(int,QString)").constData());
    if (closeSignalIndex < 0) {
        return 8;
    }
    const int isValidPropertyIndex = socketMeta->indexOfProperty("isValid");
    if (isValidPropertyIndex < 0) {
        return 9;
    }
    const QMetaProperty isValidProperty = socketMeta->property(isValidPropertyIndex);
    if (!isValidProperty.hasNotifySignal() || !isValidProperty.isFinal()
        || isValidProperty.notifySignal().methodSignature()
               != QByteArrayLiteral("isValidChanged(bool)")) {
        return 9;
    }
    const QMetaProperty stateProperty = socketMeta->property(socketMeta->indexOfProperty("state"));
    const QMetaProperty urlProperty   = socketMeta->property(socketMeta->indexOfProperty("url"));
    if (!stateProperty.isValid() || !stateProperty.isFinal() || !urlProperty.isValid()
        || !urlProperty.isFinal() || !urlProperty.isConstant()) {
        return 12;
    }

    QCurl::QCWebSocketPoolConfig poolConfig;
    poolConfig.setMaxPoolSize(4);
    poolConfig.setMaxIdleTime(45);

    QCurl::QCWebSocketPool pool(poolConfig);
    static_assert(
        std::is_same_v<decltype(pool.acquire(QUrl{})), QFuture<QCurl::QCWebSocketAcquireResult>>);
    static_assert(
        std::is_same_v<decltype(pool.preWarm(QUrl{}, 1)), QFuture<QCurl::QCWebSocketPreWarmResult>>);
    static_assert(std::is_same_v<decltype(pool.release(QCurl::QCWebSocketPool::LeaseId{})),
                                 QCurl::QCWebSocketPool::LeaseResult>);
    QCurl::QCWebSocket *resolvedSocket = nullptr;
    static_assert(std::is_same_v<decltype(pool.resolveLease(QCurl::QCWebSocketPool::LeaseId{},
                                                            &resolvedSocket)),
                                 QCurl::QCWebSocketPool::LeaseResult>);
    static_assert(std::is_same_v<decltype(pool.clearPool()), bool>);
    static_assert(std::is_same_v<decltype(pool.setConfig(poolConfig)), bool>);
    const auto wrongThreadAcquire = QCurl::QCWebSocketAcquireResult::failure(
        QCurl::QCWebSocketAcquireResult::Status::WrongThread,
        QStringLiteral("owner thread required"));
    QString poolError = QStringLiteral("stale error");
    if (!pool.setConfig(poolConfig, &poolError) || !poolError.isEmpty()
        || !pool.clearPool({}, &poolError) || !poolError.isEmpty()
        || pool.release(0) != QCurl::QCWebSocketPool::LeaseResult::UnknownLease
        || pool.resolveLease(0, &resolvedSocket) != QCurl::QCWebSocketPool::LeaseResult::UnknownLease
        || resolvedSocket != nullptr) {
        return 10;
    }
    const QCurl::QCWebSocketPoolConfig savedPoolConfig = pool.config();
    const QCurl::QCWebSocketPoolStats poolStats        = pool.statistics();
    if (savedPoolConfig.maxPoolSize() != 4 || savedPoolConfig.maxIdleTime() != 45
        || poolStats.totalConnections() != 0 || poolStats.hitRate() != 0.0
        || wrongThreadAcquire.status() != QCurl::QCWebSocketAcquireResult::Status::WrongThread
        || wrongThreadAcquire.leaseId() != 0) {
        return 6;
    }
#endif

    return 0;
}
