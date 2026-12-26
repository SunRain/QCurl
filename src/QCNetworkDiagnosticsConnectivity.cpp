/**
 * @file QCNetworkDiagnosticsConnectivity.cpp
 * @brief 异步 TCP、TLS、HTTP 与综合诊断实现。
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkCancelToken.h"
#include "QCNetworkDiagnostics.h"
#include "QCNetworkDiagnosticsHttp_p.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "private/QCNetworkDiagnosticKeys_p.h"
#include "private/QCNetworkDiagnosticsOperation_p.h"

#include <QAbstractEventDispatcher>
#include <QFutureWatcher>
#include <QPointer>
#include <QSharedPointer>
#include <QSslCertificate>
#include <QSslSocket>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>

#include <limits>
#include <utility>

namespace QCurl {

namespace {

using Internal::DiagnosticsOperation;
using Internal::redactDiagnosticUrl;

constexpr int kDefaultHttpPort  = 80;
constexpr int kDefaultHttpsPort = 443;

bool canDispatch()
{
    return QAbstractEventDispatcher::instance(QThread::currentThread()) != nullptr;
}

QString sslProtocolName(const QSslSocket *socket)
{
    // 诊断需要识别旧会话协议，但不因此放宽默认握手的安全策略。
    QT_WARNING_PUSH
    QT_WARNING_DISABLE_DEPRECATED
    switch (socket->sessionProtocol()) {
        case QSsl::TlsV1_0:
            return QStringLiteral("TLSv1.0");
        case QSsl::TlsV1_1:
            return QStringLiteral("TLSv1.1");
        case QSsl::TlsV1_2:
            return QStringLiteral("TLSv1.2");
        case QSsl::TlsV1_3:
            return QStringLiteral("TLSv1.3");
        case QSsl::DtlsV1_0:
            return QStringLiteral("DTLSv1.0");
        case QSsl::DtlsV1_2:
            return QStringLiteral("DTLSv1.2");
        case QSsl::AnyProtocol:
        case QSsl::SecureProtocols:
        case QSsl::TlsV1_0OrLater:
        case QSsl::TlsV1_1OrLater:
        case QSsl::TlsV1_2OrLater:
        case QSsl::TlsV1_3OrLater:
        case QSsl::DtlsV1_0OrLater:
        case QSsl::DtlsV1_2OrLater:
        case QSsl::UnknownProtocol:
            break;
    }
    QT_WARNING_POP
    return QStringLiteral("Unknown");
}

DiagResult sslHandshakeResult(QSslSocket *socket, const QString &host, int port)
{
    const QSslCertificate certificate = socket->peerCertificate();
    DiagResult result;
    result.setSuccess(true);
    result.setSummary(QStringLiteral("SSL certificate is valid: %1").arg(host));
    result.setDetail(QCurl::Internal::diagnostickeys::host(), host);
    result.setDetail(QStringLiteral("port"), port);
    result.setDetail(QStringLiteral("issuer"), certificate.issuerDisplayName());
    result.setDetail(QStringLiteral("subject"), certificate.subjectDisplayName());
    result.setDetail(QStringLiteral("notBefore"), certificate.effectiveDate());
    result.setDetail(QStringLiteral("notAfter"), certificate.expiryDate());
    result.setDetail(QStringLiteral("daysValid"),
                     QDateTime::currentDateTime().daysTo(certificate.expiryDate()));
    result.setDetail(QStringLiteral("tlsVersion"), sslProtocolName(socket));
    result.setDetail(QStringLiteral("verified"), socket->sslHandshakeErrors().isEmpty());
    return result;
}

DiagResult httpProbeResult(QCNetworkReply *reply, const QString &redactedUrl, qint64 elapsedMs)
{
    DiagResult result;
    result.setDetail(QStringLiteral("url"), redactedUrl);
    result.setDetail(QStringLiteral("totalTime"), elapsedMs);
    const auto finalUrl = reply->property(Internal::kHttpProbeFinalUrl).toString();
    if (!finalUrl.isEmpty()) {
        result.setDetail(QStringLiteral("finalURL"), finalUrl);
    }
    result.setDetail(QStringLiteral("networkError"), static_cast<int>(reply->error()));
    if (reply->httpStatusCode() > 0) {
        result.setDetail(QStringLiteral("statusCode"), reply->httpStatusCode());
    }
    result.setSuccess(reply->error() == NetworkError::NoError);
    result.setSummary(result.success() ? QStringLiteral("HTTP probe succeeded: %1").arg(redactedUrl)
                                       : QStringLiteral("HTTP probe failed: %1").arg(redactedUrl));
    if (!result.success()) {
        result.setErrorString(reply->errorString());
        result.setDetail(QCurl::Internal::diagnostickeys::errorString(), result.errorString());
    }
    return result;
}

class DiagnosisSequence final : public QObject
{
    Q_OBJECT

public:
    DiagnosisSequence(DiagnosticsOperation *state, QUrl url, QCNetworkDiagnosticsOptions options)
        : QObject(state)
        , m_state(state)
        , m_url(std::move(url))
        , m_options(std::move(options))
        , m_cancelToken(new QCNetworkCancelToken(this))
    {
        m_result.setTimestamp(QDateTime::currentDateTime());
    }

    void start()
    {
        watch(QCNetworkDiagnostics::resolveDNS(m_url.host(), m_options, m_cancelToken),
              [this](const DiagResult &dns) {
                  m_result.setDetail(QStringLiteral("dns"), Internal::diagResultToVariantMap(dns));
                  if (!dns.success()) {
                      fail(QStringLiteral("dns"),
                           QStringLiteral("Diagnosis failed: DNS resolution failed"),
                           dns);
                      return;
                  }
                  startConnection();
              });
    }

    void cancelSteps() { Q_UNUSED(m_cancelToken->cancel()); }

private:
    Q_DISABLE_COPY_MOVE(DiagnosisSequence)

    template<typename Callback>
    void watch(QFuture<DiagResult> future, Callback callback)
    {
        auto *watcher = new QFutureWatcher<DiagResult>(this);
        QObject::connect(watcher,
                         &QFutureWatcher<DiagResult>::finished,
                         this,
                         [this, watcher, callback = std::move(callback)]() mutable {
                             watcher->deleteLater();
                             if (m_state->isFinished() || watcher->future().resultCount() == 0) {
                                 return;
                             }
                             callback(watcher->future().result());
                         });
        watcher->setFuture(future);
    }

    void startConnection()
    {
        watch(QCNetworkDiagnostics::testConnection(m_url.host(), m_options, m_cancelToken),
              [this](const DiagResult &connection) {
                  m_result.setDetail(QStringLiteral("connection"),
                                     Internal::diagResultToVariantMap(connection));
                  if (!connection.success()) {
                      fail(QStringLiteral("connection"),
                           QStringLiteral("Diagnosis failed: connection test failed"),
                           connection);
                      return;
                  }
                  if (m_url.scheme() == QStringLiteral("https")) {
                      startSsl();
                  } else {
                      startHttp();
                  }
              });
    }

    void startSsl()
    {
        watch(QCNetworkDiagnostics::checkSSL(m_url.host(), m_options, m_cancelToken),
              [this](const DiagResult &ssl) {
                  m_result.setDetail(QStringLiteral("ssl"), Internal::diagResultToVariantMap(ssl));
                  m_hasSslWarning = !ssl.success();
                  startHttp();
              });
    }

    void startHttp()
    {
        watch(QCNetworkDiagnostics::probeHTTP(m_url, m_options, m_cancelToken),
              [this](const DiagResult &http) {
                  m_result.setDetail(QStringLiteral("http"), Internal::diagResultToVariantMap(http));
                  if (!http.success()) {
                      fail(QStringLiteral("http"),
                           QStringLiteral("Diagnosis failed: HTTP probe failed"),
                           http);
                      return;
                  }

                  m_result.setSuccess(true);
                  const QString displayUrl = redactDiagnosticUrl(m_url);
                  m_result.setSummary(
                      m_hasSslWarning
                          ? QStringLiteral("Network diagnosis completed (SSL warning): %1")
                                .arg(displayUrl)
                          : QStringLiteral("Network diagnosis completed: %1").arg(displayUrl));
                  m_result.setDetail(QStringLiteral("overallHealth"),
                                     m_hasSslWarning ? QStringLiteral("warning")
                                                     : QStringLiteral("excellent"));
                  m_state->finish(std::move(m_result));
              });
    }

    void fail(const QString &step, const QString &summary, const DiagResult &stepResult)
    {
        m_result.setSuccess(false);
        m_result.setSummary(summary);
        m_result.setErrorString(stepResult.errorString());
        m_result.setDetail(QStringLiteral("failedStep"), step);
        m_result.setDetail(QStringLiteral("overallHealth"), QStringLiteral("error"));
        m_state->finish(std::move(m_result));
    }

    DiagnosticsOperation *m_state;
    QUrl m_url;
    QCNetworkDiagnosticsOptions m_options;
    QCNetworkCancelToken *m_cancelToken;
    DiagResult m_result;
    bool m_hasSslWarning = false;
};

} // namespace

QFuture<DiagResult> QCNetworkDiagnostics::testConnection(const QString &host,
                                                         const QCNetworkDiagnosticsOptions &options,
                                                         QCNetworkCancelToken *cancelToken)
{
    const QString target = QStringLiteral("%1:%2").arg(host).arg(options.port());
    if (!canDispatch()) {
        return Internal::dispatchFailure(QStringLiteral("Connection test"), target);
    }

    auto *state = new DiagnosticsOperation(QStringLiteral("Connection test"),
                                           target,
                                           Internal::diagnosticsTimeoutMs(options),
                                           cancelToken);
    const QFuture<DiagResult> future = state->future();
    auto *socket                     = new QTcpSocket(state);
    state->setCancelHandler([socket]() { socket->abort(); });

    QObject::connect(socket, &QTcpSocket::connected, state, [state, socket, host, options]() {
        if (state->isFinished()) {
            return;
        }
        DiagResult result;
        result.setSuccess(true);
        result.setSummary(
            QStringLiteral("Connection succeeded: %1:%2").arg(host).arg(options.port()));
        result.setDetail(QCurl::Internal::diagnostickeys::host(), host);
        result.setDetail(QStringLiteral("port"), options.port());
        result.setDetail(QStringLiteral("connected"), true);
        result.setDetail(QStringLiteral("connectDuration"), state->elapsedMs());
        result.setDetail(QCurl::Internal::diagnostickeys::resolvedIp(),
                         socket->peerAddress().toString());
        socket->disconnectFromHost();
        state->finish(std::move(result));
    });
    QObject::connect(socket,
                     &QTcpSocket::errorOccurred,
                     state,
                     [state, socket, host, options](QAbstractSocket::SocketError) {
                         if (state->isFinished()) {
                             return;
                         }
                         DiagResult result;
                         result.setSuccess(false);
                         result.setSummary(QStringLiteral("Connection failed: %1:%2")
                                               .arg(host)
                                               .arg(options.port()));
                         result.setErrorString(socket->errorString());
                         result.setDetail(QCurl::Internal::diagnostickeys::host(), host);
                         result.setDetail(QStringLiteral("port"), options.port());
                         result.setDetail(QStringLiteral("connected"), false);
                         state->finish(std::move(result));
                     });
    socket->connectToHost(host, static_cast<quint16>(options.port()));
    return future;
}

QFuture<DiagResult> QCNetworkDiagnostics::checkSSL(const QString &host,
                                                   const QCNetworkDiagnosticsOptions &options,
                                                   QCNetworkCancelToken *cancelToken)
{
    const QString target = QStringLiteral("%1:%2").arg(host).arg(options.port());
    if (!canDispatch()) {
        return Internal::dispatchFailure(QStringLiteral("SSL handshake"), target);
    }

    auto *state = new DiagnosticsOperation(QStringLiteral("SSL handshake"),
                                           target,
                                           Internal::diagnosticsTimeoutMs(options),
                                           cancelToken);
    const QFuture<DiagResult> future = state->future();
    auto *socket                     = new QSslSocket(state);
    auto sslErrors                   = QSharedPointer<QStringList>::create();
    state->setCancelHandler([socket]() { socket->abort(); });

    QObject::connect(socket,
                     &QSslSocket::sslErrors,
                     state,
                     [sslErrors](const QList<QSslError> &errors) {
                         sslErrors->clear();
                         for (const QSslError &error : errors) {
                             sslErrors->append(error.errorString());
                         }
                     });
    const auto onSocketError = [state, socket, sslErrors, host](QAbstractSocket::SocketError) {
        if (state->isFinished()) {
            return;
        }
        DiagResult result;
        result.setSuccess(false);
        result.setSummary(QStringLiteral("SSL handshake failed: %1").arg(host));
        result.setErrorString(socket->errorString());
        if (!sslErrors->isEmpty()) {
            result.setDetail(QStringLiteral("sslErrors"), *sslErrors);
        }
        state->finish(std::move(result));
    };
    const auto errorConnection = QObject::connect(socket,
                                                  &QSslSocket::errorOccurred,
                                                  state,
                                                  onSocketError);
    QObject::connect(socket,
                     &QSslSocket::encrypted,
                     state,
                     [state, socket, host, options, errorConnection]() {
                         if (state->isFinished()) {
                             return;
                         }
                         auto result = sslHandshakeResult(socket, host, options.port());
                         // 关闭连接可能同步发出错误，但握手结果已经确定。
                         QObject::disconnect(errorConnection);
                         socket->disconnectFromHost();
                         state->finish(std::move(result));
                     });
    socket->connectToHostEncrypted(host, static_cast<quint16>(options.port()));
    return future;
}

QFuture<DiagResult> QCNetworkDiagnostics::probeHTTP(const QUrl &url,
                                                    const QCNetworkDiagnosticsOptions &options,
                                                    QCNetworkCancelToken *cancelToken)
{
    const QString redactedUrl = redactDiagnosticUrl(url);
    if (!canDispatch()) {
        return Internal::dispatchFailure(QStringLiteral("HTTP probe"), redactedUrl);
    }

    auto *state = new DiagnosticsOperation(QStringLiteral("HTTP probe"),
                                           redactedUrl,
                                           Internal::diagnosticsTimeoutMs(options),
                                           cancelToken);
    const QFuture<DiagResult> future = state->future();
    auto *manager                    = new QCNetworkAccessManager(state);
    QCNetworkRequest request(url);
    request.setFollowLocation(true);
    request.setTimeout(options.timeout());
    request.setConnectTimeout(options.timeout());

    QPointer<QCNetworkReply> reply = manager->get(request);
    if (reply && !reply->isFinished()) {
        reply->setProperty(Internal::kHttpProbeFinalUrl, QString{});
    }
    if (!reply) {
        state->fail(QStringLiteral("HTTP probe failed: %1").arg(redactedUrl),
                    QStringLiteral("Failed to create QCurl reply"));
        return future;
    }

    state->setCancelHandler([reply]() {
        if (reply) {
            reply->cancel();
        }
    });
    const auto collectResult = [state, reply, redactedUrl]() {
        if (state->isFinished() || !reply) {
            return;
        }
        auto result = httpProbeResult(reply.data(), redactedUrl, state->elapsedMs());
        state->finish(std::move(result));
    };
    QObject::connect(reply, &QCNetworkReply::finished, state, collectResult);
    if (reply->isFinished()) {
        QTimer::singleShot(0, state, collectResult);
    }
    return future;
}

QFuture<DiagResult> QCNetworkDiagnostics::diagnose(const QUrl &url,
                                                   const QCNetworkDiagnosticsOptions &options,
                                                   QCNetworkCancelToken *cancelToken)
{
    const QString redactedUrl = redactDiagnosticUrl(url);
    if (!canDispatch()) {
        return Internal::dispatchFailure(QStringLiteral("Network diagnosis"), redactedUrl);
    }

    QCNetworkDiagnosticsOptions stepOptions = options;
    const bool https                        = url.scheme() == QStringLiteral("https");
    QString optionError;
    if (!stepOptions.setPort(url.port(https ? kDefaultHttpsPort : kDefaultHttpPort), &optionError)) {
        DiagResult result;
        result.setSuccess(false);
        result.setSummary(QStringLiteral("Diagnosis failed: invalid URL port"));
        result.setErrorString(optionError);
        result.setDetail(QStringLiteral("overallHealth"), QStringLiteral("error"));
        return Internal::finishedDiagnosticsFuture(std::move(result));
    }

    const qint64 totalTimeout = static_cast<qint64>(Internal::diagnosticsTimeoutMs(options))
                                * (https ? 4 : 3);
    const int boundedTimeout  = static_cast<int>(
        std::min<qint64>(totalTimeout, std::numeric_limits<int>::max()));
    auto *state                      = new DiagnosticsOperation(QStringLiteral("Network diagnosis"),
                                                                redactedUrl,
                                                                boundedTimeout,
                                                                cancelToken);
    const QFuture<DiagResult> future = state->future();
    auto *sequence                   = new DiagnosisSequence(state, url, stepOptions);
    state->setCancelHandler([sequence]() { sequence->cancelSteps(); });
    sequence->start();
    return future;
}

} // namespace QCurl

#include "QCNetworkDiagnosticsConnectivity.moc"
