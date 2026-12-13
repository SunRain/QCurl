/**
 * @file
 * @brief Internal versioned disk-cache envelope.
 */

#ifndef QCNETWORKDISKCACHEENTRY_P_H
#define QCNETWORKDISKCACHEENTRY_P_H

#include "QCNetworkCache.h"

#include <limits>
#include <optional>

namespace QCurl::Internal {

namespace DiskCacheEnvelope {
inline constexpr quint32 kEnvelopeMagic       = 0x51434348U; // QCCH
inline constexpr quint16 kEnvelopeVersion     = 5;
inline constexpr quint16 kEnvelopeFlags       = 0;
inline constexpr quint32 kEnvelopeHeaderSize  = 52;
inline constexpr quint64 kMaxMetadataBytes    = 1024 * 1024;
inline constexpr quint64 kMaxBodyBytes        = 64 * 1024 * 1024;
inline constexpr quint64 kMaxPayloadBytes     = kMaxMetadataBytes + sizeof(quint64) + kMaxBodyBytes;
inline constexpr quint32 kMaxVaryHeaderCount  = 128;
inline constexpr quint32 kMaxRawHeaderCount   = 1024;
inline constexpr quint32 kMaxUrlBytes         = 64 * 1024;
inline constexpr quint32 kMaxHeaderNameBytes  = 8 * 1024;
inline constexpr quint32 kMaxHeaderValueBytes = 64 * 1024;
inline constexpr qint64 kNullDateTime         = std::numeric_limits<qint64>::min();
inline constexpr qsizetype kDigestSize        = 32;
} // namespace DiskCacheEnvelope

/// Identify cache-owned entries by their envelope or structured digest filename.
[[nodiscard]] bool isDiskCacheEntryFile(const QString &filePath);

struct QCNetworkDiskCacheEntry
{
    QByteArray primaryDigest;
    QByteArray variantDigest;
    QList<QByteArray> varyHeaderNames;
    QCNetworkCacheMetadata metadata;
    QByteArray body;
};

[[nodiscard]] bool writeDiskCacheEntry(const QString &filePath,
                                       const QCNetworkDiskCacheEntry &entry);

[[nodiscard]] std::optional<QCNetworkDiskCacheEntry> readDiskCacheEntry(const QString &filePath);

/// 仅读取有界元数据用于计帐/驱逐；不校验或读取正文，不可用于缓存命中。
[[nodiscard]] std::optional<QCNetworkDiskCacheEntry> readDiskCacheEntryMetadata(
    const QString &filePath);

/// Removes one cache file while honoring deterministic test failure injection.
[[nodiscard]] bool removeDiskCacheFile(const QString &filePath);

} // namespace QCurl::Internal

#endif // QCNETWORKDISKCACHEENTRY_P_H
