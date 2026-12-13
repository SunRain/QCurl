/**
 * @file
 * @brief 实现 QCWebSocket 的资源撤销。
 */

#include "QCWebSocket_p.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

#include <QSocketNotifier>
#include <QTimer>

namespace QCurl {

namespace {

void stopTimer(QTimer *&timer, QCWebSocket *owner)
{
    if (!timer) {
        return;
    }
    timer->stop();
    QObject::disconnect(timer, nullptr, owner, nullptr);
    timer = nullptr;
}

void disableNotifier(QSocketNotifier *&notifier, QCWebSocket *owner)
{
    if (!notifier) {
        return;
    }
    notifier->setEnabled(false);
    QObject::disconnect(notifier, nullptr, owner, nullptr);
    notifier = nullptr;
}

} // namespace

QCWebSocketPrivate::QCWebSocketPrivate(QCWebSocket *parent)
    : q_ptr(parent)
{}

QCWebSocketPrivate::~QCWebSocketPrivate()
{
    teardownForDestruction();
}

void QCWebSocketPrivate::teardownForDestruction()
{
    if (destructionTeardownComplete) {
        return;
    }
    destructionTeardownComplete = true;

    const quintptr token = transferToken;
    transferToken        = 0;
    transportBorrow.reset();

    disableNotifier(socketReadNotifier, q_ptr);
    disableNotifier(socketWriteNotifier, q_ptr);
    stopTimer(receiveTimer, q_ptr);
    stopTimer(reconnectTimer, q_ptr);
    stopTimer(closeTimer, q_ptr);

    eventDrivenMode = false;
    fragmentBuffer.clear();
    fragmentTypeFlags = 0;
    currentFrameBytes = 0;
    controlFrameBuffer.clear();
    controlFrameFlags = 0;
    sendQueue.clear();
    closeFrameSent        = false;
    peerCloseReceived     = false;
    hasRetriableCloseCode = false;
    state                 = QCWebSocket::State::Closed;

    if (token != 0) {
        removePersistentTransfer(token);
    }
}

} // namespace QCurl

#endif // QCURL_WEBSOCKET_SUPPORT
