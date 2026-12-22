#include "QCNetworkRequest.h"

#include "private/QCNetworkLogRedaction_p.h"
#include "private/QCNetworkRequestPrivate_p.h"

#include <QByteArrayView>
#include <QDebug>
#include <QDebugStateSaver>

#include <chrono>
#include <optional>

namespace QCurl {

namespace {

bool rawHeadersEqual(const QList<RawHeaderPair> &lhs, const QList<RawHeaderPair> &rhs)
{
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (qsizetype index = 0; index < lhs.size(); ++index) {
        const auto &left  = lhs.at(index);
        const auto &right = rhs.at(index);
        if (left.first.compare(right.first, Qt::CaseInsensitive) != 0
            || left.second != right.second) {
            return false;
        }
    }
    return true;
}

} // namespace

QCNetworkRequest::QCNetworkRequest()
    : d(new QCNetworkRequestPrivate())
{}

QCNetworkRequest::QCNetworkRequest(const QUrl &url)
    : d(new QCNetworkRequestPrivate())
{
    d.data()->requestUrl = url;
}

QCNetworkRequest::QCNetworkRequest(const QCNetworkRequest &other)
    : d(other.d)
{}

QCNetworkRequest::QCNetworkRequest(QCNetworkRequest &&other) noexcept = default;

QCNetworkRequest::~QCNetworkRequest() = default;

QCNetworkRequest &QCNetworkRequest::operator=(const QCNetworkRequest &other)
{
    if (this != &other) {
        d = other.d;
    }
    return *this;
}

QCNetworkRequest &QCNetworkRequest::operator=(QCNetworkRequest &&other) noexcept = default;

void QCNetworkRequest::swap(QCNetworkRequest &other) noexcept
{
    d.swap(other.d);
}

bool comparesEqual(const QCNetworkRequest &left, const QCNetworkRequest &right)
{
    const QCNetworkRequestPrivate *lhs = left.d.constData();
    const QCNetworkRequestPrivate *rhs = right.d.constData();

    if (lhs == rhs) {
        return true;
    }
    return lhs->redirectConfig.followLocation() == rhs->redirectConfig.followLocation()
           && lhs->requestUrl == rhs->requestUrl && lhs->rangeStart == rhs->rangeStart
           && lhs->rangeEnd == rhs->rangeEnd && lhs->httpVersion == rhs->httpVersion
           && lhs->lane == rhs->lane && rawHeadersEqual(lhs->rawHeaderPairs, rhs->rawHeaderPairs);
}

QUrl QCNetworkRequest::url() const
{
    return d.constData()->requestUrl;
}

QCNetworkRequest &QCNetworkRequest::setUrl(const QUrl &url)
{
    d.data()->requestUrl = url;
    return *this;
}

QCNetworkRequest &QCNetworkRequest::setFollowLocation(bool followLocation)
{
    d.data()->redirectConfig.setFollowLocation(followLocation);
    return *this;
}

bool QCNetworkRequest::followLocation() const
{
    return d.constData()->redirectConfig.followLocation();
}

QCNetworkConfigUpdateResult QCNetworkRequest::setMaxRedirects(int maxRedirects)
{
    if (maxRedirects < 0) {
        return QCNetworkConfigUpdateResult::InvalidArgument;
    }
    return d.data()->redirectConfig.setMaxRedirects(maxRedirects);
}

std::optional<int> QCNetworkRequest::maxRedirects() const
{
    return d.constData()->redirectConfig.maxRedirects();
}

QCNetworkRequest &QCNetworkRequest::setPostRedirectPolicy(QCNetworkPostRedirectPolicy policy)
{
    d.data()->redirectConfig.setPostRedirectPolicy(policy);
    return *this;
}

QCNetworkPostRedirectPolicy QCNetworkRequest::postRedirectPolicy() const
{
    return d.constData()->redirectConfig.postRedirectPolicy();
}

QCNetworkRequest &QCNetworkRequest::setAutoRefererEnabled(bool enabled)
{
    d.data()->redirectConfig.setAutoRefererEnabled(enabled);
    return *this;
}

bool QCNetworkRequest::autoRefererEnabled() const
{
    return d.constData()->redirectConfig.autoRefererEnabled();
}

QCNetworkRequest &QCNetworkRequest::setReferer(const QString &referer)
{
    d.data()->redirectConfig.setReferer(referer);
    return *this;
}

QString QCNetworkRequest::referer() const
{
    return d.constData()->redirectConfig.referer();
}

QCNetworkRequest &QCNetworkRequest::setAllowUnrestrictedSensitiveHeadersOnRedirect(bool enabled)
{
    d.data()->redirectConfig.setAllowUnrestrictedSensitiveHeadersOnRedirect(enabled);
    return *this;
}

bool QCNetworkRequest::allowUnrestrictedSensitiveHeadersOnRedirect() const
{
    return d.constData()->redirectConfig.allowUnrestrictedSensitiveHeadersOnRedirect();
}

QCNetworkRequest &QCNetworkRequest::setRawHeader(const QByteArray &headerName,
                                                 const QByteArray &headerValue)
{
    auto &headers = d.data()->rawHeaderPairs;
    bool replaced = false;
    for (auto it = headers.begin(); it != headers.end();) {
        if (it->first.compare(headerName, Qt::CaseInsensitive) != 0) {
            ++it;
        } else if (replaced) {
            it = headers.erase(it);
        } else {
            *it      = {headerName, headerValue};
            replaced = true;
            ++it;
        }
    }
    if (!replaced) {
        headers.append({headerName, headerValue});
    }
    return *this;
}

QCNetworkRequest &QCNetworkRequest::appendRawHeader(const QByteArray &headerName,
                                                    const QByteArray &headerValue)
{
    d.data()->rawHeaderPairs.append({headerName, headerValue});
    return *this;
}

QList<RawHeaderPair> QCNetworkRequest::rawHeaders() const
{
    return d.constData()->rawHeaderPairs;
}

QByteArray QCNetworkRequest::rawHeader(const QByteArray &headerName) const
{
    const auto &headers = d.constData()->rawHeaderPairs;
    for (auto it = headers.crbegin(); it != headers.crend(); ++it) {
        if (it->first.compare(headerName, Qt::CaseInsensitive) == 0) {
            return it->second;
        }
    }
    return {};
}

QCNetworkRequest &QCNetworkRequest::setRange(qint64 start, qint64 end)
{
    d.data()->rangeStart = start;
    d.data()->rangeEnd   = end;
    return *this;
}

qint64 QCNetworkRequest::rangeStart() const
{
    return d.constData()->rangeStart;
}

qint64 QCNetworkRequest::rangeEnd() const
{
    return d.constData()->rangeEnd;
}

QCNetworkRequest &QCNetworkRequest::setSslConfig(const QCNetworkSslConfig &config)
{
    d.data()->sslConfig = config;
    return *this;
}

QCNetworkSslConfig QCNetworkRequest::sslConfig() const
{
    return d.constData()->sslConfig;
}

QCNetworkRequest &QCNetworkRequest::setProxyConfig(const QCNetworkProxyConfig &config)
{
    d.data()->proxyConfig = config;
    return *this;
}

std::optional<QCNetworkProxyConfig> QCNetworkRequest::proxyConfig() const
{
    return d.constData()->proxyConfig;
}

QCNetworkRequest &QCNetworkRequest::setTimeoutConfig(const QCNetworkTimeoutConfig &config)
{
    d.data()->timeoutConfig = config;
    return *this;
}

QCNetworkTimeoutConfig QCNetworkRequest::timeoutConfig() const
{
    return d.constData()->timeoutConfig;
}

QCNetworkRequest &QCNetworkRequest::setHttpVersion(QCNetworkHttpVersion version)
{
    d.data()->httpVersion         = version;
    d.data()->httpVersionExplicit = true;
    return *this;
}

QCNetworkHttpVersion QCNetworkRequest::httpVersion() const
{
    return d.constData()->httpVersion;
}

bool QCNetworkRequest::isHttpVersionExplicit() const noexcept
{
    return d.constData()->httpVersionExplicit;
}

QCNetworkRequest &QCNetworkRequest::setRetryPolicy(const QCNetworkRetryPolicy &policy)
{
    d.data()->retryPolicy         = policy;
    d.data()->retryPolicyExplicit = true;
    return *this;
}

QCNetworkRetryPolicy QCNetworkRequest::retryPolicy() const
{
    return d.constData()->retryPolicy;
}

bool QCNetworkRequest::isRetryPolicyExplicit() const noexcept
{
    return d.constData()->retryPolicyExplicit;
}

QCNetworkRequest &QCNetworkRequest::setHttpAuth(const QCNetworkHttpAuthConfig &config)
{
    d.data()->httpAuthConfig = config;
    return *this;
}

std::optional<QCNetworkHttpAuthConfig> QCNetworkRequest::httpAuth() const
{
    return d.constData()->httpAuthConfig;
}

QCNetworkRequest &QCNetworkRequest::clearHttpAuth()
{
    d.data()->httpAuthConfig.reset();
    return *this;
}

QCNetworkRequest &QCNetworkRequest::setRedirectConfig(const QCNetworkRedirectConfig &config)
{
    d.data()->redirectConfig = config;
    return *this;
}

QCNetworkRedirectConfig QCNetworkRequest::redirectConfig() const
{
    return d.constData()->redirectConfig;
}

QCNetworkRequest &QCNetworkRequest::setTransferConfig(const QCNetworkTransferConfig &config)
{
    d.data()->transferConfig = config;
    return *this;
}

QCNetworkTransferConfig QCNetworkRequest::transferConfig() const
{
    return d.constData()->transferConfig;
}

QCNetworkRequest &QCNetworkRequest::setTimeout(std::chrono::milliseconds timeout)
{
    d.data()->timeoutConfig.setTotalTimeout(timeout);
    return *this;
}

QCNetworkRequest &QCNetworkRequest::setConnectTimeout(std::chrono::milliseconds timeout)
{
    d.data()->timeoutConfig.setConnectTimeout(timeout);
    return *this;
}

QCNetworkRequest &QCNetworkRequest::setLane(const QCNetworkLaneKey &lane)
{
    d.data()->lane = lane;
    return *this;
}

QCNetworkLaneKey QCNetworkRequest::lane() const
{
    return d.constData()->lane;
}

QCNetworkRequest &QCNetworkRequest::setPriority(QCNetworkRequestPriority priority)
{
    d.data()->requestPriority = priority;
    return *this;
}

QCNetworkRequestPriority QCNetworkRequest::priority() const
{
    return d.constData()->requestPriority;
}

QCNetworkRequest &QCNetworkRequest::setCachePolicy(QCNetworkCachePolicy policy)
{
    d.data()->cachePolicy = policy;
    return *this;
}

QCNetworkCachePolicy QCNetworkRequest::cachePolicy() const
{
    return d.constData()->cachePolicy;
}

QCNetworkRequest &QCNetworkRequest::setDiagnosticQueryPolicy(QCNetworkDiagnosticQueryPolicy policy)
{
    d.data()->diagnosticQueryPolicy = policy;
    return *this;
}

QCNetworkDiagnosticQueryPolicy QCNetworkRequest::diagnosticQueryPolicy() const
{
    return d.constData()->diagnosticQueryPolicy;
}

QCNetworkRequest &QCNetworkRequest::setCachePartitionKey(const QByteArray &partitionKey)
{
    d.data()->cachePartitionKey = partitionKey;
    return *this;
}

QByteArray QCNetworkRequest::cachePartitionKey() const
{
    return d.constData()->cachePartitionKey;
}

QDebug operator<<(QDebug dbg, const QCNetworkRequest &req)
{
    const QDebugStateSaver saver(dbg);
    dbg.nospace() << "QCNetworkRequest("
                  << "url="
                  << QCNetworkLogRedaction::redactUrl(req.url(), req.diagnosticQueryPolicy())
                  << ", followLocation=" << req.followLocation() << ", range=" << req.rangeStart()
                  << "-" << req.rangeEnd() << ", lane=" << req.lane().name()
                  << ", httpVersion=" << static_cast<int>(req.httpVersion()) << ")";
    return dbg;
}

} // namespace QCurl
