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

/// 直接命中和断线回退都不能绕过响应的强制重验证指令。
[[nodiscard]] bool cacheResponseRequiresRevalidation(const QList<RawHeaderPair> &headers);

/// 没有传输计时的公开解析入口按零延迟计算剩余寿命。
[[nodiscard]] QDateTime cacheExpirationAtReceipt(const QList<RawHeaderPair> &headers);

/// 原始非空 Range 优先；显式空值抑制派生范围，多值不能借缓存键判断。
[[nodiscard]] bool requestHasEffectiveRange(const QCNetworkRequest &request);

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

/// 匹配的 HEAD 和 304 沿用旧表示的维度，年龄仅取本次验证交换。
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
