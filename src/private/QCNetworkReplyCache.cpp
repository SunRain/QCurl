/**
 * @file
 * @brief 实现请求级缓存上下文、执行策略与候选上限。
 */

#include "QCNetworkCachePolicy.h"
#include "private/QCNetworkCacheIntegration_p.h"
#include "private/QCNetworkReplyCache_p.h"

namespace QCurl::Internal {
namespace {

bool hasCallerConditions(const QCNetworkRequest &request, HttpMethod method)
{
    if (method != HttpMethod::Get && method != HttpMethod::Head) {
        return false;
    }
    bool hasIfRange = false;
    // 缓存键不能表示多值字段；条件是否存在必须检查原始行，显式空值也有效。
    for (const auto &[name, value] : request.rawHeaders()) {
        Q_UNUSED(value);
        const QByteArrayView field(name);
        if (field.compare("if-none-match", Qt::CaseInsensitive) == 0
            || field.compare("if-modified-since", Qt::CaseInsensitive) == 0
            || field.compare("if-match", Qt::CaseInsensitive) == 0
            || field.compare("if-unmodified-since", Qt::CaseInsensitive) == 0) {
            return true;
        }
        hasIfRange = hasIfRange || field.compare("if-range", Qt::CaseInsensitive) == 0;
    }
    return method == HttpMethod::Get && hasIfRange && requestHasEffectiveRange(request);
}

} // namespace

ReplyCachePreparation QCReplyCache::prepareRequest(const QCNetworkRequest &request,
                                                   HttpMethod method,
                                                   bool managerUsesCookies,
                                                   QCNetworkCache *cache)
{
    ReplyCachePreparation prepared{request, {}};
    auto &context                 = prepared.cache;
    context.m_key                 = buildCacheRequestKey(request, method, managerUsesCookies);
    context.m_keyInitialized      = true;
    context.m_hasCallerConditions = hasCallerConditions(request, method);
    if (cache && request.cachePolicy() == QCNetworkCachePolicy::PreferCache
        && !context.m_hasCallerConditions && !requestForbidsCacheStorage(request)
        && (method == HttpMethod::Get || method == HttpMethod::Head)) {
        context.m_staleEntry = cache->lookup(context.m_key, QCNetworkCacheReadMode::AllowStale);
        const auto metadata  = context.m_staleEntry.metadata();
        if (context.m_staleEntry.hit() && cacheMetadataHasValidator(metadata)
            && (context.m_staleEntry.status() == QCNetworkCacheLookupStatus::StaleHit
                || requestRequiresCacheRevalidation(request)
                || cacheResponseRequiresRevalidation(metadata.rawHeaders()))) {
            prepared.request       = requestWithCacheValidators(request, metadata);
            context.m_revalidation = true;
        }
    }
    return prepared;
}

QCNetworkCacheRequestKey QCReplyCache::requestKey(const QCNetworkRequest &request,
                                                  HttpMethod method,
                                                  bool managerUsesCookies) const
{
    return m_keyInitialized ? m_key : buildCacheRequestKey(request, method, managerUsesCookies);
}

ReplyCacheExecutionDecision QCReplyCache::lookupForExecution(const QCNetworkRequest &request,
                                                             bool cacheAvailable)
{
    if (!cacheAvailable || m_hasCallerConditions || m_revalidation
        || requestRequiresCacheRevalidation(request)) {
        return {std::nullopt, request.cachePolicy() == QCNetworkCachePolicy::OnlyCache};
    }
    switch (request.cachePolicy()) {
        case QCNetworkCachePolicy::OnlyNetwork:
            return {};
        case QCNetworkCachePolicy::OnlyCache:
            return {QCNetworkCacheReadMode::AllowStale, true};
        case QCNetworkCachePolicy::PreferCache:
            return {QCNetworkCacheReadMode::FreshOnly, false};
        case QCNetworkCachePolicy::AlwaysCache:
            return {QCNetworkCacheReadMode::AllowStale, false};
        case QCNetworkCachePolicy::PreferNetwork:
            m_fallback = true;
            return {};
    }
    return {};
}

qint64 QCReplyCache::collectionLimit(const QCNetworkRequest &request,
                                     HttpMethod method,
                                     bool managerUsesCookies,
                                     const QCNetworkCache *cache) const
{
    if (!cache || method != HttpMethod::Get
        || request.cachePolicy() == QCNetworkCachePolicy::OnlyNetwork
        || requestForbidsCacheStorage(request)) {
        return -1;
    }
    const auto key = requestKey(request, method, managerUsesCookies);
    return key.hasAuthenticationContext() && key.cachePartitionKey().isEmpty()
               ? -1
               : qMax<qint64>(0, cache->maxCacheSize());
}

bool QCReplyCache::allowFallback(const ReplyCacheNetworkFacts &facts)
{
    if (!m_fallback || facts.hasHeaders || facts.downloadedBytes != 0 || facts.availableBytes != 0
        || facts.retainedCandidateBytes != 0) {
        return false;
    }
    m_fallback = false;
    return true;
}

} // namespace QCurl::Internal
