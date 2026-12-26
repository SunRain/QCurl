#include "QCWebSocket.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

#include "QCWebSocket_p.h"
#include "private/QCWebSocketCloseCode_p.h"

#include <QDebug>
#include <QThread>
#include <QTimer>

namespace QCurl {

namespace {

namespace WsClose = Internal::WebSocketCloseCode;

bool isConfigurationLockedState(QCWebSocket::State state)
{
    return state == QCWebSocket::State::Connecting || state == QCWebSocket::State::Connected
           || state == QCWebSocket::State::Closing;
}

bool failOption(QString *error, const QString &message)
{
    if (error) {
        *error = message;
    }
    return false;
}

QCWebSocketCommandResult rejectWrongThread(const QCWebSocket *socket)
{
    if (QThread::currentThread() == socket->thread()) {
        return QCWebSocketCommandResult::accepted();
    }
    return QCWebSocketCommandResult::rejected(
        QCWebSocketCommandResult::Status::WrongThread,
        QStringLiteral("WebSocket commands require the socket's owner thread"));
}

} // namespace

QCWebSocket::QCWebSocket(const QUrl &url, const QCWebSocketOptions &options, QObject *parent)
    : QObject(parent)
    , d_ptr(new QCWebSocketPrivate(this))
{
    Q_D(QCWebSocket);
    d->url     = url;
    d->options = options;

    // 提前准备定时器，避免进入 Closing 后因 ChildAdded 同步中止连接。
    d->closeTimer = new QTimer(this);
    d->closeTimer->setSingleShot(true);
    connect(d->closeTimer, &QTimer::timeout, this, [d]() {
        static_cast<void>(d->cleanupConnection());
    });
}

QCWebSocket::~QCWebSocket()
{
    Q_D(QCWebSocket);
    d->teardownForDestruction();
}

QCWebSocketCommandResult QCWebSocket::open()
{
    const auto threadResult = rejectWrongThread(this);
    if (!threadResult.isAccepted()) {
        return threadResult;
    }
    Q_D(QCWebSocket);
    if (isConfigurationLockedState(d->state)) {
        return QCWebSocketCommandResult::rejected(
            QCWebSocketCommandResult::Status::InvalidState,
            QStringLiteral("The current WebSocket state does not accept the open command"));
    }

    d->cancelReconnect();
    d->startOpen();
    return QCWebSocketCommandResult::accepted();
}

QCWebSocketCommandResult QCWebSocket::close()
{
    return close(CloseCode::Normal);
}

QCWebSocketCommandResult QCWebSocket::close(CloseCode closeCode)
{
    return close(closeCode, QString());
}

QCWebSocketCommandResult QCWebSocket::close(CloseCode closeCode, const QString &reason)
{
    const auto threadResult = rejectWrongThread(this);
    if (!threadResult.isAccepted()) {
        return threadResult;
    }
    Q_D(QCWebSocket);
    if (d->state != State::Connected) {
        return QCWebSocketCommandResult::rejected(
            QCWebSocketCommandResult::Status::InvalidState,
            QStringLiteral("The current WebSocket state does not accept the close command"));
    }

    const int wireCode = WsClose::toWire(closeCode);
    if (!WsClose::isValidWire(wireCode)) {
        return QCWebSocketCommandResult::rejected(
            QCWebSocketCommandResult::Status::InvalidArgument,
            QStringLiteral("Cannot send an invalid WebSocket close code: %1").arg(wireCode));
    }

    return d->queueCloseFrame(closeCode, reason.toUtf8());
}

void QCWebSocket::abort()
{
    if (QThread::currentThread() != thread()) {
        return;
    }
    Q_D(QCWebSocket);
    d->cancelReconnect();
    Q_UNUSED(d->cleanupConnection());
}

QCWebSocketCommandResult QCWebSocket::sendTextMessage(const QString &message)
{
    const auto threadResult = rejectWrongThread(this);
    if (!threadResult.isAccepted()) {
        return threadResult;
    }
    Q_D(QCWebSocket);
    return d->sendFrame(message.toUtf8(), CURLWS_TEXT);
}

QCWebSocketCommandResult QCWebSocket::sendBinaryMessage(const QByteArray &data)
{
    const auto threadResult = rejectWrongThread(this);
    if (!threadResult.isAccepted()) {
        return threadResult;
    }
    Q_D(QCWebSocket);
    return d->sendFrame(data, CURLWS_BINARY);
}

QCWebSocketCommandResult QCWebSocket::ping()
{
    return ping(QByteArray());
}

QCWebSocketCommandResult QCWebSocket::ping(const QByteArray &payload)
{
    const auto threadResult = rejectWrongThread(this);
    if (!threadResult.isAccepted()) {
        return threadResult;
    }
    Q_D(QCWebSocket);
    if (d->state != State::Connected) {
        return QCWebSocketCommandResult::rejected(
            QCWebSocketCommandResult::Status::InvalidState,
            QStringLiteral("The current WebSocket state does not accept the ping command"));
    }

    if (payload.size() > WsClose::kControlFrameMaxPayloadBytes) {
        return QCWebSocketCommandResult::rejected(QCWebSocketCommandResult::Status::InvalidArgument,
                                                  QStringLiteral(
                                                      "WebSocket ping payload exceeds 125 bytes"));
    }
    return d->sendFrame(payload, CURLWS_PING);
}

QCWebSocketCommandResult QCWebSocket::pong()
{
    return pong(QByteArray());
}

QCWebSocketCommandResult QCWebSocket::pong(const QByteArray &payload)
{
    const auto threadResult = rejectWrongThread(this);
    if (!threadResult.isAccepted()) {
        return threadResult;
    }
    Q_D(QCWebSocket);
    if (d->state != State::Connected) {
        return QCWebSocketCommandResult::rejected(
            QCWebSocketCommandResult::Status::InvalidState,
            QStringLiteral("The current WebSocket state does not accept the pong command"));
    }

    if (payload.size() > WsClose::kControlFrameMaxPayloadBytes) {
        return QCWebSocketCommandResult::rejected(QCWebSocketCommandResult::Status::InvalidArgument,
                                                  QStringLiteral(
                                                      "WebSocket pong payload exceeds 125 bytes"));
    }
    return d->sendFrame(payload, CURLWS_PONG);
}

QCWebSocketOptions QCWebSocket::options() const
{
    Q_D(const QCWebSocket);
    return d->options;
}

bool QCWebSocket::setOptions(const QCWebSocketOptions &options, QString *error)
{
    const auto threadResult = rejectWrongThread(this);
    if (!threadResult.isAccepted()) {
        return failOption(error, threadResult.error());
    }
    Q_D(QCWebSocket);
    if (isConfigurationLockedState(d->state)) {
        return failOption(error,
                          QStringLiteral(
                              "Cannot change WebSocket options while a connection is active"));
    }

    d->options = options;
    if (error) {
        error->clear();
    }
    return true;
}

QCWebSocket::State QCWebSocket::state() const
{
    Q_D(const QCWebSocket);
    return d->state;
}

QUrl QCWebSocket::url() const
{
    Q_D(const QCWebSocket);
    return d->url;
}

QString QCWebSocket::errorString() const
{
    Q_D(const QCWebSocket);
    return d->errorString;
}

bool QCWebSocket::isValid() const
{
    Q_D(const QCWebSocket);
    return d->state == State::Connected;
}

} // namespace QCurl

#endif // QCURL_WEBSOCKET_SUPPORT
