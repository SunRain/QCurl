/**
 * @file
 * @brief 实现完整 GET 候选存储和 HEAD 元数据更新。
 */

#include "QCNetworkCachePolicy.h"
#include "QCNetworkHttpHeaders.h"
#include "private/QCNetworkCacheIntegration_p.h"
#include "private/QCNetworkCacheKey_p.h"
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
        if (QByteArrayView(name).compare(httpheaders::kETag, Qt::CaseInsensitive) != 0
            && QByteArrayView(name).compare(httpheaders::kLastModified, Qt::CaseInsensitive) != 0
            && QByteArrayView(name).compare(httpheaders::kContentLength, Qt::CaseInsensitive) != 0) {
            return true;
        }
        const auto value = header.second.trimmed();
        return !value.isEmpty() && value == cached.value(name);
    });
}

void storeRefreshedEntry(const ReplyCacheStoreGuard &guard,
                         const QCNetworkCacheRequestKey &key,
                         const QCNetworkCacheLookupResult &existing,
                         const QCNetworkCacheMetadata &metadata,
                         const QList<RawHeaderPair> &headers)
{
    const auto oldNames = effectiveVaryHeaderNames(existing.metadata());
    // 收紧维度后，即使新条目无法存储，旧的宽匹配也已不再适用。
    if (oldNames != metadata.varyHeaderNames()) {
        if (!CacheVariantRemoval::remove(guard.cache, key, oldNames)) {
            qWarning("QCurl: cache variant invalidation failed");
            return;
        }
        if (!guard.isAlive()) {
            return;
        }
    }
    if (responseHeadersAreCacheable(headers) && cacheStorageVaryHeaderNames(key, metadata)) {
        guard.cache->insert(key, existing.body(), metadata);
    }
}

} // namespace

void QCReplyCache::storeGet(const ReplyCacheStoreGuard &guard,
                            const QCNetworkCacheRequestKey &key,
                            const ReplyCacheStoreFacts &facts) const
{
    if (!facts.candidateComplete || facts.status != 200
        || (key.hasAuthenticationContext() && key.cachePartitionKey().isEmpty())) {
        return;
    }
    const auto limit = guard.cache->maxCacheSize();
    if (!guard.isAlive() || facts.candidate.size() > limit) {
        return;
    }
    if (!responseHeadersAreCacheable(facts.rawHeaders)) {
        return;
    }
    const auto metadata = buildCacheMetadata(key,
                                             facts.status,
                                             facts.rawHeaders,
                                             facts.timing->responseDelayMs,
                                             facts.timing->responseTime);
    guard.cache->insert(key, facts.candidate, metadata);
}

void QCReplyCache::updateGetFromHead(const ReplyCacheStoreGuard &guard,
                                     const QCNetworkCacheRequestKey &key,
                                     const ReplyCacheStoreFacts &facts) const
{
    if (facts.status != 200) {
        return;
    }
    auto existing = m_staleEntry;
    if (!existing.hit()) {
        existing = guard.cache->lookup(key, QCNetworkCacheReadMode::AllowStale);
    }
    if (!guard.isAlive() || !existing.hit()) {
        return;
    }
    if (!headMetadataMatchesCachedEntity(existing.metadata().headers(), facts.rawHeaders)) {
        const auto oldNames = effectiveVaryHeaderNames(existing.metadata());
        if (!CacheVariantRemoval::remove(guard.cache, key, oldNames)) {
            qWarning("QCurl: HEAD cache invalidation failed");
        }
        return;
    }
    const auto metadata = buildRevalidatedCacheMetadata(key,
                                                        existing.metadata(),
                                                        facts.rawHeaders,
                                                        facts.timing->responseDelayMs,
                                                        facts.timing->responseTime);
    storeRefreshedEntry(guard, key, existing, metadata, facts.rawHeaders);
}

void QCReplyCache::store(const QCNetworkRequest &request,
                         HttpMethod method,
                         bool managerUsesCookies,
                         const ReplyCacheStoreGuard &guard,
                         const ReplyCacheStoreFacts &facts) const
{
    if (!guard.isAlive() || facts.error != NetworkError::NoError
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
    if (m_revalidatedMetadata) {
        storeRefreshedEntry(guard, key, m_staleEntry, *m_revalidatedMetadata, facts.rawHeaders);
    } else if (method == HttpMethod::Get) {
        storeGet(guard, key, facts);
    } else if (method == HttpMethod::Head) {
        updateGetFromHead(guard, key, facts);
    }
}

} // namespace QCurl::Internal
