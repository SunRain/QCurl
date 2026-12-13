#include "QCNetworkCache.h"

#include "QCNetworkTypes.h"
#include "private/QCHttpDate_p.h"
#include "private/QCNetworkCachePolicyHelpers_p.h"

#include <QSharedData>
#include <QStringList>

#include <algorithm>
#include <utility>

namespace QCurl {

QCNetworkCache::QCNetworkCache(QObject *parent)
    : QObject(parent)
{}

QCNetworkCache::~QCNetworkCache() = default;

namespace {

using Internal::ResponseHeaderIndex;

[[nodiscard]] bool containsDirective(const QStringList &directives, QLatin1StringView name)
{
    return std::any_of(directives.cbegin(), directives.cend(), [name](const QString &directive) {
        return directive.trimmed().compare(name, Qt::CaseInsensitive) == 0;
    });
}

[[nodiscard]] bool hasValidSingleValueFields(const ResponseHeaderIndex &index)
{
    const auto validateDate = [&](QByteArrayView name) {
        const auto values = index.values(name);
        if (values.isEmpty()) {
            return true;
        }
        if (values.size() != 1) {
            return false;
        }
        return Internal::parseHttpDate(values.constFirst()).isValid();
    };
    const auto validateAge = [&]() {
        const auto values = index.values(QByteArrayView("age"));
        if (values.isEmpty()) {
            return true;
        }
        if (values.size() != 1) {
            return false;
        }
        qint64 ignored = 0;
        return Internal::parseDeltaSeconds(values.constFirst(), &ignored);
    };
    return validateDate(QByteArrayView("date")) && validateDate(QByteArrayView("expires"))
           && validateAge();
}

[[nodiscard]] bool hasUnsafeResponseHeaders(const QList<RawHeaderPair> &headers)
{
    return std::any_of(headers.cbegin(), headers.cend(), [](const RawHeaderPair &header) {
        return Internal::isCacheSensitiveHeader(QByteArrayView(header.first.trimmed()));
    });
}

} // namespace

/// QCNetworkCacheMetadata 的共享存储，避免按值传递时复制 headers。
class QCNetworkCacheMetadataData : public QSharedData
{
public:
    QUrl url;
    QMap<QByteArray, QByteArray> headers;
    QList<RawHeaderPair> rawHeaders;
    QDateTime expirationDate;
    QDateTime lastModified;
    QDateTime creationDate;
    QDateTime requestTime;
    QDateTime responseTime;
    qint64 correctedInitialAgeSeconds = 0;
    qint64 size                       = 0;
    int statusCode                    = 200;
    QList<QByteArray> varyHeaderNames;
    bool rawHeadersCacheSafe = true;

    void replaceHeader(const QByteArray &name, const QByteArray &value)
    {
        const QByteArray trimmedName = name.trimmed();
        if (trimmedName.isEmpty()) {
            return;
        }
        const QByteArray normalizedValue = value.trimmed();
        headers.insert(trimmedName.toLower(), normalizedValue);
        bool replaced = false;
        for (auto it = rawHeaders.begin(); it != rawHeaders.end();) {
            if (it->first.compare(trimmedName, Qt::CaseInsensitive) != 0) {
                ++it;
            } else if (replaced) {
                it = rawHeaders.erase(it);
            } else {
                *it      = qMakePair(trimmedName, normalizedValue);
                replaced = true;
                ++it;
            }
        }
        if (!replaced) {
            rawHeaders.append(qMakePair(trimmedName, normalizedValue));
        }
    }
};

QCNetworkCacheMetadata::QCNetworkCacheMetadata()
    : d(new QCNetworkCacheMetadataData)
{}

QCNetworkCacheMetadata::QCNetworkCacheMetadata(const QCNetworkCacheMetadata &other) = default;

QCNetworkCacheMetadata::QCNetworkCacheMetadata(QCNetworkCacheMetadata &&other) noexcept = default;

QCNetworkCacheMetadata::~QCNetworkCacheMetadata() = default;

QCNetworkCacheMetadata &QCNetworkCacheMetadata::operator=(
    const QCNetworkCacheMetadata &other) = default;

QCNetworkCacheMetadata &QCNetworkCacheMetadata::operator=(
    QCNetworkCacheMetadata &&other) noexcept = default;

void QCNetworkCacheMetadata::swap(QCNetworkCacheMetadata &other) noexcept
{
    d.swap(other.d);
}

QUrl QCNetworkCacheMetadata::url() const
{
    return d ? d->url : QUrl();
}

void QCNetworkCacheMetadata::setUrl(const QUrl &url)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->url = url;
}

QMap<QByteArray, QByteArray> QCNetworkCacheMetadata::headers() const
{
    return d ? d->headers : QMap<QByteArray, QByteArray>();
}

void QCNetworkCacheMetadata::setHeaders(const QMap<QByteArray, QByteArray> &headers)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->headers.clear();
    d->rawHeaders.clear();
    for (auto it = headers.cbegin(); it != headers.cend(); ++it) {
        d->replaceHeader(it.key(), it.value());
    }
    d->rawHeadersCacheSafe = QCNetworkCache::isCacheable(d->rawHeaders);
}

void QCNetworkCacheMetadata::setHeader(const QByteArray &name, const QByteArray &value)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->replaceHeader(name, value);
    d->rawHeadersCacheSafe = QCNetworkCache::isCacheable(d->rawHeaders);
}

QList<RawHeaderPair> QCNetworkCacheMetadata::rawHeaders() const
{
    return d ? d->rawHeaders : QList<RawHeaderPair>();
}

void QCNetworkCacheMetadata::setRawHeaders(const QList<RawHeaderPair> &headers)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->headers.clear();
    d->rawHeaders.clear();
    for (const auto &[name, value] : headers) {
        const QByteArray trimmedName = name.trimmed();
        if (trimmedName.isEmpty()) {
            continue;
        }
        const QByteArray trimmedValue = value.trimmed();
        d->rawHeaders.append(qMakePair(trimmedName, trimmedValue));
        d->headers.insert(trimmedName.toLower(), trimmedValue);
    }
    d->rawHeadersCacheSafe = QCNetworkCache::isCacheable(d->rawHeaders);
}

QDateTime QCNetworkCacheMetadata::expirationDate() const
{
    return d ? d->expirationDate : QDateTime();
}

void QCNetworkCacheMetadata::setExpirationDate(const QDateTime &expirationDate)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->expirationDate = expirationDate;
}

QDateTime QCNetworkCacheMetadata::lastModified() const
{
    return d ? d->lastModified : QDateTime();
}

void QCNetworkCacheMetadata::setLastModified(const QDateTime &lastModified)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->lastModified = lastModified;
}

QDateTime QCNetworkCacheMetadata::creationDate() const
{
    return d ? d->creationDate : QDateTime();
}

void QCNetworkCacheMetadata::setCreationDate(const QDateTime &creationDate)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->creationDate = creationDate;
}

QDateTime QCNetworkCacheMetadata::requestTime() const
{
    return d ? d->requestTime : QDateTime();
}

void QCNetworkCacheMetadata::setRequestTime(const QDateTime &requestTime)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->requestTime = requestTime;
}

QDateTime QCNetworkCacheMetadata::responseTime() const
{
    return d ? d->responseTime : QDateTime();
}

void QCNetworkCacheMetadata::setResponseTime(const QDateTime &responseTime)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->responseTime = responseTime;
}

qint64 QCNetworkCacheMetadata::correctedInitialAgeSeconds() const noexcept
{
    return d ? d->correctedInitialAgeSeconds : 0;
}

void QCNetworkCacheMetadata::setCorrectedInitialAgeSeconds(qint64 ageSeconds)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->correctedInitialAgeSeconds = qMax<qint64>(0, ageSeconds);
}

qint64 QCNetworkCacheMetadata::currentAgeSeconds() const
{
    if (!d) {
        return 0;
    }
    const qint64 residentTime = d->responseTime.isValid()
                                    ? qMax<qint64>(0,
                                                   d->responseTime.secsTo(
                                                       QDateTime::currentDateTimeUtc()))
                                    : 0;
    return Internal::saturatedAdd(d->correctedInitialAgeSeconds, residentTime);
}

qint64 QCNetworkCacheMetadata::size() const
{
    return d ? d->size : 0;
}

void QCNetworkCacheMetadata::setSize(qint64 size)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->size = size;
}

int QCNetworkCacheMetadata::statusCode() const noexcept
{
    return d ? d->statusCode : 200;
}

void QCNetworkCacheMetadata::setStatusCode(int statusCode)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->statusCode = statusCode;
}

QList<QByteArray> QCNetworkCacheMetadata::varyHeaderNames() const
{
    return d ? d->varyHeaderNames : QList<QByteArray>();
}

void QCNetworkCacheMetadata::setVaryHeaderNames(const QList<QByteArray> &headerNames)
{
    if (!d) {
        d = new QCNetworkCacheMetadataData;
    }
    d->varyHeaderNames.clear();
    for (const QByteArray &name : headerNames) {
        const QByteArray normalized = name.trimmed().toLower();
        if (!normalized.isEmpty() && !d->varyHeaderNames.contains(normalized)) {
            d->varyHeaderNames.append(normalized);
        }
    }
    std::sort(d->varyHeaderNames.begin(), d->varyHeaderNames.end());
}

bool QCNetworkCacheMetadata::isValid() const
{
    return !d
           || (d->rawHeadersCacheSafe
               && (d->expirationDate.isNull()
                   || QDateTime::currentDateTimeUtc() < d->expirationDate.toUTC()));
}

QDateTime QCNetworkCache::parseExpirationDate(const QList<RawHeaderPair> &headers)
{
    const QDateTime now = QDateTime::currentDateTimeUtc();
    const ResponseHeaderIndex index(headers);
    const QStringList directives = Internal::responseCacheControlDirectives(index);
    if (containsDirective(directives, QLatin1StringView("no-cache"))) {
        return now;
    }
    std::optional<qint64> maxAge;
    if (!Internal::parseMaxAge(directives, maxAge)) {
        return now;
    }
    if (maxAge.has_value()) {
        return Internal::saturatedDateAddSecs(now, *maxAge);
    }

    const auto expiresValues = index.values(QByteArrayView("expires"));
    if (expiresValues.size() == 1) {
        const QDateTime expiresDate = Internal::parseHttpDate(expiresValues.constFirst());
        if (expiresDate.isValid()) {
            return expiresDate.toUTC();
        }
    } else if (!expiresValues.isEmpty()) {
        return now;
    }

    if (index.joined("pragma").toLower().contains("no-cache")) {
        return now;
    }

    // 未提供显式新鲜度时保守地立即进入 stale 状态，等待 validator 重验证。
    return now;
}

bool QCNetworkCache::isCacheable(const QList<RawHeaderPair> &headers)
{
    const ResponseHeaderIndex index(headers);
    if (hasUnsafeResponseHeaders(headers) || !hasValidSingleValueFields(index)) {
        return false;
    }

    const QStringList directives = Internal::responseCacheControlDirectives(index);
    std::optional<qint64> maxAge;
    if (containsDirective(directives, QLatin1StringView("no-store"))
        || !Internal::parseMaxAge(directives, maxAge)) {
        return false;
    }

    const QList<QByteArray> varyNames = varyHeaderNames(headers);
    return !varyNames.contains(QByteArrayLiteral("*"));
}

QList<QByteArray> QCNetworkCache::varyHeaderNames(const QList<RawHeaderPair> &headers)
{
    QList<QByteArray> names;
    const ResponseHeaderIndex index(headers);
    const QByteArray vary = index.joined("vary");
    for (const QByteArray &part : vary.split(',')) {
        const QByteArray normalized = part.trimmed().toLower();
        if (!normalized.isEmpty() && !names.contains(normalized)) {
            names.append(normalized);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

} // namespace QCurl
