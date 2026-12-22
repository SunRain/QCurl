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

#include <algorithm>
#include <filesystem>
#include <limits>
#include <tuple>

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

    // QDir::entryInfoList 无法区分空目录和读取失败。只有完整枚举后才允许删除条目。
    [[nodiscard]] std::optional<QFileInfoList> entryFiles(const QString &prefix = {}) const
    {
        if (cacheDir.isEmpty()) {
            return std::nullopt;
        }
        QFileInfoList files;
        std::error_code error;
        std::filesystem::directory_iterator it(QDir(cacheDir).filesystemPath(), error);
        if (error == std::errc::no_such_file_or_directory) {
            currentSize = 0;
            return files;
        }
        const std::filesystem::directory_iterator end;
        for (; !error && it != end; it.increment(error)) {
            const QFileInfo file(it->path());
            const auto name = file.fileName();
            if (!name.endsWith(QLatin1StringView(".qce"), Qt::CaseInsensitive)
                || !name.startsWith(prefix, Qt::CaseInsensitive) || file.isHidden()) {
                continue;
            }
            const auto status = std::filesystem::status(it->path(), error);
            if (error) {
                break;
            }
            if (std::filesystem::is_regular_file(status)
                && Internal::isDiskCacheEntryFile(file.filePath())) {
                files.append(file);
            }
        }
        if (error) {
            currentSize = -1;
            return std::nullopt;
        }
        return files;
    }

    [[nodiscard]] bool ensureCacheDirectory()
    {
        return !cacheDir.isEmpty() && QDir().mkpath(cacheDir);
    }

    // 初始化需完整校验并清理损坏条目；普通重算只读元数据。-1 表示无法完整统计。
    [[nodiscard]] qint64 scanCacheSize(bool discardObsolete = false) const
    {
#if defined(QCURL_ENABLE_TEST_HOOKS)
        if (qEnvironmentVariableIsSet("QCURL_TEST_DISK_CACHE_RESCAN_FAILURE")) {
            return -1;
        }
#endif
        const auto files = entryFiles();
        if (!files) {
            return -1;
        }
        qint64 total = 0;
        for (const QFileInfo &file : *files) {
            const auto entry = discardObsolete ? Internal::readDiskCacheEntry(file.filePath())
                                               : std::nullopt;
            const auto size  = entry ? entry->metadata.size() : accountedEntrySize(file);
            if (size < 0 || size > std::numeric_limits<qint64>::max() - total) {
                return -1;
            }
            total += size;
        }
        return total;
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
        if (currentSize < 0) {
            currentSize = scanCacheSize();
        }
        if (currentSize < 0) {
            return false;
        }
        // 同键替换可能缩小条目。只对两个非负容量作减法，避免极限上限减去负增量。
        const auto fits = [&] { return additionalSize <= maxSize - currentSize; };
        if (fits()) {
            return true;
        }

        auto files = entryFiles();
        if (!files) {
            return false;
        }
        std::sort(files->begin(), files->end(), [](const QFileInfo &left, const QFileInfo &right) {
            return left.lastModified() < right.lastModified();
        });
        for (const QFileInfo &file : std::as_const(*files)) {
            if (file.filePath() == excludedPath) {
                continue;
            }
            if (removeEntryFile(file, accountedEntrySize(file)) && fits()) {
                return true;
            }
        }
        return fits();
    }

    [[nodiscard]] std::optional<Internal::QCNetworkDiskCacheEntry> matchingEntry(
        const QCNetworkCacheRequestKey &key, QString *matchedPath = nullptr) const
    {
        const QByteArray primary = Internal::cachePrimaryDigest(key);
        const auto files = entryFiles(QString::fromLatin1(primary.toHex()) + QLatin1Char('-'));
        if (!files) {
            return std::nullopt;
        }
        std::optional<Internal::QCNetworkDiskCacheEntry> matched;
        std::tuple<qint64, QDateTime, QByteArray> matchedRank;
        QString selectedPath;
        for (const QFileInfo &file : *files) {
            const auto entry = readEntry(file);
            if (!entry.has_value() || entry->primaryDigest != primary
                || !Internal::cacheVaryDimensionsAvailable(key, entry->varyHeaderNames)
                || entry->variantDigest
                       != Internal::cacheVariantDigest(key, entry->varyHeaderNames)) {
                continue;
            }

            // 修改时间随命中刷新，只用于淘汰，不能决定同一请求下次读到哪份响应。
            const auto rank = std::make_tuple(Internal::cacheResponseSelectionTimestamp(
                                                  entry->metadata),
                                              entry->metadata.creationDate(),
                                              entry->variantDigest);
            if (!matched || rank > matchedRank) {
                matched      = entry;
                matchedRank  = rank;
                selectedPath = file.filePath();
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
    d_ptr->currentSize = d_ptr->scanCacheSize(true);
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
    d_ptr->currentSize = d_ptr->scanCacheSize(true);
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
    const auto varyNames = Internal::cacheStorageVaryHeaderNames(key, meta);
    if (!varyNames || data.size() > d_ptr->maxSize || !d_ptr->ensureCacheDirectory()) {
        return;
    }

    Internal::QCNetworkDiskCacheEntry entry;
    entry.varyHeaderNames = *varyNames;
    entry.primaryDigest   = Internal::cachePrimaryDigest(key);
    entry.variantDigest   = Internal::cacheVariantDigest(key, entry.varyHeaderNames);
    entry.metadata        = meta;
    entry.metadata.setUrl(key.normalizedUrl());
    entry.metadata.setSize(data.size());
    entry.metadata.setCreationDate(QDateTime::currentDateTime());
    entry.metadata.setVaryHeaderNames(entry.varyHeaderNames);
    entry.body = data;

    const auto metadata = Internal::encodeDiskCacheMetadata(entry);
    if (metadata.isEmpty()) {
        return;
    }
    const QString entryId = Internal::cacheEntryId(key, entry.varyHeaderNames);
    const QString path    = d_ptr->entryPath(entryId);
    const qint64 oldSize  = d_ptr->accountedEntrySize(QFileInfo(path));
    if (!d_ptr->evictIfNeeded(data.size() - oldSize, path)) {
        return;
    }

    if (!Internal::writeDiskCacheEntry(path, metadata, data)) {
        return;
    }
    d_ptr->currentSize += data.size() - oldSize;
}

bool QCNetworkDiskCache::remove(const QCNetworkCacheRequestKey &key)
{
    QMutexLocker locker(&d_ptr->mutex);
    const QByteArray primary = Internal::cachePrimaryDigest(key);
    const auto files = d_ptr->entryFiles(QString::fromLatin1(primary.toHex()) + QLatin1Char('-'));
    if (!files) {
        return false;
    }
    bool removed = false;
    bool failed  = false;
    for (const QFileInfo &file : *files) {
        const auto entry = d_ptr->readEntry(file);
        if (!entry.has_value() || entry->primaryDigest != primary
            || !Internal::CacheVariantRemoval::matches(key, entry->varyHeaderNames)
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
    using Result        = QCNetworkCacheClearResult;
    const auto files    = d_ptr->entryFiles();
    qint64 removedCount = 0;
    qint64 failedCount  = 0;
    if (files) {
        for (const QFileInfo &file : *files) {
            if (Internal::removeDiskCacheFile(file.filePath())) {
                ++removedCount;
            } else {
                ++failedCount;
            }
        }
    }

    d_ptr->currentSize = files ? d_ptr->scanCacheSize() : -1;
    if (d_ptr->currentSize < 0) {
        const auto error   = Result::ErrorCode::CacheDirectoryUnavailable;
        const auto message = QStringLiteral("cache directory is unavailable");
        return removedCount > 0
                   ? Result::partialFailure(removedCount, failedCount, -1, error, message)
                   : Result::failure(failedCount, -1, error, message);
    }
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
    d_ptr->currentSize = d_ptr->scanCacheSize();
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
