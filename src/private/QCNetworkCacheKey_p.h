/**
 * @file
 * @brief 结构化缓存的请求身份和变体准入规则。
 */

#ifndef QCNETWORKCACHEKEY_P_H
#define QCNETWORKCACHEKEY_P_H

#include "QCNetworkCache.h"
#include "QCNetworkCacheRequestKey.h"
#include "private/QCHttpDate_p.h"
#include "private/QCNetworkProtocolPolicy_p.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QIODevice>
#include <QSet>

#include <algorithm>
#include <limits>
#include <optional>

namespace QCurl::Internal {

[[nodiscard]] inline QList<QByteArray> normalizedVaryHeaderNames(const QList<QByteArray> &headerNames)
{
    QSet<QByteArray> uniqueNames;
    for (const QByteArray &name : headerNames) {
        const QByteArray normalized = name.trimmed().toLower();
        if (!normalized.isEmpty()) {
            uniqueNames.insert(normalized);
        }
    }

    QList<QByteArray> names(uniqueNames.cbegin(), uniqueNames.cend());
    std::sort(names.begin(), names.end());
    return names;
}

/// 显式维度只能增加限制，不能覆盖原始响应声明的维度。
[[nodiscard]] inline QList<QByteArray> effectiveVaryHeaderNames(
    const QCNetworkCacheMetadata &metadata)
{
    return normalizedVaryHeaderNames(metadata.varyHeaderNames()
                                     + QCNetworkCache::varyHeaderNames(metadata.rawHeaders()));
}

[[nodiscard]] inline bool validVaryHeaderNames(const QList<QByteArray> &names)
{
    return std::all_of(names.cbegin(), names.cend(), [](const QByteArray &name) {
        return name != "*" && QCNetworkProtocolPolicy::isValidHttpMethodToken(name);
    });
}

[[nodiscard]] inline QByteArray digestCacheIdentity(const QByteArray &payload)
{
    return QCryptographicHash::hash(payload, QCryptographicHash::Sha256);
}

[[nodiscard]] inline qint64 cacheResponseSelectionTimestamp(const QCNetworkCacheMetadata &metadata)
{
    QList<QByteArray> dateValues;
    for (const auto &[name, value] : metadata.rawHeaders()) {
        if (QByteArrayView(name).compare(QByteArrayView("date"), Qt::CaseInsensitive) == 0) {
            dateValues.append(value.trimmed());
        }
    }
    if (dateValues.size() == 1) {
        const QDateTime responseDate = parseHttpDate(dateValues.constFirst());
        if (responseDate.isValid()) {
            return responseDate.toMSecsSinceEpoch();
        }
    }

    const QDateTime creationDate = metadata.creationDate();
    return creationDate.isValid() ? creationDate.toMSecsSinceEpoch()
                                  : std::numeric_limits<qint64>::min();
}

[[nodiscard]] inline QByteArray cachePrimaryDigest(const QCNetworkCacheRequestKey &key)
{
    QByteArray payload;
    QDataStream stream(&payload, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    stream << static_cast<qint32>(key.method())
           << key.normalizedUrl().toString(QUrl::FullyEncoded).toUtf8()
           << digestCacheIdentity(key.cachePartitionKey()) << key.responseBodyDecodingEnabled();
    return digestCacheIdentity(payload);
}

[[nodiscard]] inline QByteArray cacheVariantDigest(const QCNetworkCacheRequestKey &key,
                                                   const QList<QByteArray> &varyHeaderNames)
{
    QByteArray payload;
    QDataStream stream(&payload, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    const auto names = normalizedVaryHeaderNames(varyHeaderNames);
    if (names.contains(QByteArrayLiteral("range"))) {
        // 旧 v5 可能把类型化范围记作未发送。只隔离这些摘要，不改变其他变体的编码。
        stream << QByteArrayLiteral("range:wire-v1");
    }
    for (const QByteArray &name : names) {
        auto value = key.requestHeader(name);
        if (value.isNull() && key.requestHeaders().contains(name)) {
            // QDataStream 用空值编码已发送的空字段，保留 null 表示未发送。
            value = QByteArrayLiteral("");
        }
        stream << name << value;
    }
    return digestCacheIdentity(payload);
}

[[nodiscard]] inline bool cacheVaryDimensionsAvailable(const QCNetworkCacheRequestKey &key,
                                                       const QList<QByteArray> &varyHeaderNames)
{
    return std::all_of(varyHeaderNames.cbegin(),
                       varyHeaderNames.cend(),
                       [&key](const QByteArray &name) {
                           return key.isRequestHeaderAvailable(name);
                       });
}

[[nodiscard]] inline QString cacheEntryId(const QCNetworkCacheRequestKey &key,
                                          const QList<QByteArray> &varyHeaderNames)
{
    return QString::fromLatin1(cachePrimaryDigest(key).toHex()) + QLatin1Char('-')
           + QString::fromLatin1(cacheVariantDigest(key, varyHeaderNames).toHex());
}

/// 自动更新只移除旧维度对应的条目；普通 remove 仍按请求键匹配全部变体。
class Q_DECL_HIDDEN CacheVariantRemoval
{
public:
    /// 在请求键副本上限定原维度，不修改后续入库使用的键。
    [[nodiscard]] static bool remove(QCNetworkCache *cache,
                                     QCNetworkCacheRequestKey key,
                                     const QList<QByteArray> &names);

    /// 空维度只匹配通用项，不能与未指定删除限制混同。
    [[nodiscard]] static bool matches(const QCNetworkCacheRequestKey &key,
                                      const QList<QByteArray> &names);
};

/// 无法入库时返回 nullopt；空列表表示不按请求头区分变体。
[[nodiscard]] inline std::optional<QList<QByteArray>> cacheStorageVaryHeaderNames(
    const QCNetworkCacheRequestKey &key, const QCNetworkCacheMetadata &metadata)
{
    if (key.method() != HttpMethod::Get || metadata.statusCode() != 200
        || (key.hasAuthenticationContext() && key.cachePartitionKey().isEmpty())
        || !QCNetworkCache::isCacheable(metadata.rawHeaders())) {
        return std::nullopt;
    }
    auto names = effectiveVaryHeaderNames(metadata);
    if (!validVaryHeaderNames(names) || !cacheVaryDimensionsAvailable(key, names)) {
        return std::nullopt;
    }
    return names;
}

} // namespace QCurl::Internal

#endif // QCNETWORKCACHEKEY_P_H
