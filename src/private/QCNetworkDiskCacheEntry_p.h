/**
 * @file
 * @brief 磁盘缓存条目的版本化封装。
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

/// 通过文件名或封装标识区分缓存条目和同目录的其他文件。
[[nodiscard]] bool isDiskCacheEntryFile(const QString &filePath);

struct QCNetworkDiskCacheEntry
{
    QByteArray primaryDigest;
    QByteArray variantDigest;
    QList<QByteArray> varyHeaderNames;
    QCNetworkCacheMetadata metadata;
    QByteArray body;
};

/// 淘汰前检查正文及元数据配额，无法编码时返回空字节串。
[[nodiscard]] QByteArray encodeDiskCacheMetadata(const QCNetworkDiskCacheEntry &entry);

/// 将已编码的元数据与同一条目的正文原子写入一个文件。
[[nodiscard]] bool writeDiskCacheEntry(const QString &filePath,
                                       const QByteArray &metadata,
                                       const QByteArray &body);

[[nodiscard]] std::optional<QCNetworkDiskCacheEntry> readDiskCacheEntry(const QString &filePath);

/// 仅读取有界元数据用于计帐/驱逐；不校验或读取正文，不可用于缓存命中。
[[nodiscard]] std::optional<QCNetworkDiskCacheEntry> readDiskCacheEntryMetadata(
    const QString &filePath);

/// 删除单个缓存文件，测试构建可模拟删除失败。
[[nodiscard]] bool removeDiskCacheFile(const QString &filePath);

} // namespace QCurl::Internal

#endif // QCNETWORKDISKCACHEENTRY_P_H
