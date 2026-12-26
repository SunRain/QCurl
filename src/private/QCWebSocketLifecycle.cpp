#include "QCWebSocket_p.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

#include "QCCurlMultiManager.h"
#include "QCCurlOptionAdapter_p.h"
#include "QCTlsConfiguration_p.h"
#include "QCWebSocketCurlOptions_p.h"
#include "private/QCCurlRequiredOptionAdapter_p.h"

#include <QDebug>
#include <QPointer>

namespace QCurl {

namespace {

namespace CurlOptions = Internal::CurlOptions;
namespace WsCurl      = Internal::WebSocketCurlOptions;

bool configureBaseOptions(CURL *curl, QCWebSocketPrivate *d)
{
    const QByteArray url = d->url.toEncoded(QUrl::FullyEncoded);
    if (!WsCurl::apply(CurlOptions::setString(curl, CURLOPT_URL, url.constData()),
                       d,
                       QCURL_CURL_OPTION(CURLOPT_URL).name)
        || !WsCurl::apply(CurlOptions::setConnectOnlyWebSocket(curl),
                          d,
                          QCURL_CURL_OPTION(CURLOPT_CONNECT_ONLY).name)) {
        return false;
    }

    if (!WsCurl::apply(CurlOptions::setWebSocketNoAutoPong(curl),
                       d,
                       QCURL_CURL_OPTION(CURLOPT_WS_OPTIONS).name)) {
        return false;
    }

    return WsCurl::apply(CurlOptions::setConnectTimeout(curl, d->options.connectTimeout()),
                         d,
                         QCURL_CURL_OPTION(CURLOPT_CONNECTTIMEOUT_MS).name);
}

bool configureTlsOptions(CURL *curl, QCWebSocketPrivate *d)
{
    if (d->url.scheme() != QStringLiteral("wss")) {
        return true;
    }
    const auto config = d->options.sslConfig();
    const Internal::RequestEndpointTlsPolicy endpoint{config.verifyPeer(),
                                                      config.verifyHost(),
                                                      config.caCertPath()};
    // libcurl copies these string options into the easy handle during setup.
    Internal::QCTlsConfiguration tls;
    const auto result = tls.applyEndpoint(curl, endpoint, config);
    for (const auto &warning : result.warnings) {
        qWarning().noquote() << warning;
    }
    if (result.failure) {
        d->errorString = result.failure->message;
        return false;
    }
    return true;
}

bool configureOpen(CURL *curl, QCWebSocketPrivate *d)
{
    return configureBaseOptions(curl, d) && configureTlsOptions(curl, d);
}

bool isSslError(CURLcode code)
{
    return code == CURLE_SSL_CONNECT_ERROR || code == CURLE_PEER_FAILED_VERIFICATION
           || code == CURLE_SSL_CERTPROBLEM || code == CURLE_SSL_CIPHER
           || code == CURLE_SSL_PINNEDPUBKEYNOTMATCH;
}

Internal::SignalEmissionResult reportSslError(CURL *curl,
                                              CURLcode code,
                                              const QString &message,
                                              QCWebSocket *q)
{
    if (!isSslError(code)) {
        return Internal::SignalEmissionResult::Alive;
    }

    QStringList errors{message};
    long verifyResult         = 0;
    const CURLcode infoResult = Internal::CurlInfoAdapter::getSslVerifyResult(curl, &verifyResult);
    if (infoResult != CURLE_OK) {
        errors << QStringLiteral("Detailed SSL verification diagnostics are unavailable");
    } else if (verifyResult != 0) {
        errors << QStringLiteral("SSL verification result code: %1").arg(verifyResult);
    }
    return Internal::emitWebSocketSignal(q, [errors](QCWebSocket *socket) {
        Q_EMIT socket->sslErrorsDetailed(errors);
    });
}

void setFailureCloseCode(QCWebSocketPrivate *d, CURLcode code)
{
    d->lastCloseCode         = code == CURLE_COULDNT_CONNECT || code == CURLE_COULDNT_RESOLVE_HOST
                                   ? QCWebSocket::CloseCode::AbnormalClosure
                                   : QCWebSocket::CloseCode::ProtocolError;
    d->lastWireCloseCode     = static_cast<int>(d->lastCloseCode);
    d->hasRetriableCloseCode = true;
}

Internal::SignalEmissionResult handleOpenFailure(CURL *curl,
                                                 CURLcode code,
                                                 QCWebSocketPrivate *d,
                                                 QCWebSocket *q)
{
    const QString message = QString::fromUtf8(curl_easy_strerror(code));
    setFailureCloseCode(d, code);
    const auto generation = d->connectionGeneration;
    if (reportSslError(curl, code, message, q) == Internal::SignalEmissionResult::Destroyed) {
        return Internal::SignalEmissionResult::Destroyed;
    }
    return d->connectionGeneration == generation ? d->handleError(message)
                                                 : Internal::SignalEmissionResult::Alive;
}

Internal::SignalEmissionResult finishOpen(QCWebSocketPrivate *d, QCWebSocket *q)
{
    d->reconnectAttemptCount = 0;
    d->lastCloseCode         = QCWebSocket::CloseCode::AbnormalClosure;
    d->lastWireCloseCode     = static_cast<int>(d->lastCloseCode);
    d->hasRetriableCloseCode = false;

    const auto token = d->transferToken;
    if (d->setState(QCWebSocket::State::Connected) == Internal::SignalEmissionResult::Destroyed) {
        return Internal::SignalEmissionResult::Destroyed;
    }
    if (d->transferToken != token || !d->transportHandle()) {
        return Internal::SignalEmissionResult::Alive;
    }
    if (Internal::emitWebSocketSignal(q, [](QCWebSocket *socket) { Q_EMIT socket->connected(); })
        == Internal::SignalEmissionResult::Destroyed) {
        return Internal::SignalEmissionResult::Destroyed;
    }
    return d->transferToken == token && d->transportHandle()
               ? d->enableEventDrivenReceive()
               : Internal::SignalEmissionResult::Alive;
}

void performOpen(QCWebSocketPrivate *d, QCWebSocket *q)
{
    if (d->state != QCWebSocket::State::Connecting) {
        return;
    }

    QPointer<QCWebSocket> safeSocket(q);
    const auto generation                   = d->connectionGeneration;
    QCCurlMultiManager::TransferToken token = 0;
    QString addError;
    auto borrow = std::make_shared<QCCurlPersistentTransferBorrow>();
    const bool added
        = registerPersistentTransfer([d](CURL *curl, QString *) { return configureOpen(curl, d); },
                                     {borrow,
                                      [safeSocket,
                                       d](quintptr readyToken, CURLcode result, long httpStatus) {
                                          if (safeSocket) {
                                              d->onHandshakeFinished(readyToken, result, httpStatus);
                                          }
                                      },
                                      [safeSocket, d](quintptr revokedToken, CURL *) {
                                          if (safeSocket) {
                                              d->onTransportRevoked(revokedToken);
                                          }
                                      }},
                                     &token,
                                     &addError);
    if (!safeSocket || d->connectionGeneration != generation) {
        if (added) {
            removePersistentTransfer(token);
        }
        return;
    }
    if (!added) {
        const QString error = !d->errorString.isEmpty() ? d->errorString
                              : !addError.isEmpty()
                                  ? addError
                                  : QStringLiteral(
                                        "Failed to register the WebSocket multi handshake");
        if (d->handleError(error) == Internal::SignalEmissionResult::Alive
            && d->connectionGeneration == generation) {
            Q_UNUSED(d->cleanupConnection());
        }
        return;
    }

    d->transportBorrow = std::move(borrow);
    d->transferToken   = token;
}

} // namespace

Internal::SignalEmissionResult QCWebSocketPrivate::setState(QCWebSocket::State newState)
{
    if (state == newState) {
        return Internal::SignalEmissionResult::Alive;
    }

    const auto generation = connectionGeneration;
    const bool wasValid   = state == QCWebSocket::State::Connected;
    state                 = newState;
    const bool valid      = state == QCWebSocket::State::Connected;

    Q_Q(QCWebSocket);
    if (Internal::emitWebSocketSignal(q,
                                      [newState](QCWebSocket *socket) {
                                          Q_EMIT socket->stateChanged(newState);
                                      })
        == Internal::SignalEmissionResult::Destroyed) {
        return Internal::SignalEmissionResult::Destroyed;
    }
    if (connectionGeneration == generation && state == newState && wasValid != valid) {
        return Internal::emitWebSocketSignal(q, [valid](QCWebSocket *socket) {
            Q_EMIT socket->isValidChanged(valid);
        });
    }
    return Internal::SignalEmissionResult::Alive;
}

Internal::SignalEmissionResult QCWebSocketPrivate::handleError(const QString &error)
{
    errorString = error;
    Q_Q(QCWebSocket);
    return Internal::emitWebSocketSignal(q, [error](QCWebSocket *socket) {
        Q_EMIT socket->errorOccurred(error);
    });
}

void QCWebSocketPrivate::onHandshakeFinished(quintptr token, CURLcode result, long httpStatus)
{
    Q_UNUSED(httpStatus);
    if (token == 0 || transferToken != token || !transportHandle()) {
        return;
    }
    Q_Q(QCWebSocket);
    if (result != CURLE_OK) {
        if (handleOpenFailure(transportHandle(), result, this, q)
                == Internal::SignalEmissionResult::Destroyed
            || transferToken != token) {
            return;
        }
        Q_UNUSED(cleanupConnection());
        return;
    }

    finishOpen(this, q);
}

void QCWebSocketPrivate::onTransportRevoked(quintptr token)
{
    if (token == 0 || transferToken != token) {
        return;
    }
    transferToken = 0;
    cancelReconnect();
    Q_UNUSED(cleanupConnection());
}

CURL *QCWebSocketPrivate::transportHandle() const noexcept
{
    return transportBorrow ? transportBorrow->handle : nullptr;
}

Internal::SignalEmissionResult QCWebSocketPrivate::cleanupConnection()
{
    if (state == QCWebSocket::State::Closed) {
        return Internal::SignalEmissionResult::Alive;
    }
    ++connectionGeneration;
    const quintptr token = transferToken;
    transferToken        = 0;
    if (socketReadNotifier) {
        socketReadNotifier->setEnabled(false);
        QObject::disconnect(socketReadNotifier, nullptr, q_ptr, nullptr);
        socketReadNotifier->deleteLater();
        socketReadNotifier = nullptr;
    }
    if (socketWriteNotifier) {
        socketWriteNotifier->setEnabled(false);
        QObject::disconnect(socketWriteNotifier, nullptr, q_ptr, nullptr);
        socketWriteNotifier->deleteLater();
        socketWriteNotifier = nullptr;
    }
    if (receiveTimer) {
        receiveTimer->stop();
    }
    if (closeTimer) {
        closeTimer->stop();
    }

    eventDrivenMode = false;
    fragmentBuffer.clear();
    fragmentTypeFlags = 0;
    currentFrameBytes = 0;
    controlFrameBuffer.clear();
    controlFrameFlags = 0;
    sendQueue.clear();
    closeFrameSent    = false;
    peerCloseReceived = false;
    transportBorrow.reset();

    if (token != 0) {
        removePersistentTransfer(token);
    }

    return handleDisconnection();
}

void QCWebSocketPrivate::startOpen()
{
    const auto generation = ++connectionGeneration;
    errorString.clear();
    if (setState(QCWebSocket::State::Connecting) == Internal::SignalEmissionResult::Destroyed
        || connectionGeneration != generation) {
        return;
    }
    Q_Q(QCWebSocket);
    QTimer::singleShot(0, q, [q, this, generation]() {
        if (connectionGeneration == generation) {
            performOpen(this, q);
        }
    });
}

} // namespace QCurl

#endif // QCURL_WEBSOCKET_SUPPORT
