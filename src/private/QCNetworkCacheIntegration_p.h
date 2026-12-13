/**
 * @file
 * @brief Internal request/cache contract helpers.
 */

#ifndef QCNETWORKCACHEINTEGRATION_P_H
#define QCNETWORKCACHEINTEGRATION_P_H

#include "QCNetworkCache.h"
#include "QCNetworkRequest.h"

namespace QCurl::Internal {

/// 请求指令是否要求绕过未验证的缓存响应。
[[nodiscard]] bool requestRequiresCacheRevalidation(const QCNetworkRequest &request);

/// 请求指令是否禁止存储本次网络响应。
[[nodiscard]] bool requestForbidsCacheStorage(const QCNetworkRequest &request);

[[nodiscard]] bool requestHasAuthenticationContext(const QCNetworkRequest &request,
                                                   bool managerUsesCookies);

/// 构造实际请求策略的缓存键；cookie engine 启用时 Cookie 维度始终未知，不能由 raw 头覆盖。
[[nodiscard]] QCNetworkCacheRequestKey buildCacheRequestKey(const QCNetworkRequest &request,
                                                            HttpMethod method,
                                                            bool managerUsesCookies);

[[nodiscard]] Q_DECL_HIDDEN QCNetworkCacheMetadata
buildCacheMetadata(const QCNetworkCacheRequestKey &key,
                   int statusCode,
                   const QList<RawHeaderPair> &rawResponseHeaders,
                   qint64 responseDelayMs        = 0,
                   const QDateTime &responseTime = QDateTime::currentDateTimeUtc());

/// 304 更新表示字段，但年龄仅取本次验证交换。
[[nodiscard]] Q_DECL_HIDDEN QCNetworkCacheMetadata
buildRevalidatedCacheMetadata(const QCNetworkCacheRequestKey &key,
                              const QCNetworkCacheMetadata &cached,
                              const QList<RawHeaderPair> &validationHeaders,
                              qint64 responseDelayMs,
                              const QDateTime &responseTime = QDateTime::currentDateTimeUtc());

/// ordered raw response headers 是 cache admission 的唯一输入事实。
[[nodiscard]] Q_DECL_HIDDEN bool responseHeadersAreCacheable(
    const QList<RawHeaderPair> &rawResponseHeaders);

[[nodiscard]] bool cacheMetadataHasValidator(const QCNetworkCacheMetadata &metadata);

[[nodiscard]] QCNetworkRequest requestWithCacheValidators(const QCNetworkRequest &request,
                                                          const QCNetworkCacheMetadata &metadata);

[[nodiscard]] QList<RawHeaderPair> mergeRevalidatedRawHeaders(
    const QList<RawHeaderPair> &cachedHeaders, const QList<RawHeaderPair> &validationHeaders);

} // namespace QCurl::Internal

#endif // QCNETWORKCACHEINTEGRATION_P_H
