#include "QCBlockingNetworkResult.h"

#include "QCBlockingCookieStore.h"

#include <QSharedData>

#include <utility>

namespace QCurl {

/** Blocking network result 值类型的共享数据。 */
class QCBlockingNetworkResultData : public QSharedData
{
public:
    NetworkError error = NetworkError::InvalidRequest;
    QString errorMessage;
    std::optional<int> diagnosticCurlCode;
    int statusCode = 0;
    QCBlockingNetworkResult::HeaderList headers;
    QByteArray body;
    QCCookieDelta cookieDelta;
    qint64 bytesReceived = 0;
};

QCBlockingNetworkResult::QCBlockingNetworkResult()
    : d(new QCBlockingNetworkResultData)
{}

QCBlockingNetworkResult::QCBlockingNetworkResult(const QCBlockingNetworkResult &other) = default;

QCBlockingNetworkResult::QCBlockingNetworkResult(QCBlockingNetworkResult &&other) noexcept
{
    d.swap(other.d);
}

QCBlockingNetworkResult::~QCBlockingNetworkResult() = default;

QCBlockingNetworkResult &QCBlockingNetworkResult::operator=(
    const QCBlockingNetworkResult &other) = default;

QCBlockingNetworkResult &QCBlockingNetworkResult::operator=(QCBlockingNetworkResult &&other) noexcept
{
    QCBlockingNetworkResult moved(std::move(other));
    swap(moved);
    return *this;
}

void QCBlockingNetworkResult::swap(QCBlockingNetworkResult &other) noexcept
{
    d.swap(other.d);
}

QCBlockingNetworkResult QCBlockingNetworkResult::success(int statusCode, const QByteArray &body)
{
    return success(statusCode, body, HeaderList());
}
QCBlockingNetworkResult QCBlockingNetworkResult::success(int statusCode,
                                                         const QByteArray &body,
                                                         const HeaderList &headers)
{
    return success(statusCode, body, headers, QCCookieDelta());
}

QCBlockingNetworkResult QCBlockingNetworkResult::success(int statusCode,
                                                         const QByteArray &body,
                                                         const HeaderList &headers,
                                                         const QCCookieDelta &cookieDelta)
{
    const qint64 bytesReceived = body.size();
    return success(statusCode, body, headers, cookieDelta, bytesReceived);
}

QCBlockingNetworkResult QCBlockingNetworkResult::success(int statusCode,
                                                         const QByteArray &body,
                                                         const HeaderList &headers,
                                                         const QCCookieDelta &cookieDelta,
                                                         qint64 bytesReceived)
{
    QCBlockingNetworkResult result;
    result.d->error         = NetworkError::NoError;
    result.d->statusCode    = statusCode;
    result.d->body          = body;
    result.d->headers       = headers;
    result.d->cookieDelta   = cookieDelta;
    result.d->bytesReceived = bytesReceived;
    return result;
}

QCBlockingNetworkResult QCBlockingNetworkResult::failure(NetworkError error,
                                                         const QString &errorMessage,
                                                         int statusCode)
{
    QCBlockingNetworkResult result;
    result.d->error        = error;
    result.d->errorMessage = errorMessage;
    result.d->statusCode   = statusCode;
    return result;
}

QCBlockingNetworkResult QCBlockingNetworkResult::failure(NetworkError error,
                                                         const QString &errorMessage,
                                                         int statusCode,
                                                         const QByteArray &body,
                                                         const HeaderList &headers,
                                                         qint64 bytesReceived)
{
    QCBlockingNetworkResult result = failure(error, errorMessage, statusCode);
    result.d->body                 = body;
    result.d->headers              = headers;
    result.d->bytesReceived        = bytesReceived;
    return result;
}

bool QCBlockingNetworkResult::isSuccess() const noexcept
{
    return d->error == NetworkError::NoError;
}

NetworkError QCBlockingNetworkResult::error() const noexcept
{
    return d->error;
}

QString QCBlockingNetworkResult::errorMessage() const
{
    return d->errorMessage;
}

std::optional<int> QCBlockingNetworkResult::diagnosticCurlCode() const noexcept
{
    return d ? d->diagnosticCurlCode : std::nullopt;
}

void QCBlockingNetworkResult::recordDiagnosticCurlCode(int code)
{
    d->diagnosticCurlCode = code;
}

int QCBlockingNetworkResult::statusCode() const noexcept
{
    return d->statusCode;
}

QByteArray QCBlockingNetworkResult::body() const
{
    return d->body;
}

QCBlockingNetworkResult::HeaderList QCBlockingNetworkResult::headers() const
{
    return d->headers;
}

QHash<QByteArray, QByteArray> QCBlockingNetworkResult::rawHeaders() const
{
    QHash<QByteArray, QByteArray> result;
    for (const auto &header : d->headers) {
        result.insert(header.first, header.second);
    }
    return result;
}

QCCookieDelta QCBlockingNetworkResult::cookieDelta() const
{
    return d->cookieDelta;
}

qint64 QCBlockingNetworkResult::bytesReceived() const noexcept
{
    return d->bytesReceived;
}

} // namespace QCurl
