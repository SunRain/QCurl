/**
 * @file
 * @brief 构造安全缓存回放头并合并 304 重验证结果。
 */

#include "QCNetworkHttpHeaders.h"
#include "private/QCNetworkCacheIntegration_p.h"
#include "private/QCNetworkReplyCache_p.h"

#include <QDebug>

namespace QCurl::Internal {
namespace {

bool cacheReplayHeaderIsForbidden(const QByteArray &name)
{
    const QByteArrayView trimmed = QByteArrayView(name).trimmed();
    return trimmed.compare(httpheaders::kSetCookie, Qt::CaseInsensitive) == 0
           || trimmed.compare("set-cookie2", Qt::CaseInsensitive) == 0
           || trimmed.compare(httpheaders::kAuthorization, Qt::CaseInsensitive) == 0
           || trimmed.compare(httpheaders::kProxyAuthorization, Qt::CaseInsensitive) == 0;
}

bool conflictsWithValidator(const QCNetworkCacheMetadata &cached,
                            const QList<RawHeaderPair> &validationHeaders)
{
    const auto headers = cached.headers();
    const auto etag    = headers.value("etag");
    // 304 可省略验证器，但不能用另一实体的标签刷新旧正文。
    for (const auto &[name, value] : validationHeaders) {
        if (!etag.isEmpty() && name.compare("etag", Qt::CaseInsensitive) == 0
            && value.trimmed() != etag) {
            return true;
        }
        if (etag.isEmpty() && name.compare("last-modified", Qt::CaseInsensitive) == 0
            && value.trimmed() != headers.value("last-modified")) {
            return true;
        }
    }
    return false;
}

QByteArray cacheResponseHeaderBlock(const QCNetworkCacheMetadata &metadata, QByteArrayView reason)
{
    QByteArray block = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(metadata.statusCode())
                       + ' ';
    block.append(reason);
    block.append("\r\n");
    const QByteArray currentAge = QByteArray::number(metadata.currentAgeSeconds());
    bool ageWritten             = false;
    for (const auto &[name, value] : metadata.rawHeaders()) {
        if (cacheReplayHeaderIsForbidden(name)) {
            continue;
        }
        const bool isAge = QByteArrayView(name).compare(QByteArrayView("age"), Qt::CaseInsensitive)
                           == 0;
        block += name + QByteArrayLiteral(": ") + (isAge ? currentAge : value)
                 + QByteArrayLiteral("\r\n");
        ageWritten = ageWritten || isAge;
    }
    if (!ageWritten) {
        block += QByteArrayLiteral("Age: ") + currentAge + QByteArrayLiteral("\r\n");
    }
    return block + QByteArrayLiteral("\r\n");
}

} // namespace

std::optional<ReplyCacheReplay> QCReplyCache::lookup(const QCNetworkRequest &request,
                                                     HttpMethod method,
                                                     bool managerUsesCookies,
                                                     QCNetworkCache *cache,
                                                     QCNetworkCacheReadMode mode) const
{
    if (!cache) {
        return std::nullopt;
    }
    const auto cached = cache->lookup(requestKey(request, method, managerUsesCookies), mode);
    if (!cached.hit()) {
        return std::nullopt;
    }
    const auto metadata = cached.metadata();
    if (cacheResponseRequiresRevalidation(metadata.rawHeaders())) {
        return std::nullopt;
    }
    return ReplyCacheReplay{metadata.statusCode(),
                            cacheResponseHeaderBlock(metadata, "Cached"),
                            method == HttpMethod::Head ? QByteArray() : cached.body()};
}

std::optional<ReplyCacheReplay> QCReplyCache::revalidate(
    HttpMethod method,
    int status,
    const QList<RawHeaderPair> &validationHeaders,
    const std::optional<ReplyResponseTiming> &timing)
{
    if (!m_revalidation || status != 304 || !m_staleEntry.hit()
        || conflictsWithValidator(m_staleEntry.metadata(), validationHeaders)) {
        return std::nullopt;
    }
    if (!timing) {
        qWarning("QCurl: cache revalidation skipped: missing HTTP exchange timing");
        return std::nullopt;
    }
    m_revalidatedMetadata = buildRevalidatedCacheMetadata(m_key,
                                                          m_staleEntry.metadata(),
                                                          validationHeaders,
                                                          timing->responseDelayMs,
                                                          timing->responseTime);
    return ReplyCacheReplay{m_revalidatedMetadata->statusCode(),
                            cacheResponseHeaderBlock(*m_revalidatedMetadata, "Revalidated"),
                            method == HttpMethod::Get ? std::optional(m_staleEntry.body())
                                                      : std::nullopt};
}

} // namespace QCurl::Internal
