/**
 * @file
 * @brief 实现完整 GET 候选存储和 HEAD 元数据更新。
 */

#include "QCNetworkCachePolicy.h"
#include "QCNetworkHttpHeaders.h"
#include "private/QCNetworkCacheIntegration_p.h"
#include "private/QCNetworkReplyCache_p.h"

#include <QDebug>

#include <algorithm>

namespace QCurl::Internal {
namespace {

bool headMetadataMatchesCachedEntity(const QMap<QByteArray, QByteArray> &cached,
                                     const QList<RawHeaderPair> &head)
{
    return std::all_of(head.cbegin(), head.cend(), [&cached](const RawHeaderPair &header) {
        const auto name = header.first.trimmed().toLower();
        if (name != httpheaders::kETag.toLower() && name != httpheaders::kLastModified.toLower()
            && name != httpheaders::kContentLength.toLower()) {
            return true;
        }
        const auto value = header.second.trimmed();
        return !value.isEmpty() && value == cached.value(name);
    });
}

} // namespace

void QCReplyCache::storeGet(QCNetworkCache *cache,
                            const QCNetworkCacheRequestKey &key,
                            const ReplyCacheStoreFacts &facts) const
{
    const auto revalidated = m_revalidatedMetadata;
    if (!facts.candidateComplete || facts.status != 200
        || (key.hasAuthenticationContext() && key.cachePartitionKey().isEmpty())) {
        return;
    }
    const auto limit = cache->maxCacheSize();
    if (facts.candidate.size() > limit) {
        return;
    }
    const auto headers = revalidated ? revalidated->rawHeaders() : facts.rawHeaders;
    if (!responseHeadersAreCacheable(headers)) {
        return;
    }
    const auto metadata = revalidated ? *revalidated
                                      : buildCacheMetadata(key,
                                                           facts.status,
                                                           headers,
                                                           facts.timing->responseDelayMs,
                                                           facts.timing->responseTime);
    cache->insert(key, facts.candidate, metadata);
}

void QCReplyCache::updateGetFromHead(QCNetworkCache *cache,
                                     const QCNetworkCacheRequestKey &key,
                                     const ReplyCacheStoreFacts &facts) const
{
    if (facts.status != 200) {
        return;
    }
    // HEAD 重验证保留原 GET 正文；验证时已确定新元数据和年龄。
    if (m_revalidatedMetadata) {
        const auto metadata = *m_revalidatedMetadata;
        if (responseHeadersAreCacheable(metadata.rawHeaders())) {
            cache->insert(key, m_staleEntry.body(), metadata);
        }
        return;
    }
    auto existing = m_staleEntry;
    if (!existing.hit()) {
        existing = cache->lookup(key, QCNetworkCacheReadMode::AllowStale);
    }
    if (!existing.hit()) {
        return;
    }
    if (!headMetadataMatchesCachedEntity(existing.metadata().headers(), facts.rawHeaders)) {
        if (!cache->remove(key)) {
            qWarning("QCurl: HEAD cache invalidation failed");
        }
        return;
    }
    // 不可存储的 HEAD 响应仍能判定旧正文已失效。
    if (!responseHeadersAreCacheable(facts.rawHeaders)) {
        return;
    }
    const auto merged   = mergeRevalidatedRawHeaders(existing.metadata().rawHeaders(),
                                                     facts.rawHeaders);
    const auto metadata = buildCacheMetadata(key,
                                             200,
                                             merged,
                                             facts.timing->responseDelayMs,
                                             facts.timing->responseTime);
    cache->insert(key, existing.body(), metadata);
}

void QCReplyCache::store(const QCNetworkRequest &request,
                         HttpMethod method,
                         bool managerUsesCookies,
                         QCNetworkCache *cache,
                         const ReplyCacheStoreFacts &facts) const
{
    if (!cache || facts.error != NetworkError::NoError
        || request.cachePolicy() == QCNetworkCachePolicy::OnlyNetwork
        || requestForbidsCacheStorage(request)) {
        return;
    }
    if (!facts.timing) {
        if (method == HttpMethod::Get || method == HttpMethod::Head) {
            qWarning("QCurl: cache storage skipped: missing HTTP exchange timing");
        }
        return;
    }
    const auto key = requestKey(request, method, managerUsesCookies);
    if (method == HttpMethod::Get) {
        storeGet(cache, key, facts);
    } else if (method == HttpMethod::Head) {
        updateGetFromHead(cache, key, facts);
    }
}

} // namespace QCurl::Internal
