#include "QCBlockingNetworkClient.h"

#include <QSharedData>

#include <limits>
#include <utility>

namespace QCurl {

/// @brief 保存 QCBlockingNetworkClientOptions 的隐式共享选项。
class QCBlockingNetworkClientOptionsData : public QSharedData
{
public:
    QCBlockingNetworkClient::ApplicationThreadPolicy applicationThreadPolicy
        = QCBlockingNetworkClient::ApplicationThreadPolicy::Reject;
};

/// @brief 保存单次阻塞请求的隐式共享选项。
class QCBlockingRequestOptionsData : public QSharedData
{
public:
    static constexpr qint64 DefaultMaxInMemoryBodyBytes = 16 * 1024 * 1024;

    qint64 maxInMemoryBodyBytes                 = DefaultMaxInMemoryBodyBytes;
    QCBlockingProgressCallback progressCallback = nullptr;
    void *progressCallbackUserData              = nullptr;
    QCCookieSnapshot cookieSnapshot;
};

/// @brief 保存阻塞传输的隐式共享进度快照。
class QCTransferProgressData : public QSharedData
{
public:
    qint64 bytesReceived = 0;
    qint64 bytesTotal    = -1;
    qint64 bytesSent     = 0;
    qint64 uploadTotal   = -1;
};

QCTransferProgress::QCTransferProgress()
    : d(new QCTransferProgressData)
{}

QCTransferProgress::QCTransferProgress(qint64 bytesReceived,
                                       qint64 bytesTotal,
                                       qint64 bytesSent,
                                       qint64 uploadTotal)
    : d(new QCTransferProgressData)
{
    d->bytesReceived = bytesReceived;
    d->bytesTotal    = bytesTotal;
    d->bytesSent     = bytesSent;
    d->uploadTotal   = uploadTotal;
}

QCTransferProgress::QCTransferProgress(const QCTransferProgress &other) = default;

QCTransferProgress::QCTransferProgress(QCTransferProgress &&other) noexcept
{
    d.swap(other.d);
}

QCTransferProgress::~QCTransferProgress() = default;

QCTransferProgress &QCTransferProgress::operator=(const QCTransferProgress &other) = default;

QCTransferProgress &QCTransferProgress::operator=(QCTransferProgress &&other) noexcept
{
    QCTransferProgress moved(std::move(other));
    swap(moved);
    return *this;
}

void QCTransferProgress::swap(QCTransferProgress &other) noexcept
{
    d.swap(other.d);
}

qint64 QCTransferProgress::bytesReceived() const noexcept
{
    return d->bytesReceived;
}

qint64 QCTransferProgress::bytesTotal() const noexcept
{
    return d->bytesTotal;
}

qint64 QCTransferProgress::bytesSent() const noexcept
{
    return d->bytesSent;
}

qint64 QCTransferProgress::uploadTotal() const noexcept
{
    return d->uploadTotal;
}

QCBlockingRequestOptions::QCBlockingRequestOptions() = default;

QCBlockingRequestOptions::QCBlockingRequestOptions(const QCBlockingRequestOptions &other) = default;

QCBlockingRequestOptions::QCBlockingRequestOptions(QCBlockingRequestOptions &&other) noexcept
{
    d.swap(other.d);
}

QCBlockingRequestOptions::~QCBlockingRequestOptions() = default;

QCBlockingRequestOptions &QCBlockingRequestOptions::operator=(
    const QCBlockingRequestOptions &other) = default;

QCBlockingRequestOptions &QCBlockingRequestOptions::operator=(
    QCBlockingRequestOptions &&other) noexcept
{
    QCBlockingRequestOptions moved(std::move(other));
    swap(moved);
    return *this;
}

void QCBlockingRequestOptions::swap(QCBlockingRequestOptions &other) noexcept
{
    d.swap(other.d);
}

qint64 QCBlockingRequestOptions::maxInMemoryBodyBytes() const noexcept
{
    return d ? d->maxInMemoryBodyBytes : QCBlockingRequestOptionsData::DefaultMaxInMemoryBodyBytes;
}

void QCBlockingRequestOptions::setMaxInMemoryBodyBytes(qint64 bytes)
{
    if (!d) {
        d = new QCBlockingRequestOptionsData;
    }
    d->maxInMemoryBodyBytes = bytes < 0 ? std::numeric_limits<qint64>::max() : bytes;
}

QCBlockingProgressCallback QCBlockingRequestOptions::progressCallback() const noexcept
{
    return d ? d->progressCallback : nullptr;
}

void *QCBlockingRequestOptions::progressCallbackUserData() const noexcept
{
    return d ? d->progressCallbackUserData : nullptr;
}

void QCBlockingRequestOptions::setProgressCallback(QCBlockingProgressCallback callback,
                                                   void *userData)
{
    if (!d) {
        d = new QCBlockingRequestOptionsData;
    }
    d->progressCallback         = callback;
    d->progressCallbackUserData = callback ? userData : nullptr;
}

QCCookieSnapshot QCBlockingRequestOptions::cookieSnapshot() const
{
    return d ? d->cookieSnapshot : QCCookieSnapshot();
}

void QCBlockingRequestOptions::setCookieSnapshot(const QCCookieSnapshot &cookies)
{
    if (!d) {
        d = new QCBlockingRequestOptionsData;
    }
    d->cookieSnapshot = cookies;
}

QCBlockingNetworkClient::Options::Options()
    : d(new QCBlockingNetworkClientOptionsData)
{}

QCBlockingNetworkClient::Options::Options(const Options &other) = default;

QCBlockingNetworkClient::Options::Options(Options &&other) noexcept
{
    d.swap(other.d);
}

QCBlockingNetworkClient::Options::~Options() = default;

QCBlockingNetworkClient::Options &QCBlockingNetworkClient::Options::operator=(
    const Options &other) = default;

QCBlockingNetworkClient::Options &QCBlockingNetworkClient::Options::operator=(Options &&other) noexcept
{
    Options moved(std::move(other));
    swap(moved);
    return *this;
}

void QCBlockingNetworkClient::Options::swap(Options &other) noexcept
{
    d.swap(other.d);
}

QCBlockingNetworkClient::ApplicationThreadPolicy
QCBlockingNetworkClient::Options::applicationThreadPolicy() const noexcept
{
    return d->applicationThreadPolicy;
}

void QCBlockingNetworkClient::Options::setApplicationThreadPolicy(ApplicationThreadPolicy policy)
{
    d->applicationThreadPolicy = policy;
}

} // namespace QCurl
