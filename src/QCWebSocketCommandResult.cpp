#include "QCWebSocketCommandResult.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

#include <QSharedData>
#include <QtGlobal>

#include <utility>

namespace QCurl {

/// WebSocket 同步命令结果的共享负载，不持有连接或发送状态。
class QCWebSocketCommandResultData : public QSharedData
{
public:
    QCWebSocketCommandResult::Status status = QCWebSocketCommandResult::Status::Accepted;
    qint64 acceptedBytes                    = 0;
    QString error;
};

QCWebSocketCommandResult::QCWebSocketCommandResult()
    : d(new QCWebSocketCommandResultData)
{}

QCWebSocketCommandResult::QCWebSocketCommandResult(const QCWebSocketCommandResult &other) = default;

QCWebSocketCommandResult::QCWebSocketCommandResult(QCWebSocketCommandResult &&other) noexcept
{
    d.swap(other.d);
}

QCWebSocketCommandResult::~QCWebSocketCommandResult() = default;

QCWebSocketCommandResult &QCWebSocketCommandResult::operator=(
    const QCWebSocketCommandResult &other) = default;

QCWebSocketCommandResult &QCWebSocketCommandResult::operator=(
    QCWebSocketCommandResult &&other) noexcept
{
    QCWebSocketCommandResult moved(std::move(other));
    swap(moved);
    return *this;
}

void QCWebSocketCommandResult::swap(QCWebSocketCommandResult &other) noexcept
{
    d.swap(other.d);
}

QCWebSocketCommandResult QCWebSocketCommandResult::accepted(qint64 acceptedBytes) noexcept
{
    Q_ASSERT(acceptedBytes >= 0);
    QCWebSocketCommandResult result;
    result.d->acceptedBytes = qMax<qint64>(0, acceptedBytes);
    return result;
}

QCWebSocketCommandResult QCWebSocketCommandResult::rejected(Status status)
{
    return rejected(status, QString());
}

QCWebSocketCommandResult QCWebSocketCommandResult::rejected(Status status, const QString &error)
{
    Q_ASSERT(status != Status::Accepted);
    QCWebSocketCommandResult result;
    result.d->status = status == Status::Accepted ? Status::InvalidArgument : status;
    result.d->error  = error;
    return result;
}

QCWebSocketCommandResult::Status QCWebSocketCommandResult::status() const noexcept
{
    return d.constData()->status;
}

bool QCWebSocketCommandResult::isAccepted() const noexcept
{
    return d.constData()->status == Status::Accepted;
}

qint64 QCWebSocketCommandResult::acceptedBytes() const noexcept
{
    return d.constData()->acceptedBytes;
}

QString QCWebSocketCommandResult::error() const
{
    return d.constData()->error;
}

} // namespace QCurl

#endif // QCURL_WEBSOCKET_SUPPORT
