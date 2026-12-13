#include "QCNetworkDiskCache.h"

#include "private/QCNetworkCacheKey_p.h"
#include "private/QCNetworkDiskCacheEntry_p.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QStandardPaths>

#include <limits>

namespace QCurl {

/**
 * @brief 保存磁盘缓存目录、容量统计和条目索引操作的内部状态。
 */
class QCNetworkDiskCachePrivate
{
public:
    mutable QMutex mutex;
    QString cacheDir;
    qint64 maxSize             = 50 * 1024 * 1024;
    mutable qint64 currentSize = -1;

    [[nodiscard]] QString entryPath(const QString &entryId) const
    {
        return QDir(cacheDir).filePath(entryId + QStringLiteral(".qce"));
    }

    [[nodiscard]] QFileInfoList entryFiles(const QString &pattern = QStringLiteral("*.qce")) const
    {
        if (cacheDir.isEmpty()) {
            return {};
        }
        auto files = QDir(cacheDir).entryInfoList({pattern},
                                                  QDir::Files,
                                                  QDir::Time | QDir::Reversed);
        files.removeIf(
            [](const QFileInfo &file) { return !Internal::isDiskCacheEntryFile(file.filePath()); });
        return files;
    }

    [[nodiscard]] bool ensureCacheDirectory()
    {
        return !cacheDir.isEmpty() && QDir().mkpath(cacheDir);
    }

    void discardObsoleteEntries()
    {
        currentSize = 0;
        for (const QFileInfo &file : entryFiles()) {
            const auto entry = Internal::readDiskCacheEntry(file.filePath());
            currentSize += entry ? entry->metadata.size() : accountedEntrySize(file);
        }
    }

    [[nodiscard]] qint64 accountedEntrySize(const QFileInfo &fileInfo) const
    {
        const auto entry = Internal::readDiskCacheEntryMetadata(fileInfo.filePath());
        // 无法删除的损坏文件仍占用容量；元数据不可读时保守计入整个文件。
        return entry ? entry->metadata.size() : QFileInfo(fileInfo.filePath()).size();
    }

    [[nodiscard]] std::optional<Internal::QCNetworkDiskCacheEntry> readEntry(
        const QFileInfo &fileInfo) const
    {
        const auto entry = Internal::readDiskCacheEntry(fileInfo.filePath());
        if (!entry.has_value()) {
            currentSize = -1;
        }
        return entry;
    }

    void updateCacheSize() const
    {
        if (currentSize >= 0) {
            return;
        }

        qint64 scannedSize = 0;
        for (const QFileInfo &file : entryFiles()) {
            scannedSize += accountedEntrySize(file);
        }
        currentSize = scannedSize;
    }

    [[nodiscard]] bool removeEntryFile(const QFileInfo &fileInfo, qint64 knownSize)
    {
        if (!Internal::removeDiskCacheFile(fileInfo.filePath())) {
            return false;
        }
        if (currentSize >= 0) {
            currentSize = qMax<qint64>(0, currentSize - knownSize);
        }
        return true;
    }

    [[nodiscard]] bool evictIfNeeded(qint64 additionalSize, const QString &excludedPath = {})
    {
        updateCacheSize();
        if (currentSize <= maxSize - additionalSize) {
            return true;
        }

        for (const QFileInfo &file : entryFiles()) {
            if (file.filePath() == excludedPath) {
                continue;
            }
            (void)removeEntryFile(file, accountedEntrySize(file));
            if (currentSize <= maxSize - additionalSize) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::optional<Internal::QCNetworkDiskCacheEntry> matchingEntry(
        const QCNetworkCacheRequestKey &key, QString *matchedPath = nullptr) const
    {
        const QByteArray primary = Internal::cachePrimaryDigest(key);
        const QString pattern    = QString::fromLatin1(primary.toHex()) + QStringLiteral("-*.qce");
        std::optional<Internal::QCNetworkDiskCacheEntry> matched;
        qint64 matchedTimestamp = std::numeric_limits<qint64>::min();
        QDateTime matchedFileTime;
        QString selectedPath;
        for (const QFileInfo &file : entryFiles(pattern)) {
            const auto entry = readEntry(file);
            if (!entry.has_value() || entry->primaryDigest != primary
                || !Internal::cacheVaryDimensionsAvailable(key, entry->varyHeaderNames)
                || entry->variantDigest
                       != Internal::cacheVariantDigest(key, entry->varyHeaderNames)) {
                continue;
            }

            const qint64 timestamp   = Internal::cacheResponseSelectionTimestamp(entry->metadata);
            const QDateTime fileTime = file.lastModified();
            if (!matched.has_value() || timestamp > matchedTimestamp
                || (timestamp == matchedTimestamp && fileTime > matchedFileTime)) {
                matched          = entry;
                matchedTimestamp = timestamp;
                matchedFileTime  = fileTime;
                selectedPath     = file.filePath();
            }
        }
        if (matchedPath && matched.has_value()) {
            *matchedPath = selectedPath;
        }
        return matched;
    }
};

QCNetworkDiskCache::QCNetworkDiskCache(QObject *parent)
    : QCNetworkCache(parent)
    , d_ptr(new QCNetworkDiskCachePrivate)
{
    const QString location = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (location.isEmpty()) {
        qWarning("QCNetworkDiskCache: no writable cache location; cache is disabled");
        return;
    }
    d_ptr->cacheDir = QDir(location).filePath(QStringLiteral("QCurl"));
    if (!d_ptr->ensureCacheDirectory()) {
        qWarning() << "QCNetworkDiskCache: cannot create cache directory" << d_ptr->cacheDir;
        d_ptr->cacheDir.clear();
        return;
    }
    d_ptr->discardObsoleteEntries();
}

QCNetworkDiskCache::~QCNetworkDiskCache() = default;

void QCNetworkDiskCache::setCacheDirectory(const QString &path)
{
    QMutexLocker locker(&d_ptr->mutex);
    if (path.isEmpty()) {
        qWarning("QCNetworkDiskCache: empty cache directory is not allowed");
        return;
    }
    d_ptr->cacheDir    = path;
    d_ptr->currentSize = -1;
    if (!d_ptr->ensureCacheDirectory()) {
        qWarning() << "QCNetworkDiskCache: cannot create cache directory" << d_ptr->cacheDir;
        d_ptr->cacheDir.clear();
        return;
    }
    d_ptr->discardObsoleteEntries();
}

QString QCNetworkDiskCache::cacheDirectory() const
{
    QMutexLocker locker(&d_ptr->mutex);
    return d_ptr->cacheDir;
}

QCNetworkCacheLookupResult QCNetworkDiskCache::lookup(const QCNetworkCacheRequestKey &key,
                                                      QCNetworkCacheReadMode mode)
{
    QMutexLocker locker(&d_ptr->mutex);
    if (key.hasAuthenticationContext() && key.cachePartitionKey().isEmpty()) {
        return {};
    }

    QString matchedPath;
    const auto entry = d_ptr->matchingEntry(key, &matchedPath);
    if (!entry.has_value()) {
        return {};
    }

    const bool fresh = entry->metadata.isValid();
    if (!fresh && mode == QCNetworkCacheReadMode::FreshOnly) {
        return {};
    }

    QFile matchedFile(matchedPath);
    if (!matchedFile.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)
        || !matchedFile.setFileTime(QDateTime::currentDateTimeUtc(),
                                    QFileDevice::FileModificationTime)) {
        return {};
    }

    QCNetworkCacheLookupResult result;
    result.setStatus(fresh ? QCNetworkCacheLookupStatus::FreshHit
                           : QCNetworkCacheLookupStatus::StaleHit);
    result.setMetadata(entry->metadata);
    result.setBody(entry->body);
    return result;
}

void QCNetworkDiskCache::insert(const QCNetworkCacheRequestKey &key,
                                const QByteArray &data,
                                const QCNetworkCacheMetadata &meta)
{
    QMutexLocker locker(&d_ptr->mutex);
    if (!Internal::cacheEntryMayBeStored(key, meta) || data.size() > d_ptr->maxSize
        || !d_ptr->ensureCacheDirectory()) {
        return;
    }

    Internal::QCNetworkDiskCacheEntry entry;
    entry.varyHeaderNames = Internal::normalizedVaryHeaderNames(meta.varyHeaderNames());
    entry.primaryDigest   = Internal::cachePrimaryDigest(key);
    entry.variantDigest   = Internal::cacheVariantDigest(key, entry.varyHeaderNames);
    entry.metadata        = meta;
    entry.metadata.setUrl(key.normalizedUrl());
    entry.metadata.setSize(data.size());
    entry.metadata.setCreationDate(QDateTime::currentDateTime());
    entry.metadata.setVaryHeaderNames(entry.varyHeaderNames);
    entry.body = data;

    const QString entryId = Internal::cacheEntryId(key, entry.varyHeaderNames);
    const QString path    = d_ptr->entryPath(entryId);
    const qint64 oldSize  = d_ptr->accountedEntrySize(QFileInfo(path));
    if (!d_ptr->evictIfNeeded(data.size() - oldSize, path)) {
        return;
    }

    if (!Internal::writeDiskCacheEntry(path, entry)) {
        return;
    }
    d_ptr->updateCacheSize();
    d_ptr->currentSize += data.size() - oldSize;
}

bool QCNetworkDiskCache::remove(const QCNetworkCacheRequestKey &key)
{
    QMutexLocker locker(&d_ptr->mutex);
    d_ptr->updateCacheSize();
    const QByteArray primary = Internal::cachePrimaryDigest(key);
    const QString pattern    = QString::fromLatin1(primary.toHex()) + QStringLiteral("-*.qce");
    bool removed             = false;
    bool failed              = false;
    for (const QFileInfo &file : d_ptr->entryFiles(pattern)) {
        const auto entry = d_ptr->readEntry(file);
        if (!entry.has_value() || entry->primaryDigest != primary
            || !Internal::cacheVaryDimensionsAvailable(key, entry->varyHeaderNames)
            || entry->variantDigest != Internal::cacheVariantDigest(key, entry->varyHeaderNames)) {
            continue;
        }
        if (d_ptr->removeEntryFile(file, entry->metadata.size())) {
            removed = true;
        } else {
            failed = true;
        }
    }
    return removed && !failed;
}

QCNetworkCacheClearResult QCNetworkDiskCache::clear()
{
    QMutexLocker locker(&d_ptr->mutex);
    const QFileInfo directoryInfo(d_ptr->cacheDir);
    if (d_ptr->cacheDir.isEmpty() || (directoryInfo.exists() && !directoryInfo.isDir())) {
        return QCNetworkCacheClearResult::failure(
            1,
            qMax<qint64>(0, d_ptr->currentSize),
            QCNetworkCacheClearResult::ErrorCode::CacheDirectoryUnavailable,
            QStringLiteral("cache directory is unavailable"));
    }
    if (!directoryInfo.exists()) {
        d_ptr->currentSize = 0;
        return QCNetworkCacheClearResult::success(0, 0);
    }

    qint64 removedCount = 0;
    qint64 failedCount  = 0;
    for (const QFileInfo &file : d_ptr->entryFiles()) {
        if (Internal::removeDiskCacheFile(file.filePath())) {
            ++removedCount;
        } else {
            ++failedCount;
        }
    }

    d_ptr->currentSize = -1;
    d_ptr->updateCacheSize();
    if (failedCount == 0) {
        return QCNetworkCacheClearResult::success(removedCount, d_ptr->currentSize);
    }
    if (removedCount > 0) {
        return QCNetworkCacheClearResult::partialFailure(
            removedCount,
            failedCount,
            d_ptr->currentSize,
            QCNetworkCacheClearResult::ErrorCode::EntryRemovalFailed,
            QStringLiteral("one or more cache entries could not be removed"));
    }
    return QCNetworkCacheClearResult::failure(failedCount,
                                              d_ptr->currentSize,
                                              QCNetworkCacheClearResult::ErrorCode::EntryRemovalFailed,
                                              QStringLiteral("cache entries could not be removed"));
}

qint64 QCNetworkDiskCache::cacheSize() const
{
    QMutexLocker locker(&d_ptr->mutex);
    d_ptr->updateCacheSize();
    return d_ptr->currentSize;
}

qint64 QCNetworkDiskCache::maxCacheSize() const
{
    QMutexLocker locker(&d_ptr->mutex);
    return d_ptr->maxSize;
}

void QCNetworkDiskCache::setMaxCacheSize(qint64 size)
{
    QMutexLocker locker(&d_ptr->mutex);
    d_ptr->maxSize = qMax<qint64>(0, size);
    if (!d_ptr->evictIfNeeded(0)) {
        qWarning("QCurl: disk cache could not evict entries to the requested capacity");
    }
}

} // namespace QCurl
