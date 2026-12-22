#include "QCNetworkCacheRequestKey.h"

#include "private/QCNetworkCacheKey_p.h"

#include <QSet>
#include <QSharedData>

#include <optional>

namespace QCurl {
namespace {

[[nodiscard]] QUrl normalizedCacheUrl(const QUrl &source)
{
    QUrl url = source.adjusted(QUrl::NormalizePathSegments | QUrl::RemoveFragment);
    url.setScheme(url.scheme().toLower());
    url.setHost(url.host().toLower());
    url.setUserInfo(QString());

    const int port = url.port();
    if ((url.scheme() == QLatin1StringView("http") && port == 80)
        || (url.scheme() == QLatin1StringView("https") && port == 443)) {
        url.setPort(-1);
    }
    return url;
}

[[nodiscard]] QByteArray normalizedHeaderName(const QByteArray &name)
{
    return name.trimmed().toLower();
}

} // namespace

/**
 * @brief 保存结构化缓存请求键的隐式共享数据。
 */
class QCNetworkCacheRequestKeyData : public QSharedData
{
public:
    HttpMethod method = HttpMethod::Get;
    QUrl normalizedUrl;
    QMap<QByteArray, QByteArray> requestHeaders;
    QSet<QByteArray> unavailableRequestHeaders;
    std::optional<QList<QByteArray>> removalVaryNames;
    QByteArray cachePartitionKey;
    bool authenticationContext       = false;
    bool responseBodyDecodingEnabled = false;
};

bool Internal::CacheVariantRemoval::remove(QCNetworkCache *cache,
                                           QCNetworkCacheRequestKey key,
                                           const QList<QByteArray> &names)
{
    if (!key.d) {
        return false;
    }
    key.d->removalVaryNames = names;
    return cache->remove(key);
}

bool Internal::CacheVariantRemoval::matches(const QCNetworkCacheRequestKey &key,
                                            const QList<QByteArray> &names)
{
    return !key.d || !key.d->removalVaryNames || *key.d->removalVaryNames == names;
}

QCNetworkCacheRequestKey::QCNetworkCacheRequestKey()
    : d(new QCNetworkCacheRequestKeyData)
{}

QCNetworkCacheRequestKey::QCNetworkCacheRequestKey(HttpMethod method, const QUrl &url)
    : d(new QCNetworkCacheRequestKeyData)
{
    d->method        = method;
    d->normalizedUrl = normalizedCacheUrl(url);
}

QCNetworkCacheRequestKey::QCNetworkCacheRequestKey(const QCNetworkCacheRequestKey &other) = default;

QCNetworkCacheRequestKey::QCNetworkCacheRequestKey(
    QCNetworkCacheRequestKey &&other) noexcept = default;

QCNetworkCacheRequestKey::~QCNetworkCacheRequestKey() = default;

QCNetworkCacheRequestKey &QCNetworkCacheRequestKey::operator=(
    const QCNetworkCacheRequestKey &other) = default;

QCNetworkCacheRequestKey &QCNetworkCacheRequestKey::operator=(
    QCNetworkCacheRequestKey &&other) noexcept = default;

void QCNetworkCacheRequestKey::swap(QCNetworkCacheRequestKey &other) noexcept
{
    d.swap(other.d);
}

HttpMethod QCNetworkCacheRequestKey::method() const noexcept
{
    return d ? d->method : HttpMethod::Get;
}

void QCNetworkCacheRequestKey::setMethod(HttpMethod method)
{
    if (!d) {
        d = new QCNetworkCacheRequestKeyData;
    }
    d->method = method;
}

QUrl QCNetworkCacheRequestKey::normalizedUrl() const
{
    return d ? d->normalizedUrl : QUrl();
}

void QCNetworkCacheRequestKey::setUrl(const QUrl &url)
{
    if (!d) {
        d = new QCNetworkCacheRequestKeyData;
    }
    d->normalizedUrl = normalizedCacheUrl(url);
}

QMap<QByteArray, QByteArray> QCNetworkCacheRequestKey::requestHeaders() const
{
    return d ? d->requestHeaders : QMap<QByteArray, QByteArray>();
}

void QCNetworkCacheRequestKey::setRequestHeaders(const QMap<QByteArray, QByteArray> &headers)
{
    if (!d) {
        d = new QCNetworkCacheRequestKeyData;
    }
    d->requestHeaders.clear();
    for (auto it = headers.cbegin(); it != headers.cend(); ++it) {
        setRequestHeader(it.key(), it.value());
    }
}

void QCNetworkCacheRequestKey::setRequestHeader(const QByteArray &name, const QByteArray &value)
{
    if (!d) {
        d = new QCNetworkCacheRequestKeyData;
    }
    const QByteArray normalizedName = normalizedHeaderName(name);
    if (normalizedName.isEmpty()) {
        return;
    }
    d->unavailableRequestHeaders.remove(normalizedName);
    d->requestHeaders.insert(normalizedName, value.trimmed());
}

QByteArray QCNetworkCacheRequestKey::requestHeader(const QByteArray &name) const
{
    return d ? d->requestHeaders.value(normalizedHeaderName(name)) : QByteArray();
}

void QCNetworkCacheRequestKey::markRequestHeaderUnavailable(const QByteArray &name)
{
    if (!d) {
        d = new QCNetworkCacheRequestKeyData;
    }
    const QByteArray normalizedName = normalizedHeaderName(name);
    if (normalizedName.isEmpty()) {
        return;
    }
    d->requestHeaders.remove(normalizedName);
    d->unavailableRequestHeaders.insert(normalizedName);
}

bool QCNetworkCacheRequestKey::isRequestHeaderAvailable(const QByteArray &name) const
{
    return !d || !d->unavailableRequestHeaders.contains(normalizedHeaderName(name));
}

QByteArray QCNetworkCacheRequestKey::cachePartitionKey() const
{
    return d ? d->cachePartitionKey : QByteArray();
}

void QCNetworkCacheRequestKey::setCachePartitionKey(const QByteArray &partitionKey)
{
    if (!d) {
        d = new QCNetworkCacheRequestKeyData;
    }
    d->cachePartitionKey = partitionKey;
}

bool QCNetworkCacheRequestKey::responseBodyDecodingEnabled() const noexcept
{
    return d ? d->responseBodyDecodingEnabled : false;
}

void QCNetworkCacheRequestKey::setResponseBodyDecodingEnabled(bool enabled)
{
    if (!d) {
        d = new QCNetworkCacheRequestKeyData;
    }
    d->responseBodyDecodingEnabled = enabled;
}

bool QCNetworkCacheRequestKey::hasAuthenticationContext() const noexcept
{
    return d ? d->authenticationContext : false;
}

void QCNetworkCacheRequestKey::setAuthenticationContext(bool authenticated)
{
    if (!d) {
        d = new QCNetworkCacheRequestKeyData;
    }
    d->authenticationContext = authenticated;
}

} // namespace QCurl
