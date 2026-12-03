#include "QCWebSocket_p.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

namespace QCurl {

void QCWebSocketPrivate::cancelReconnect()
{
    if (reconnectTimer) {
        reconnectTimer->stop();
    }
    reconnectAttemptCount = 0;
    hasRetriableCloseCode = false;
}

Internal::SignalEmissionResult QCWebSocketPrivate::handleDisconnection()
{
    const auto policy     = options.reconnectPolicy();
    const auto generation = connectionGeneration;
    Q_Q(QCWebSocket);
    if (!hasRetriableCloseCode || reconnectAttemptCount >= policy.maxRetries()
        || !policy.shouldRetry(lastCloseCode, reconnectAttemptCount + 1)) {
        cancelReconnect();
        if (setState(QCWebSocket::State::Closed) == Internal::SignalEmissionResult::Destroyed) {
            return Internal::SignalEmissionResult::Destroyed;
        }
        if (connectionGeneration != generation) {
            return Internal::SignalEmissionResult::Alive;
        }
        return Internal::emitWebSocketSignal(q, [](QCWebSocket *socket) {
            Q_EMIT socket->disconnected();
        });
    }

    const auto closeCode   = lastCloseCode;
    const int attemptCount = ++reconnectAttemptCount;
    const auto delay       = policy.delayForAttempt(attemptCount);
    if (setState(QCWebSocket::State::Unconnected) == Internal::SignalEmissionResult::Destroyed) {
        return Internal::SignalEmissionResult::Destroyed;
    }
    if (connectionGeneration != generation) {
        return Internal::SignalEmissionResult::Alive;
    }
    if (Internal::emitWebSocketSignal(q,
                                      [attemptCount, closeCode](QCWebSocket *socket) {
                                          Q_EMIT socket->reconnectAttempt(attemptCount, closeCode);
                                      })
        == Internal::SignalEmissionResult::Destroyed) {
        return Internal::SignalEmissionResult::Destroyed;
    }
    if (connectionGeneration != generation) {
        return Internal::SignalEmissionResult::Alive;
    }
    if (!reconnectTimer) {
        reconnectTimer = new QTimer(q);
        reconnectTimer->setSingleShot(true);
        QObject::connect(reconnectTimer, &QTimer::timeout, q, [this]() { attemptReconnect(); });
    }
    reconnectTimer->start(static_cast<int>(delay.count()));
    return Internal::SignalEmissionResult::Alive;
}

void QCWebSocketPrivate::attemptReconnect()
{
    if (state == QCWebSocket::State::Unconnected && reconnectAttemptCount > 0) {
        startOpen();
    }
}

} // namespace QCurl

#endif // QCURL_WEBSOCKET_SUPPORT
