/**
 * @file tst_QCNetworkCache.cpp
 * @brief QCurl 缓存机制测试
 *
 * 测试覆盖：
 * - 内存缓存基础功能
 * - 磁盘缓存基础功能
 * - LRU 淘汰策略
 * - HTTP 缓存头解析
 * - 缓存大小限制
 *
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkCache.h"
#include "QCNetworkCachePolicy.h"
#include "QCNetworkCacheRequestKey.h"
#include "QCNetworkDiskCache.h"
#include "QCNetworkHttpMethod.h"
#include "QCNetworkMemoryCache.h"
#include "QCNetworkRequest.h"
#include "private/QCHttpDate_p.h"
#include "private/QCNetworkCacheIntegration_p.h"
#include "private/QCNetworkCacheKey_p.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QLocale>
#include <QPointer>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest/QtTest>

#include <algorithm>
#include <filesystem>
#include <limits>
#include <utility>

using namespace QCurl;

namespace {

QCNetworkCacheMetadata metadataFor(const QUrl &url, int expiresInSeconds)
{
    QCNetworkCacheMetadata meta;
    meta.setUrl(url);
    meta.setStatusCode(200);
    meta.setExpirationDate(QDateTime::currentDateTime().addSecs(expiresInSeconds));
    return meta;
}

QCNetworkCacheRequestKey requestKeyFor(const QUrl &url,
                                       HttpMethod method = HttpMethod::Get,
                                       const QMap<QByteArray, QByteArray> &headers = {},
                                       const QByteArray &partitionKey              = {},
                                       bool authenticated                          = false)
{
    QCNetworkCacheRequestKey key(method, url);
    key.setRequestHeaders(headers);
    key.setCachePartitionKey(partitionKey);
    key.setAuthenticationContext(authenticated);
    return key;
}

QString uniqueCacheDir(QTemporaryDir &tempDir, const QString &name)
{
    const QString path = tempDir.filePath(name);
    QDir dir;
    dir.mkpath(path);
    return path;
}

void verifyMovedFromMetadata()
{
    auto source          = metadataFor(QUrl(QStringLiteral("https://example.test/moved")), 60);
    const auto moved     = std::move(source);
    const auto emptyCopy = source;
    QCOMPARE(source.url(), QUrl());
    QVERIFY(source.headers().isEmpty());
    QVERIFY(source.rawHeaders().isEmpty());
    QVERIFY(source.expirationDate().isNull());
    QVERIFY(source.lastModified().isNull());
    QVERIFY(source.creationDate().isNull());
    QVERIFY(source.requestTime().isNull());
    QVERIFY(source.responseTime().isNull());
    QCOMPARE(source.correctedInitialAgeSeconds(), qint64(0));
    QCOMPARE(source.currentAgeSeconds(), qint64(0));
    QCOMPARE(source.size(), qint64(0));
    QCOMPARE(source.statusCode(), 200);
    QVERIFY(source.varyHeaderNames().isEmpty());
    QVERIFY(source.isValid());

    source.setHeader("Cache-Control", "no-store");
    QVERIFY(!source.isValid());
    QVERIFY(emptyCopy.isValid());
    QVERIFY(moved.isValid());
    QCOMPARE(moved.url(), QUrl(QStringLiteral("https://example.test/moved")));
}

void verifyMovedFromRequestKey()
{
    QCNetworkCacheRequestKey source(HttpMethod::Post, QUrl("https://example.test/moved"));
    source.setAuthenticationContext(true);
    const auto moved     = std::move(source);
    const auto emptyCopy = source;
    QCOMPARE(source.method(), HttpMethod::Get);
    QCOMPARE(source.normalizedUrl(), QUrl());
    QVERIFY(source.requestHeaders().isEmpty());
    QVERIFY(source.requestHeader("Cookie").isEmpty());
    QVERIFY(source.isRequestHeaderAvailable("Cookie"));
    QVERIFY(source.cachePartitionKey().isEmpty());
    QVERIFY(!source.responseBodyDecodingEnabled());
    QVERIFY(!source.hasAuthenticationContext());

    source.markRequestHeaderUnavailable("Cookie");
    QVERIFY(!source.isRequestHeaderAvailable("Cookie"));
    QVERIFY(emptyCopy.isRequestHeaderAvailable("Cookie"));
    QCOMPARE(moved.method(), HttpMethod::Post);
    QVERIFY(moved.hasAuthenticationContext());
}

void verifyMovedFromLookupResult()
{
    QCNetworkCacheLookupResult source;
    source.setStatus(QCNetworkCacheLookupStatus::FreshHit);
    source.setBody("preserved");
    const auto moved     = std::move(source);
    const auto emptyCopy = source;
    QCOMPARE(source.status(), QCNetworkCacheLookupStatus::Miss);
    QVERIFY(!source.hit());
    QVERIFY(source.body().isEmpty());
    QVERIFY(source.metadata().isValid());
    QVERIFY(source.metadata().url().isEmpty());

    source.setBody("reused");
    source.setStatus(QCNetworkCacheLookupStatus::StaleHit);
    QCOMPARE(source.body(), QByteArray("reused"));
    QVERIFY(source.hit());
    QVERIFY(!emptyCopy.hit());
    QCOMPARE(moved.body(), QByteArray("preserved"));
    QCOMPARE(moved.status(), QCNetworkCacheLookupStatus::FreshHit);
}

void verifyMovedFromClearResult()
{
    auto source = QCNetworkCacheClearResult::failure(
        2, 17, QCNetworkCacheClearResult::ErrorCode::EntryRemovalFailed, QStringLiteral("failure"));
    const auto moved     = std::move(source);
    const auto emptyCopy = source;
    QCOMPARE(source.status(), QCNetworkCacheClearResult::Status::Success);
    QVERIFY(source.isSuccess());
    QCOMPARE(source.removedCount(), qint64(0));
    QCOMPARE(source.failedCount(), qint64(0));
    QCOMPARE(source.remainingBytes(), qint64(0));
    QCOMPARE(source.errorCode(), QCNetworkCacheClearResult::ErrorCode::None);
    QVERIFY(source.errorMessage().isEmpty());

    source = QCNetworkCacheClearResult::success(3, 0);
    QCOMPARE(source.removedCount(), qint64(3));
    QCOMPARE(emptyCopy.removedCount(), qint64(0));
    QCOMPARE(moved.failedCount(), qint64(2));
    QCOMPARE(moved.remainingBytes(), qint64(17));
}

void writeU16At(QByteArray &bytes, qsizetype offset, quint16 value)
{
    qToBigEndian(value, reinterpret_cast<uchar *>(bytes.data() + offset));
}

void writeU32At(QByteArray &bytes, qsizetype offset, quint32 value)
{
    qToBigEndian(value, reinterpret_cast<uchar *>(bytes.data() + offset));
}

void writeU64At(QByteArray &bytes, qsizetype offset, quint64 value)
{
    qToBigEndian(value, reinterpret_cast<uchar *>(bytes.data() + offset));
}

QByteArray envelopeFor(const QByteArray &payload,
                       quint16 version               = 5,
                       quint64 declaredPayloadLength = std::numeric_limits<quint64>::max())
{
    QByteArray envelope(52, '\0');
    writeU32At(envelope, 0, 0x51434348U);
    writeU16At(envelope, 4, version);
    writeU16At(envelope, 6, 0);
    writeU32At(envelope, 8, 52);
    writeU64At(envelope,
               12,
               declaredPayloadLength == std::numeric_limits<quint64>::max()
                   ? static_cast<quint64>(payload.size())
                   : declaredPayloadLength);
    const QByteArray checksum = QCryptographicHash::hash(payload, QCryptographicHash::Sha256);
    std::copy(checksum.cbegin(), checksum.cend(), envelope.begin() + 20);
    envelope.append(payload);
    return envelope;
}

QByteArray minimalPayload(const QByteArray &primaryDigest,
                          const QByteArray &variantDigest,
                          quint64 bodyLength,
                          quint32 varyCount = 0)
{
    QByteArray payload;
    payload.append(primaryDigest);
    payload.append(variantDigest);
    const qsizetype countOffset = payload.size();
    payload.resize(payload.size() + 4);
    writeU32At(payload, countOffset, varyCount);
    payload.resize(payload.size() + 4);
    writeU32At(payload, payload.size() - 4, 0); // URL length
    payload.resize(payload.size() + 4);
    writeU32At(payload, payload.size() - 4, 0); // raw-header count
    payload.resize(payload.size() + (5 * 8) + 8 + 8 + 4 + 8);
    writeU64At(payload, payload.size() - 8, bodyLength);
    return payload;
}

// 按旧 v5 的字段顺序和摘要编码构造条目，不能用待测写入路径重算索引。
void writeV5Variant(const QString &dir,
                    const QCNetworkCacheRequestKey &key,
                    const QList<QByteArray> &index,
                    const QList<RawHeaderPair> &headers,
                    const QByteArray &body,
                    qint64 created = 0)
{
    QByteArray identity;
    QDataStream names(&identity, QIODevice::WriteOnly);
    names.setVersion(QDataStream::Qt_6_0);
    for (const auto &name : index) {
        names << name << key.requestHeader(name);
    }
    const auto primary = Internal::cachePrimaryDigest(key);
    const auto variant = QCryptographicHash::hash(identity, QCryptographicHash::Sha256);
    QByteArray payload = primary + variant;
    QDataStream fields(&payload, QIODevice::Append);
    fields.setVersion(QDataStream::Qt_6_0);
    constexpr auto kNullTime = std::numeric_limits<qint64>::min();
    fields << index << key.normalizedUrl().toEncoded() << headers << kNullTime << kNullTime
           << created << kNullTime << kNullTime << qint64(0) << qint64(body.size()) << qint32(200)
           << quint64(body.size());
    QCOMPARE(fields.status(), QDataStream::Ok);
    const auto bytes = envelopeFor(payload + body);
    const auto id    = QString::fromLatin1(primary.toHex() + '-' + variant.toHex());
    QFile file(QDir(dir).filePath(id + QStringLiteral(".qce")));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(bytes), bytes.size());
    QVERIFY(file.flush());
    QVERIFY(file.setFileTime(QDateTime::fromMSecsSinceEpoch(created + 100000),
                             QFileDevice::FileModificationTime));
}

class LookupOnlyCache final : public QCNetworkCache
{
public:
    QCNetworkCacheLookupResult lookup(const QCNetworkCacheRequestKey &key,
                                      QCNetworkCacheReadMode mode) override
    {
        Q_UNUSED(key);
        Q_UNUSED(mode);
        return {};
    }

    void insert(const QCNetworkCacheRequestKey &key,
                const QByteArray &data,
                const QCNetworkCacheMetadata &meta) override
    {
        Q_UNUSED(key);
        Q_UNUSED(data);
        Q_UNUSED(meta);
    }

    bool remove(const QCNetworkCacheRequestKey &key) override
    {
        Q_UNUSED(key);
        return false;
    }

    [[nodiscard]] QCNetworkCacheClearResult clear() override
    {
        return QCNetworkCacheClearResult::success(0, 0);
    }
    [[nodiscard]] qint64 cacheSize() const override { return 0; }
    [[nodiscard]] qint64 maxCacheSize() const override { return 0; }
    void setMaxCacheSize(qint64 size) override { Q_UNUSED(size); }
};

} // namespace

class TestQCNetworkCache : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    void testStructuredRequestKeyNormalizesIdentity();
    void testRequestCachePartitionKeyUsesValueSemantics();
    void testMovedFromValues_data();
    void testMovedFromValues();
    void testCacheRequestKeyUsesEffectiveHeaders_data();
    void testCacheRequestKeyUsesEffectiveHeaders();
    void testMetadataHeaderReplacement_data();
    void testMetadataHeaderReplacement();
    void testDuplicateMaxAgeParsing_data();
    void testDuplicateMaxAgeParsing();
    void testManualVaryDimensions_data();
    void testManualVaryDimensions();
    void testRejectsInvalidVaryDimensions_data();
    void testRejectsInvalidVaryDimensions();

    // ========== 内存缓存测试 ==========
    void testMemoryCacheInsertAndRetrieve();
    void testMemoryCacheRemove();
    void testMemoryCacheClear();
    void testMemoryCacheClearResult();
    void testMemoryCacheSizeLimit();
    void testMemoryCacheExpiration();
    void testMemoryCacheLookupZeroByteEntry();
    void testMemoryCacheLookupHonorsReadModeForExpiredEntry();
    void testMemoryCacheLookupDistinguishesExpiredZeroByteHit();
    void testMemoryCacheSeparatesMethodVaryAndAuthenticationPartition();
    void testMemoryCachePrefersMostRecentlyStoredMatchingVaryShape();
    void testMemoryCacheRejectsUnpartitionedAuthenticatedEntry();
    void testMemoryCacheReplacementKeepsExactCapacity();
    void testMemoryCacheEmptyEntriesRespectCapacity();
    void testDiskCacheRemoveFailureKeepsAccounting();
    void testDiskCacheFailedEvictionRejectsInsertion();
    void testDiskCacheMetadataBudget_data();
    void testDiskCacheMetadataBudget();

    // ========== 磁盘缓存测试 ==========
    void testDiskCacheInsertAndRetrieve();
    void testDiskCachePersistence();
    void testDiskCacheRemove();
    void testDiskCacheClear();
    void testDiskCacheClearResult();
    void testDiskCacheDirectoryUnavailable();
    void testDiskCacheClearRescanFailure();
    void testDiskCacheEncodingBeforeEviction_data();
    void testDiskCacheEncodingBeforeEviction();
    void testDiskCacheShrinkingReplacement_data();
    void testDiskCacheShrinkingReplacement();
    void testDiskCacheSizeLimit();
    void testDiskCacheLookupZeroByteEntry();
    void testDiskCacheLookupHonorsReadModeForExpiredEntry();
    void testDiskCacheLookupDistinguishesExpiredZeroByteHit();
    void testDiskCacheLookupMissesWhenDataFileMissing();
    void testDiskCacheSeparatesVaryAndAuthenticationPartition();
    void testDiskCachePrefersMostRecentMatchingResponseDate();
    void testDiskCacheStableDateTie_data();
    void testDiskCacheStableDateTie();
    void testDiskCacheOldV5Dimensions_data();
    void testDiskCacheOldV5Dimensions();
    void testDiskCacheRejectsSensitiveResponseMetadata();
    void testDiskCacheAtomicReplacementPreservesPreviousEntry();
    void testDiskCacheCleansLegacyAndCorruptEntries();
    void testDiskCacheMixedCorruptionKeepsExactSize();
    void testDiskCacheCorruptRemovalKeepsAccounting_data();
    void testDiskCacheCorruptRemovalKeepsAccounting();
    void testDiskCacheLookupRefreshesLruOrder();
    void testDiskCacheRejectsEmptyDirectory();
    void testDiskCacheLookupTimestamp_data();
    void testDiskCacheLookupTimestamp();
    void testDiskCacheEnvelopeRejectsMalformedLengths();
    void testDiskCacheRejectsV4AndSeparatesDecoding();
    void testManagerUsesExplicitDiskCacheInjection();
    void testManagerCachePointerClearsOnDestruction();
    void testCustomCacheSubclassCanImplementLookupOnly();

    // ========== HTTP 缓存头解析测试 ==========
    void testCacheControlMaxAge();
    void testCacheControlNoStore();
    void testCacheControlNoCacheAndMaxAgeZeroAreStoredStale();
    void testVaryStarIsNotCacheable();
    void testRawCacheControlCombinesMixedCaseLines();
    void testRawVaryCombinesMixedCaseLines();
    void testRawSetCookieIsNeverCacheableOrFresh();
    void testRawSetCookieIsNeverCacheableOrFresh_data();
    void testStandardHttpDateWithGmtZoneIsCacheable();
    void testConflictingOrInvalidDateAgeIsNotCacheable();
    void testAgeInt64MaxUsesSaturatedFreshnessArithmetic();
    void testExpiresHeader();
    void testHttpDateFormats_data();
    void testHttpDateFormats();
    void testRfc850CenturyWindow();
    void testHttpDateRejectsInvalid_data();
    void testHttpDateRejectsInvalid();
    void testRevalidatedAgeUsesValidationExchange_data();
    void testRevalidatedAgeUsesValidationExchange();

private:
    QTemporaryDir m_tempDir;
};

void TestQCNetworkCache::initTestCase()
{
    QVERIFY(m_tempDir.isValid());
}

void TestQCNetworkCache::cleanupTestCase() {}

void TestQCNetworkCache::testMovedFromValues_data()
{
    QTest::addColumn<int>("valueType");
    QTest::newRow("metadata") << 0;
    QTest::newRow("request-key") << 1;
    QTest::newRow("lookup-result") << 2;
    QTest::newRow("clear-result") << 3;
}

void TestQCNetworkCache::testMovedFromValues()
{
    QFETCH(int, valueType);
    switch (valueType) {
        case 0:
            verifyMovedFromMetadata();
            break;
        case 1:
            verifyMovedFromRequestKey();
            break;
        case 2:
            verifyMovedFromLookupResult();
            break;
        case 3:
            verifyMovedFromClearResult();
            break;
    }
}

void TestQCNetworkCache::testCacheRequestKeyUsesEffectiveHeaders_data()
{
    QTest::addColumn<QByteArray>("name");
    QTest::addColumn<QByteArray>("value");
    QTest::addColumn<bool>("usesCookies");
    QTest::addColumn<bool>("authenticated");
    QTest::addColumn<bool>("available");
    QTest::newRow("empty-encoding")
        << QByteArray("Accept-Encoding") << QByteArray() << false << false << true;
    QTest::newRow("raw-encoding") << QByteArray("aCcEpT-eNcOdInG") << QByteArray("br") << false
                                  << false << true;
    QTest::newRow("empty-cookie-engine")
        << QByteArray("Cookie") << QByteArray() << true << true << false;
    QTest::newRow("nonempty-cookie-engine")
        << QByteArray("Cookie") << QByteArray("session=value") << true << true << false;
    QTest::newRow("empty-cookie") << QByteArray("Cookie") << QByteArray() << false << false << true;
    QTest::newRow("cookie") << QByteArray("Cookie") << QByteArray("session=value") << false << true
                            << true;
    QTest::newRow("empty-authorization")
        << QByteArray("Authorization") << QByteArray() << false << false << true;
}

void TestQCNetworkCache::testCacheRequestKeyUsesEffectiveHeaders()
{
    QFETCH(QByteArray, name);
    QFETCH(QByteArray, value);
    QFETCH(bool, usesCookies);
    QFETCH(bool, authenticated);
    QFETCH(bool, available);
    QCNetworkRequest request(QUrl("https://example.test/effective-headers"));
    request.setAutoDecompressionEnabled(true);
    request.setAcceptedEncodings({QStringLiteral("gzip")});
    request.setRawHeader(name, value);
    const auto key = Internal::buildCacheRequestKey(request, HttpMethod::Get, usesCookies);
    QCOMPARE(key.isRequestHeaderAvailable(name), available);
    QCOMPARE(key.requestHeader(name), available ? value : QByteArray());
    QCOMPARE(key.hasAuthenticationContext(), authenticated);
    if (name.compare("Accept-Encoding", Qt::CaseInsensitive) == 0) {
        QVERIFY(!key.responseBodyDecodingEnabled());
    }
}

void TestQCNetworkCache::testMetadataHeaderReplacement_data()
{
    QTest::addColumn<bool>("batch");
    QTest::newRow("single-replaces-duplicates") << false;
    QTest::newRow("batch-normalizes-duplicates") << true;
}

void TestQCNetworkCache::testMetadataHeaderReplacement()
{
    QFETCH(bool, batch);
    QCNetworkCacheMetadata metadata;
    metadata.setRawHeaders({{"Cache-Control", "max-age=10"},
                            {"cAcHe-CoNtRoL", "no-store"},
                            {"X-Keep", "one"},
                            {"X-Keep", "two"}});
    QVERIFY(!metadata.isValid());
    if (batch) {
        metadata.setHeaders({{"Cache-Control", "no-store"}, {"cache-control", "max-age=60"}});
    } else {
        metadata.setHeader(" CACHE-CONTROL ", " max-age=60 ");
    }
    QVERIFY(metadata.isValid());
    QCOMPARE(metadata.headers().value("cache-control"), QByteArray("max-age=60"));
    const auto raw = metadata.rawHeaders();
    QCOMPARE(std::count_if(raw.cbegin(),
                           raw.cend(),
                           [](const RawHeaderPair &header) {
                               return header.first.compare("Cache-Control", Qt::CaseInsensitive)
                                      == 0;
                           }),
             1);
    QCOMPARE(raw.size(), batch ? 1 : 3);
}

void TestQCNetworkCache::testDuplicateMaxAgeParsing_data()
{
    QTest::addColumn<QByteArray>("secondValue");
    QTest::addColumn<bool>("valid");
    QTest::newRow("identical") << QByteArray("MAX-AGE=60") << true;
    QTest::newRow("conflicting") << QByteArray("max-age=120") << false;
    QTest::newRow("invalid") << QByteArray("max-age=-1") << false;
    QTest::newRow("overflow") << QByteArray("max-age=9223372036854775808") << false;
}

void TestQCNetworkCache::testDuplicateMaxAgeParsing()
{
    QFETCH(QByteArray, secondValue);
    QFETCH(bool, valid);
    const QList<RawHeaderPair> headers{{"Cache-Control", "max-age=60"},
                                       {"cache-control", secondValue},
                                       {"Expires", "Fri, 31 Dec 9999 23:59:59 GMT"}};
    const auto received = QDateTime::currentDateTimeUtc();
    const auto metadata = Internal::buildCacheMetadata(requestKeyFor(
                                                           QUrl("https://example.test/max-age")),
                                                       200,
                                                       headers,
                                                       0,
                                                       received);
    QCOMPARE(QCNetworkCache::isCacheable(headers), valid);
    QCOMPARE(received.secsTo(metadata.expirationDate()), valid ? 60 : 0);
    const auto before     = QDateTime::currentDateTimeUtc();
    const auto expiration = QCNetworkCache::parseExpirationDate(headers);
    const auto after      = QDateTime::currentDateTimeUtc();
    QVERIFY(expiration >= before.addSecs(valid ? 60 : 0));
    QVERIFY(expiration <= after.addSecs(valid ? 60 : 0));
}

void TestQCNetworkCache::testStructuredRequestKeyNormalizesIdentity()
{
    QCNetworkCacheRequestKey key(HttpMethod::Get,
                                 QUrl(QStringLiteral(
                                     "HTTPS://user:secret@Example.COM:443/items?q=1#fragment")));
    key.setRequestHeader(QByteArrayLiteral("Accept-Language"), QByteArrayLiteral(" en-US "));
    key.setRequestHeader(QByteArrayLiteral("accept-language"), QByteArrayLiteral("fr-FR"));
    key.setCachePartitionKey(QByteArrayLiteral("tenant-a"));
    key.setAuthenticationContext(true);

    QCOMPARE(key.method(), HttpMethod::Get);
    QCOMPARE(key.normalizedUrl().toString(QUrl::FullyEncoded),
             QStringLiteral("https://example.com/items?q=1"));
    QCOMPARE(key.requestHeader(QByteArrayLiteral("ACCEPT-LANGUAGE")), QByteArrayLiteral("fr-FR"));
    QCOMPARE(key.requestHeaders().size(), 1);
    QCOMPARE(key.cachePartitionKey(), QByteArrayLiteral("tenant-a"));
    QVERIFY(key.hasAuthenticationContext());
}

void TestQCNetworkCache::testRequestCachePartitionKeyUsesValueSemantics()
{
    QCNetworkRequest request(QUrl(QStringLiteral("https://example.com/private")));
    request.setCachePartitionKey(QByteArrayLiteral("tenant-a"));

    QCNetworkRequest copy = request;
    copy.setCachePartitionKey(QByteArrayLiteral("tenant-b"));

    QCOMPARE(request.cachePartitionKey(), QByteArrayLiteral("tenant-a"));
    QCOMPARE(copy.cachePartitionKey(), QByteArrayLiteral("tenant-b"));
}

// ============================================================================
// 内存缓存测试
// ============================================================================

void TestQCNetworkCache::testManualVaryDimensions_data()
{
    QTest::addColumn<bool>("raw");
    QTest::addColumn<bool>("explicitNames");
    QTest::addColumn<bool>("rawFirst");
    QTest::newRow("raw-only") << true << false << true;
    QTest::newRow("explicit-only") << false << true << false;
    QTest::newRow("raw-first") << true << true << true;
    QTest::newRow("explicit-first") << true << true << false;
}

void TestQCNetworkCache::testManualVaryDimensions()
{
    QFETCH(bool, raw);
    QFETCH(bool, explicitNames);
    QFETCH(bool, rawFirst);
    const QUrl url(QStringLiteral("https://example.test/vary"));
    auto meta = metadataFor(url, 60);
    const QList<RawHeaderPair> headers{{"Vary", " Accept-Language , ACCEPT-LANGUAGE "},
                                       {"vArY", "X-Optional"}};
    if (raw && rawFirst) {
        meta.setRawHeaders(headers);
    }
    if (explicitNames) {
        meta.setVaryHeaderNames({" X-Edition ", "x-edition"});
    }
    if (raw && !rawFirst) {
        meta.setRawHeaders(headers);
    }
    QList<QByteArray> expected = raw ? QList<QByteArray>{"accept-language", "x-optional"}
                                     : QList<QByteArray>{};
    if (explicitNames) {
        expected.insert(raw ? 1 : 0, "x-edition");
    }
    const auto key   = requestKeyFor(url,
                                     HttpMethod::Get,
                                     {{"Accept-Language", "en"}, {"X-Edition", "one"}});
    const auto check = [&](QCNetworkCache &cache) {
        const auto hit = cache.lookup(key, QCNetworkCacheReadMode::FreshOnly);
        QCOMPARE(hit.body(), QByteArray("English"));
        QCOMPARE(hit.metadata().varyHeaderNames(), expected);
        QCOMPARE(hit.metadata().rawHeaders(), meta.rawHeaders());
        if (raw) {
            auto emptyHeader = key;
            emptyHeader.setRequestHeader("X-Optional", {});
            QVERIFY(!cache.lookup(emptyHeader, QCNetworkCacheReadMode::AllowStale).hit());
        }
        for (const auto &name : expected) {
            auto different = key;
            different.setRequestHeader(name, name == "accept-language" ? "fr" : "two");
            QVERIFY(!cache.lookup(different, QCNetworkCacheReadMode::AllowStale).hit());
            different.markRequestHeaderUnavailable(name);
            QVERIFY(!cache.lookup(different, QCNetworkCacheReadMode::AllowStale).hit());
        }
    };
    QCNetworkMemoryCache memory;
    QCNetworkDiskCache disk;
    disk.setCacheDirectory(uniqueCacheDir(m_tempDir, QString::fromLatin1(QTest::currentDataTag())));
    memory.insert(key, "English", meta);
    disk.insert(key, "English", meta);
    check(memory);
    check(disk);
    QCNetworkDiskCache reopened;
    reopened.setCacheDirectory(disk.cacheDirectory());
    check(reopened);
}

void TestQCNetworkCache::testRejectsInvalidVaryDimensions_data()
{
    QTest::addColumn<QByteArray>("raw");
    QTest::addColumn<QByteArray>("explicitName");
    QTest::newRow("raw-wildcard") << QByteArray("*") << QByteArray("ok");
    QTest::newRow("explicit-wildcard") << QByteArray("ok") << QByteArray("*");
    QTest::newRow("raw-invalid") << QByteArray("ok, bad name") << QByteArray("ok");
    QTest::newRow("explicit-invalid") << QByteArray("ok") << QByteArray("bad:name");
    QTest::newRow("raw-unknown") << QByteArray("Range") << QByteArray("ok");
    QTest::newRow("explicit-unknown") << QByteArray("ok") << QByteArray("Range");
}

void TestQCNetworkCache::testRejectsInvalidVaryDimensions()
{
    QFETCH(QByteArray, raw);
    QFETCH(QByteArray, explicitName);
    const QUrl url(QStringLiteral("https://example.test/reject-vary"));
    auto key = requestKeyFor(url);
    key.markRequestHeaderUnavailable("range");
    auto meta = metadataFor(url, 60);
    meta.setRawHeaders({{"Vary", "ok"}, {"vArY", raw}});
    meta.setVaryHeaderNames({explicitName});
    QCNetworkMemoryCache memory;
    QCNetworkDiskCache disk;
    disk.setCacheDirectory(uniqueCacheDir(m_tempDir, QString::fromLatin1(QTest::currentDataTag())));
    memory.insert(key, "invalid", meta);
    disk.insert(key, "invalid", meta);
    QCOMPARE(memory.cacheSize(), 0);
    QCOMPARE(disk.cacheSize(), 0);
}

void TestQCNetworkCache::testMemoryCacheInsertAndRetrieve()
{
    QCNetworkMemoryCache cache;

    QUrl url("https://example.com/test");
    QByteArray data("Hello, World!");

    QCNetworkCacheMetadata meta;
    meta.setUrl(url);
    meta.setSize(data.size());

    cache.insert(requestKeyFor(url), data, meta);

    const auto retrieved = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(retrieved.status(), QCNetworkCacheLookupStatus::FreshHit);
    QCOMPARE(retrieved.body(), data);
}

void TestQCNetworkCache::testMemoryCacheRemove()
{
    QCNetworkMemoryCache cache;

    QUrl url("https://example.com/test");
    QByteArray data("Test data");

    QCNetworkCacheMetadata meta;
    meta.setUrl(url);

    cache.insert(requestKeyFor(url), data, meta);
    QVERIFY(cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly).hit());

    QVERIFY(cache.remove(requestKeyFor(url)));
    QCOMPARE(cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly).status(),
             QCNetworkCacheLookupStatus::Miss);
}

void TestQCNetworkCache::testMemoryCacheClear()
{
    QCNetworkMemoryCache cache;

    cache.insert(requestKeyFor(QUrl("https://example.com/1")), "data1", QCNetworkCacheMetadata());
    cache.insert(requestKeyFor(QUrl("https://example.com/2")), "data2", QCNetworkCacheMetadata());

    QVERIFY(cache.cacheSize() > 0);

    QVERIFY(cache.clear().isSuccess());
    QCOMPARE(cache.cacheSize(), 0);
}

void TestQCNetworkCache::testMemoryCacheClearResult()
{
    QCNetworkMemoryCache cache;
    cache.insert(requestKeyFor(QUrl("https://example.com/clear-result")),
                 QByteArrayLiteral("body"),
                 QCNetworkCacheMetadata());

    const QCNetworkCacheClearResult result = cache.clear();
    QCOMPARE(result.status(), QCNetworkCacheClearResult::Status::Success);
    QCOMPARE(result.removedCount(), qint64(1));
    QCOMPARE(result.failedCount(), qint64(0));
    QCOMPARE(result.remainingBytes(), qint64(0));
    QCOMPARE(result.errorCode(), QCNetworkCacheClearResult::ErrorCode::None);
    QVERIFY(result.errorMessage().isEmpty());
}

void TestQCNetworkCache::testMemoryCacheSizeLimit()
{
    QCNetworkMemoryCache cache;
    cache.setMaxCacheSize(100); // 100 字节

    QByteArray largeData(200, 'X'); // 200 字节
    QCNetworkCacheMetadata meta;

    cache.insert(requestKeyFor(QUrl("https://example.com/large")), largeData, meta);

    // 数据太大，不应该被缓存
    QCOMPARE(cache
                 .lookup(requestKeyFor(QUrl("https://example.com/large")),
                         QCNetworkCacheReadMode::FreshOnly)
                 .status(),
             QCNetworkCacheLookupStatus::Miss);
}

void TestQCNetworkCache::testMemoryCacheExpiration()
{
    QCNetworkMemoryCache cache;

    QUrl url("https://example.com/expired");
    QByteArray data("Expired data");

    QCNetworkCacheMetadata meta;
    meta.setUrl(url);
    meta.setExpirationDate(QDateTime::currentDateTime().addSecs(-10)); // 已过期

    cache.insert(requestKeyFor(url), data, meta);

    // 过期的数据应该被自动移除
    QCOMPARE(cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly).status(),
             QCNetworkCacheLookupStatus::Miss);
}

void TestQCNetworkCache::testMemoryCacheLookupZeroByteEntry()
{
    QCNetworkMemoryCache cache;

    const QUrl url(QStringLiteral("https://example.com/zero-memory"));
    QCNetworkCacheMetadata meta;
    meta.setUrl(url);
    meta.setExpirationDate(QDateTime::currentDateTime().addSecs(60));

    cache.insert(requestKeyFor(url), QByteArray(), meta);

    const auto result = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(result.status(), QCNetworkCacheLookupStatus::FreshHit);
    QVERIFY(result.body().isEmpty());
    QCOMPARE(result.metadata().url(), url);
}

void TestQCNetworkCache::testMemoryCacheLookupHonorsReadModeForExpiredEntry()
{
    QCNetworkMemoryCache cache;

    const QUrl url(QStringLiteral("https://example.com/expired-memory-lookup"));
    const QByteArray body("expired memory body");
    cache.insert(requestKeyFor(url), body, metadataFor(url, -60));

    const auto stale = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale);
    QCOMPARE(stale.status(), QCNetworkCacheLookupStatus::StaleHit);
    QCOMPARE(stale.metadata().url(), url);
    QCOMPARE(stale.body(), body);
    QVERIFY(stale.hit());

    const auto fresh = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(fresh.status(), QCNetworkCacheLookupStatus::Miss);
    QVERIFY(!fresh.hit());
}

void TestQCNetworkCache::testMemoryCacheLookupDistinguishesExpiredZeroByteHit()
{
    QCNetworkMemoryCache cache;

    const QUrl url(QStringLiteral("https://example.com/expired-memory-zero"));
    cache.insert(requestKeyFor(url), QByteArray(), metadataFor(url, -60));

    const auto result = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale);
    QCOMPARE(result.status(), QCNetworkCacheLookupStatus::StaleHit);
    QCOMPARE(result.metadata().url(), url);
    QVERIFY(result.body().isEmpty());
    QVERIFY(result.hit());
}

void TestQCNetworkCache::testMemoryCacheSeparatesMethodVaryAndAuthenticationPartition()
{
    QCNetworkMemoryCache cache;
    const QUrl url(QStringLiteral("https://example.com/catalog"));
    QCNetworkCacheMetadata meta = metadataFor(url, 60);
    meta.setVaryHeaderNames({QByteArrayLiteral("Accept-Language")});

    const auto english = requestKeyFor(url,
                                       HttpMethod::Get,
                                       {{QByteArrayLiteral("accept-language"),
                                         QByteArrayLiteral("en")}});
    const auto french  = requestKeyFor(url,
                                       HttpMethod::Get,
                                       {{QByteArrayLiteral("Accept-Language"),
                                         QByteArrayLiteral("fr")}});
    cache.insert(english, QByteArrayLiteral("english"), meta);
    cache.insert(french, QByteArrayLiteral("francais"), meta);

    QCOMPARE(cache.lookup(english, QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("english"));
    QCOMPARE(cache.lookup(french, QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("francais"));
    QCOMPARE(cache.lookup(requestKeyFor(url, HttpMethod::Post), QCNetworkCacheReadMode::FreshOnly)
                 .status(),
             QCNetworkCacheLookupStatus::Miss);

    QCNetworkCacheMetadata privateMeta = metadataFor(url, 60);
    const auto tenantA = requestKeyFor(url, HttpMethod::Get, {}, QByteArrayLiteral("tenant-a"), true);
    const auto tenantB = requestKeyFor(url, HttpMethod::Get, {}, QByteArrayLiteral("tenant-b"), true);
    cache.insert(tenantA, QByteArrayLiteral("private-a"), privateMeta);
    cache.insert(tenantB, QByteArrayLiteral("private-b"), privateMeta);

    QCOMPARE(cache.lookup(tenantA, QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("private-a"));
    QCOMPARE(cache.lookup(tenantB, QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("private-b"));
}

void TestQCNetworkCache::testMemoryCachePrefersMostRecentlyStoredMatchingVaryShape()
{
    QCNetworkMemoryCache cache;
    const QUrl url(QStringLiteral("https://example.com/vary-transition"));

    const auto genericKey = requestKeyFor(url);
    cache.insert(genericKey, QByteArrayLiteral("generic"), metadataFor(url, 60));

    QCNetworkCacheMetadata localizedMetadata = metadataFor(url, 60);
    localizedMetadata.setVaryHeaderNames({QByteArrayLiteral("accept-language")});
    const auto englishKey = requestKeyFor(url,
                                          HttpMethod::Get,
                                          {{QByteArrayLiteral("accept-language"),
                                            QByteArrayLiteral("en")}});
    cache.insert(englishKey, QByteArrayLiteral("english"), localizedMetadata);

    const auto frenchKey = requestKeyFor(url,
                                         HttpMethod::Get,
                                         {{QByteArrayLiteral("accept-language"),
                                           QByteArrayLiteral("fr")}});
    QCOMPARE(cache.lookup(frenchKey, QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("generic"));
    QCOMPARE(cache.lookup(englishKey, QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("english"));
}

void TestQCNetworkCache::testMemoryCacheRejectsUnpartitionedAuthenticatedEntry()
{
    QCNetworkMemoryCache cache;
    const QUrl url(QStringLiteral("https://example.com/private"));
    const auto key = requestKeyFor(url, HttpMethod::Get, {}, {}, true);

    cache.insert(key, QByteArrayLiteral("secret"), metadataFor(url, 60));

    QCOMPARE(cache.lookup(key, QCNetworkCacheReadMode::AllowStale).status(),
             QCNetworkCacheLookupStatus::Miss);
}

void TestQCNetworkCache::testMemoryCacheReplacementKeepsExactCapacity()
{
    QCNetworkMemoryCache cache;
    const QUrl url(QStringLiteral("https://example.com/replacement"));
    const auto key  = requestKeyFor(url);
    const auto meta = metadataFor(url, 60);

    cache.insert(key, QByteArray(64, 'a'), meta);
    cache.insert(key, QByteArray(7, 'b'), meta);

    QCOMPARE(cache.cacheSize(), qint64(7));
}

// ============================================================================
// 磁盘缓存测试
// ============================================================================

void TestQCNetworkCache::testDiskCacheInsertAndRetrieve()
{
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(m_tempDir.path());

    QUrl url("https://example.com/test");
    QByteArray data("Disk cache test");

    QCNetworkCacheMetadata meta;
    meta.setUrl(url);
    meta.setSize(data.size());

    cache.insert(requestKeyFor(url), data, meta);

    const auto retrieved = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(retrieved.status(), QCNetworkCacheLookupStatus::FreshHit);
    QCOMPARE(retrieved.body(), data);
}

void TestQCNetworkCache::testDiskCachePersistence()
{
    const QString cacheDir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-persistence"));
    QUrl url("https://example.com/persistent");
    QByteArray data("Persistent data");

    {
        QCNetworkDiskCache cache;
        cache.setCacheDirectory(cacheDir);

        QCNetworkCacheMetadata meta;
        meta.setUrl(url);
        cache.insert(requestKeyFor(url), data, meta);

        const QStringList entries = QDir(cacheDir).entryList({QStringLiteral("*.qce")}, QDir::Files);
        QCOMPARE(entries.size(), 1);
        QFile envelope(QDir(cacheDir).filePath(entries.constFirst()));
        QVERIFY(envelope.open(QIODevice::ReadOnly));
        const QByteArray fixedHeader = envelope.read(52);
        QCOMPARE(fixedHeader.size(), 52);
        QCOMPARE(qFromBigEndian<quint32>(fixedHeader.constData()), quint32(0x51434348U));
        QCOMPARE(qFromBigEndian<quint16>(fixedHeader.constData() + 4), quint16(5));
    }

    // 创建新实例，数据应该仍然存在
    {
        QCNetworkDiskCache cache;
        cache.setCacheDirectory(cacheDir);

        const auto retrieved = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly);
        QCOMPARE(retrieved.status(), QCNetworkCacheLookupStatus::FreshHit);
        QCOMPARE(retrieved.body(), data);
    }
}

void TestQCNetworkCache::testDiskCacheRemove()
{
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(m_tempDir.path());

    QUrl url("https://example.com/remove");
    QByteArray data("To be removed");

    QCNetworkCacheMetadata meta;
    meta.setUrl(url);

    cache.insert(requestKeyFor(url), data, meta);
    QVERIFY(cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly).hit());

    QVERIFY(cache.remove(requestKeyFor(url)));
    QCOMPARE(cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly).status(),
             QCNetworkCacheLookupStatus::Miss);
}

void TestQCNetworkCache::testDiskCacheClear()
{
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(m_tempDir.path());

    cache.insert(requestKeyFor(QUrl("https://example.com/1")), "data1", QCNetworkCacheMetadata());
    cache.insert(requestKeyFor(QUrl("https://example.com/2")), "data2", QCNetworkCacheMetadata());

    QVERIFY(cache.cacheSize() > 0);

    QVERIFY(cache.clear().isSuccess());
    QCOMPARE(cache.cacheSize(), 0);
}

void TestQCNetworkCache::testDiskCacheClearResult()
{
    const QString cacheDir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-clear-result"));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(cacheDir);
    cache.insert(requestKeyFor(QUrl("https://example.com/clear-result/one")),
                 QByteArrayLiteral("one"),
                 QCNetworkCacheMetadata());
    cache.insert(requestKeyFor(QUrl("https://example.com/clear-result/two")),
                 QByteArrayLiteral("two"),
                 QCNetworkCacheMetadata());

    const QStringList entries = QDir(cacheDir).entryList({QStringLiteral("*.qce")}, QDir::Files);
    QCOMPARE(entries.size(), 2);
    qputenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME", entries.constFirst().toUtf8());
    const QCNetworkCacheClearResult partial = cache.clear();
    qunsetenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME");

    QCOMPARE(partial.status(), QCNetworkCacheClearResult::Status::PartialFailure);
    QCOMPARE(partial.removedCount(), qint64(1));
    QCOMPARE(partial.failedCount(), qint64(1));
    QCOMPARE(partial.remainingBytes(), qint64(3));
    QCOMPARE(partial.errorCode(), QCNetworkCacheClearResult::ErrorCode::EntryRemovalFailed);
    QVERIFY(!partial.errorMessage().isEmpty());
    QCOMPARE(cache.cacheSize(), partial.remainingBytes());

    const QCNetworkCacheClearResult success = cache.clear();
    QCOMPARE(success.status(), QCNetworkCacheClearResult::Status::Success);
    QCOMPARE(success.removedCount(), qint64(1));
    QCOMPARE(success.failedCount(), qint64(0));
    QCOMPARE(success.remainingBytes(), qint64(0));
}

void TestQCNetworkCache::testDiskCacheDirectoryUnavailable()
{
    using Clear    = QCNetworkCacheClearResult;
    const auto dir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-unreadable"));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(dir);
    cache.setMaxCacheSize(6);
    const auto first  = requestKeyFor(QUrl("https://example.test/first"));
    const auto second = requestKeyFor(QUrl("https://example.test/second"));
    cache.insert(first, "abcdef", {});
    QCOMPARE(cache.cacheSize(), 6);
    const auto permissions = QFile::permissions(dir);
    const auto restore     = qScopeGuard([&] {
        if (!QFile::setPermissions(dir, permissions)) {
            qFatal("无法恢复缓存目录权限");
        }
    });
    // 仍能按已知文件名写入，不能把写入失败误当作容量保护。
    QVERIFY(QFile::setPermissions(dir, QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    std::error_code error;
    const std::filesystem::directory_iterator entries(QDir(dir).filesystemPath(), error);
    QVERIFY(error == std::errc::permission_denied);
    const auto result = cache.clear();
    QCOMPARE(result.status(), Clear::Status::Failure);
    QCOMPARE(result.removedCount(), 0);
    QCOMPARE(result.errorCode(), Clear::ErrorCode::CacheDirectoryUnavailable);
    QCOMPARE(result.remainingBytes(), -1);
    QCOMPARE(cache.cacheSize(), -1);
    cache.insert(second, "ghijkl", {});
    QVERIFY(QFile::setPermissions(dir, permissions));
    QCOMPARE(cache.lookup(first, QCNetworkCacheReadMode::FreshOnly).body(), QByteArray("abcdef"));
    QVERIFY(!cache.lookup(second, QCNetworkCacheReadMode::AllowStale).hit());
    cache.insert(second, "ghijkl", {});
    QCNetworkDiskCache reopened;
    reopened.setCacheDirectory(dir);
    for (auto *backend : {&cache, &reopened}) {
        QCOMPARE(backend->cacheSize(), 6);
        QVERIFY(!backend->lookup(first, QCNetworkCacheReadMode::AllowStale).hit());
        QCOMPARE(backend->lookup(second, QCNetworkCacheReadMode::FreshOnly).body(),
                 QByteArray("ghijkl"));
    }
}

void TestQCNetworkCache::testDiskCacheClearRescanFailure()
{
    using Clear    = QCNetworkCacheClearResult;
    const auto dir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-rescan"));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(dir);
    cache.insert(requestKeyFor(QUrl("https://example.test/one")), "one", {});
    cache.insert(requestKeyFor(QUrl("https://example.test/two")), "two", {});
    QCOMPARE(cache.cacheSize(), 6);
    qputenv("QCURL_TEST_DISK_CACHE_RESCAN_FAILURE", "1");
    const auto result = cache.clear();
    qunsetenv("QCURL_TEST_DISK_CACHE_RESCAN_FAILURE");
    QCOMPARE(result.status(), Clear::Status::PartialFailure);
    QCOMPARE(result.errorCode(), Clear::ErrorCode::CacheDirectoryUnavailable);
    QCOMPARE(result.removedCount(), 2);
    QCOMPARE(result.remainingBytes(), -1);
    QCOMPARE(cache.cacheSize(), 0);
    QVERIFY(cache.clear().isSuccess());
    QVERIFY(QDir().rmdir(dir));
    const auto missing = cache.clear();
    QVERIFY(missing.isSuccess());
    QCOMPARE(missing.remainingBytes(), 0);
    QCOMPARE(cache.cacheSize(), 0);
    QCOMPARE(Clear::success(0, -1).remainingBytes(), 0);
    QCOMPARE(Clear::failure(1, -1, Clear::ErrorCode::EntryRemovalFailed, {}).remainingBytes(), 0);
}

void TestQCNetworkCache::testDiskCacheEncodingBeforeEviction_data()
{
    QTest::addColumn<int>("bodySize");
    QTest::addColumn<int>("capacity");
    constexpr int kOversized = 64 * 1024 * 1024 + 1;
    QTest::newRow("oversized-header") << 3 << 6;
    QTest::newRow("oversized-body") << kOversized << kOversized;
    QTest::newRow("oversized-with-room") << kOversized << kOversized + 6;
}

void TestQCNetworkCache::testDiskCacheEncodingBeforeEviction()
{
    QFETCH(int, bodySize);
    QFETCH(int, capacity);
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(uniqueCacheDir(m_tempDir, QString::fromLatin1(QTest::currentDataTag())));
    cache.setMaxCacheSize(capacity);
    const auto oldKey = requestKeyFor(QUrl("https://example.test/old"));
    const auto newKey = requestKeyFor(QUrl("https://example.test/new"));
    cache.insert(oldKey, "abcdef", {});
    QCNetworkCacheMetadata meta;
    if (bodySize == 3) {
        meta.setHeader("X-Large", QByteArray(65537, 'v'));
    }
    cache.insert(newKey, QByteArray(bodySize, 'x'), meta);
    QVERIFY(!cache.lookup(newKey, QCNetworkCacheReadMode::AllowStale).hit());
    QCOMPARE(cache.lookup(oldKey, QCNetworkCacheReadMode::FreshOnly).body(), QByteArray("abcdef"));
    QCOMPARE(cache.cacheSize(), 6);
}

void TestQCNetworkCache::testDiskCacheShrinkingReplacement_data()
{
    QTest::addColumn<qint64>("capacity");
    QTest::newRow("max") << std::numeric_limits<qint64>::max();
    QTest::newRow("max-minus-one") << std::numeric_limits<qint64>::max() - 1;
}

void TestQCNetworkCache::testDiskCacheShrinkingReplacement()
{
    QFETCH(qint64, capacity);
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(uniqueCacheDir(m_tempDir, QString::fromLatin1(QTest::currentDataTag())));
    cache.setMaxCacheSize(capacity);
    const auto key   = requestKeyFor(QUrl("https://example.test/replace"));
    const auto other = requestKeyFor(QUrl("https://example.test/keep"));
    cache.insert(key, "ab", {});
    cache.insert(other, "keep", {});
    cache.insert(key, "a", {});
    QCOMPARE(cache.lookup(key, QCNetworkCacheReadMode::FreshOnly).body(), QByteArray("a"));
    QCOMPARE(cache.lookup(other, QCNetworkCacheReadMode::FreshOnly).body(), QByteArray("keep"));
    QCOMPARE(cache.cacheSize(), 5);
    cache.setMaxCacheSize(0);
    QCOMPARE(cache.cacheSize(), 0);
}

void TestQCNetworkCache::testDiskCacheSizeLimit()
{
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(m_tempDir.path());
    cache.setMaxCacheSize(100); // 100 字节

    QByteArray largeData(200, 'Y');
    QCNetworkCacheMetadata meta;

    cache.insert(requestKeyFor(QUrl("https://example.com/large")), largeData, meta);

    // 数据太大，不应该被缓存
    QCOMPARE(cache
                 .lookup(requestKeyFor(QUrl("https://example.com/large")),
                         QCNetworkCacheReadMode::FreshOnly)
                 .status(),
             QCNetworkCacheLookupStatus::Miss);
}

void TestQCNetworkCache::testDiskCacheLookupZeroByteEntry()
{
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(m_tempDir.path());

    const QUrl url(QStringLiteral("https://example.com/zero-disk"));
    QCNetworkCacheMetadata meta;
    meta.setUrl(url);
    meta.setExpirationDate(QDateTime::currentDateTime().addSecs(60));

    cache.insert(requestKeyFor(url), QByteArray(), meta);

    const auto result = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(result.status(), QCNetworkCacheLookupStatus::FreshHit);
    QVERIFY(result.body().isEmpty());
    QCOMPARE(result.metadata().url(), url);
}

void TestQCNetworkCache::testDiskCacheLookupHonorsReadModeForExpiredEntry()
{
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(uniqueCacheDir(m_tempDir, QStringLiteral("disk-lookup-expired")));

    const QUrl url(QStringLiteral("https://example.com/expired-disk-lookup"));
    const QByteArray body("expired disk body");
    cache.insert(requestKeyFor(url), body, metadataFor(url, -60));

    const auto stale = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale);
    QCOMPARE(stale.status(), QCNetworkCacheLookupStatus::StaleHit);
    QCOMPARE(stale.metadata().url(), url);
    QCOMPARE(stale.body(), body);
    QVERIFY(stale.hit());

    const auto fresh = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(fresh.status(), QCNetworkCacheLookupStatus::Miss);
    QVERIFY(!fresh.hit());
}

void TestQCNetworkCache::testDiskCacheLookupDistinguishesExpiredZeroByteHit()
{
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(uniqueCacheDir(m_tempDir, QStringLiteral("disk-lookup-zero")));

    const QUrl url(QStringLiteral("https://example.com/expired-disk-zero"));
    cache.insert(requestKeyFor(url), QByteArray(), metadataFor(url, -60));

    const auto result = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale);
    QCOMPARE(result.status(), QCNetworkCacheLookupStatus::StaleHit);
    QCOMPARE(result.metadata().url(), url);
    QVERIFY(result.body().isEmpty());
    QVERIFY(result.hit());
}

void TestQCNetworkCache::testDiskCacheLookupMissesWhenDataFileMissing()
{
    const QString cacheDir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-lookup-missing-data"));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(cacheDir);

    const QUrl url(QStringLiteral("https://example.com/expired-disk-missing-data"));
    cache.insert(requestKeyFor(url),
                 QByteArrayLiteral("metadata without body"),
                 metadataFor(url, -60));

    const auto dataFiles = QDir(cacheDir).entryList(QStringList{QStringLiteral("*.qce")},
                                                    QDir::Files);
    QCOMPARE(dataFiles.size(), 1);
    QVERIFY(QFile::remove(QDir(cacheDir).filePath(dataFiles.first())));

    const auto result = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale);
    QCOMPARE(result.status(), QCNetworkCacheLookupStatus::Miss);
    QVERIFY(!result.hit());
}

void TestQCNetworkCache::testDiskCacheSeparatesVaryAndAuthenticationPartition()
{
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(uniqueCacheDir(m_tempDir, QStringLiteral("disk-structured-key")));
    const QUrl url(QStringLiteral("https://example.com/private-catalog"));
    QCNetworkCacheMetadata meta = metadataFor(url, 60);
    meta.setVaryHeaderNames({QByteArrayLiteral("accept-language")});

    const auto tenantEnglish = requestKeyFor(url,
                                             HttpMethod::Get,
                                             {{QByteArrayLiteral("Accept-Language"),
                                               QByteArrayLiteral("en")}},
                                             QByteArrayLiteral("tenant-a"),
                                             true);
    const auto tenantFrench  = requestKeyFor(url,
                                             HttpMethod::Get,
                                             {{QByteArrayLiteral("Accept-Language"),
                                               QByteArrayLiteral("fr")}},
                                             QByteArrayLiteral("tenant-a"),
                                             true);
    const auto otherTenant   = requestKeyFor(url,
                                             HttpMethod::Get,
                                             {{QByteArrayLiteral("Accept-Language"),
                                               QByteArrayLiteral("en")}},
                                             QByteArrayLiteral("tenant-b"),
                                             true);

    cache.insert(tenantEnglish, QByteArrayLiteral("en-a"), meta);
    cache.insert(tenantFrench, QByteArrayLiteral("fr-a"), meta);
    cache.insert(otherTenant, QByteArrayLiteral("en-b"), meta);

    QCOMPARE(cache.lookup(tenantEnglish, QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("en-a"));
    QCOMPARE(cache.lookup(tenantFrench, QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("fr-a"));
    QCOMPARE(cache.lookup(otherTenant, QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("en-b"));
}

void TestQCNetworkCache::testDiskCachePrefersMostRecentMatchingResponseDate()
{
    const QString cacheDir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-vary-transition"));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(cacheDir);
    const QUrl url(QStringLiteral("https://example.com/vary-transition"));
    const QDateTime responseTime = QDateTime::currentDateTimeUtc();

    QCNetworkCacheMetadata genericMetadata = metadataFor(url, 60);
    genericMetadata.setHeader(QByteArrayLiteral("Date"),
                              responseTime.addSecs(-2).toString(Qt::RFC2822Date).toLatin1());
    cache.insert(requestKeyFor(url), QByteArrayLiteral("generic"), genericMetadata);

    const QStringList genericFiles = QDir(cacheDir).entryList({QStringLiteral("*.qce")},
                                                              QDir::Files);
    QCOMPARE(genericFiles.size(), 1);
    QFile genericFile(QDir(cacheDir).filePath(genericFiles.constFirst()));
    QVERIFY(genericFile.open(QIODevice::ReadWrite));
    QVERIFY(genericFile.setFileTime(QDateTime::fromString(QStringLiteral("2000-01-01T00:00:00Z"),
                                                          Qt::ISODate),
                                    QFileDevice::FileModificationTime));
    genericFile.close();

    QCNetworkCacheMetadata localizedMetadata = metadataFor(url, 60);
    localizedMetadata.setHeader(QByteArrayLiteral("Date"),
                                responseTime.addSecs(-1).toString(Qt::RFC2822Date).toLatin1());
    localizedMetadata.setVaryHeaderNames({QByteArrayLiteral("accept-language")});
    const auto englishKey = requestKeyFor(url,
                                          HttpMethod::Get,
                                          {{QByteArrayLiteral("accept-language"),
                                            QByteArrayLiteral("en")}});
    cache.insert(englishKey, QByteArrayLiteral("english"), localizedMetadata);

    QCOMPARE(cache.lookup(englishKey, QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("english"));
}

void TestQCNetworkCache::testDiskCacheStableDateTie_data()
{
    QTest::addColumn<bool>("sameCreationTime");
    QTest::newRow("newer-language") << false;
    QTest::newRow("identical-creation") << true;
}

void TestQCNetworkCache::testDiskCacheStableDateTie()
{
    QFETCH(bool, sameCreationTime);
    const auto dir = uniqueCacheDir(m_tempDir, QString::fromLatin1(QTest::currentDataTag()));
    const auto en  = requestKeyFor(QUrl("https://example.test/tie"),
                                   HttpMethod::Get,
                                   {{"Accept-Language", "en"}});
    auto fr        = en;
    fr.setRequestHeader("Accept-Language", "fr");
    const QList<RawHeaderPair> headers{{"Date", "Sun, 06 Nov 1994 08:49:37 GMT"}};
    writeV5Variant(dir, en, {}, headers, "generic");
    writeV5Variant(dir, en, {"accept-language"}, headers, "English", sameCreationTime ? 0 : 1000);
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(dir);
    const auto mode  = QCNetworkCacheReadMode::FreshOnly;
    const auto first = cache.lookup(en, mode).body();
    QVERIFY(first == "English" || (sameCreationTime && first == "generic"));
    QCOMPARE(cache.lookup(fr, mode).body(), QByteArray("generic"));
    // 强制两种 mtime 次序，避免文件系统时间粒度掩盖错误的排序依据。
    for (const auto &names : {QList<QByteArray>{}, QList<QByteArray>{"accept-language"}}) {
        QFile file(QDir(dir).filePath(Internal::cacheEntryId(en, names) + ".qce"));
        QVERIFY(file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly));
        QVERIFY(file.setFileTime(QDateTime::currentDateTimeUtc().addSecs(60),
                                 QFileDevice::FileModificationTime));
        file.close();
        QCOMPARE(cache.lookup(en, mode).body(), first);
    }
    QCNetworkDiskCache reopened;
    reopened.setCacheDirectory(dir);
    QCOMPARE(reopened.lookup(en, mode).body(), first);
}

void TestQCNetworkCache::testDiskCacheOldV5Dimensions_data()
{
    QTest::addColumn<QByteArray>("indexName");
    QTest::addColumn<QByteArray>("rawName");
    QTest::newRow("missing-language-index")
        << QByteArray("x-edition") << QByteArray("Accept-Language");
    QTest::newRow("ambiguous-range") << QByteArray("range") << QByteArray("Range");
}

void TestQCNetworkCache::testDiskCacheOldV5Dimensions()
{
    QFETCH(QByteArray, indexName);
    QFETCH(QByteArray, rawName);
    const auto dir   = uniqueCacheDir(m_tempDir, QString::fromLatin1(QTest::currentDataTag()));
    const auto key   = requestKeyFor(QUrl("https://example.test/legacy"));
    const auto other = requestKeyFor(QUrl("https://example.test/ordinary"));
    writeV5Variant(dir, key, {indexName}, {{"Vary", rawName}}, "old");
    writeV5Variant(dir, other, {"x-edition"}, {{"Vary", "X-Edition"}}, "keep");
    auto changed = key;
    changed.setRequestHeader(rawName, rawName == "Range" ? "bytes=1-2" : "en");
    const auto mode = QCNetworkCacheReadMode::AllowStale;
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(dir);
    QCOMPARE(cache.lookup(other, mode).body(), QByteArray("keep"));
    QVERIFY(!cache.lookup(key, mode).hit());
    QVERIFY(!cache.lookup(changed, mode).hit());

    QCNetworkCacheMetadata meta;
    meta.setRawHeaders({{"Vary", rawName}});
    cache.insert(changed, "new", meta);
    QCNetworkDiskCache reopened;
    reopened.setCacheDirectory(dir);
    QCOMPARE(reopened.lookup(changed, mode).body(), QByteArray("new"));
    QVERIFY(!reopened.lookup(key, mode).hit());
    QCOMPARE(reopened.lookup(other, mode).body(), QByteArray("keep"));
}

void TestQCNetworkCache::testDiskCacheRejectsSensitiveResponseMetadata()
{
    const QString cacheDir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-envelope"));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(cacheDir);
    const QUrl url(QStringLiteral("https://example.com/private"));
    const auto key              = requestKeyFor(url,
                                                HttpMethod::Get,
                                                {{QByteArrayLiteral("Authorization"),
                                                  QByteArrayLiteral("Bearer request-secret")}},
                                                QByteArrayLiteral("partition-secret"),
                                                true);
    QCNetworkCacheMetadata meta = metadataFor(url, 60);
    meta.setVaryHeaderNames({QByteArrayLiteral("authorization")});
    meta.setHeader(QByteArrayLiteral("Set-Cookie"), QByteArrayLiteral("session=response-secret"));

    cache.insert(key, QByteArrayLiteral("public-body"), meta);

    const QDir dir(cacheDir);
    const QStringList envelopes = dir.entryList({QStringLiteral("*.qce")}, QDir::Files);
    QVERIFY(envelopes.isEmpty());
    QVERIFY(
        dir.entryList({QStringLiteral("*.data"), QStringLiteral("*.meta")}, QDir::Files).isEmpty());
    QCOMPARE(cache.lookup(key, QCNetworkCacheReadMode::FreshOnly).status(),
             QCNetworkCacheLookupStatus::Miss);
    QCOMPARE(cache.cacheSize(), qint64(0));
}

void TestQCNetworkCache::testDiskCacheAtomicReplacementPreservesPreviousEntry()
{
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(uniqueCacheDir(m_tempDir, QStringLiteral("disk-atomic-replace")));
    const QUrl url(QStringLiteral("https://example.com/atomic"));
    const auto key  = requestKeyFor(url);
    const auto meta = metadataFor(url, 60);
    cache.insert(key, QByteArrayLiteral("old-body"), meta);

    qputenv("QCURL_TEST_DISK_CACHE_COMMIT_FAILURE", "1");
    cache.insert(key, QByteArrayLiteral("new-body"), meta);
    qunsetenv("QCURL_TEST_DISK_CACHE_COMMIT_FAILURE");

    const auto result = cache.lookup(key, QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(result.body(), QByteArrayLiteral("old-body"));
    QCOMPARE(cache.cacheSize(), qint64(QByteArrayLiteral("old-body").size()));
}

void TestQCNetworkCache::testDiskCacheCleansLegacyAndCorruptEntries()
{
    const QString cacheDir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-cleanup"));
    QFile legacyData(QDir(cacheDir).filePath(QStringLiteral("legacy.data")));
    QVERIFY(legacyData.open(QIODevice::WriteOnly));
    legacyData.write("legacy");
    legacyData.close();
    QFile legacyMeta(QDir(cacheDir).filePath(QStringLiteral("legacy.meta")));
    QVERIFY(legacyMeta.open(QIODevice::WriteOnly));
    legacyMeta.write("legacy");
    legacyMeta.close();
    QFile corrupt(QDir(cacheDir).filePath(QStringLiteral("corrupt.qce")));
    QVERIFY(corrupt.open(QIODevice::WriteOnly));
    corrupt.write("QCCH-truncated");
    corrupt.close();

    QCNetworkDiskCache cache;
    cache.setCacheDirectory(cacheDir);

    QCOMPARE(cache.cacheSize(), qint64(0));
    QVERIFY(!QFileInfo::exists(corrupt.fileName()));
    QVERIFY(legacyData.open(QIODevice::ReadOnly));
    QCOMPARE(legacyData.readAll(), QByteArray("legacy"));
    QVERIFY(legacyMeta.open(QIODevice::ReadOnly));
    QCOMPARE(legacyMeta.readAll(), QByteArray("legacy"));
}

void TestQCNetworkCache::testDiskCacheMixedCorruptionKeepsExactSize()
{
    const QString cacheDir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-mixed-corruption"));
    const QUrl url(QStringLiteral("https://example.com/valid-cache-entry"));
    const QByteArray body = QByteArrayLiteral("valid-body");

    {
        QCNetworkDiskCache cache;
        cache.setCacheDirectory(cacheDir);
        cache.insert(requestKeyFor(url), body, metadataFor(url, 60));
        QCOMPARE(cache.cacheSize(), qint64(body.size()));
    }

    QDir dir(cacheDir);
    const QStringList validFiles = dir.entryList({QStringLiteral("*.qce")}, QDir::Files);
    QCOMPARE(validFiles.size(), 1);
    QFile validFile(dir.filePath(validFiles.constFirst()));
    QVERIFY(validFile.open(QIODevice::ReadWrite));
    QVERIFY(validFile.setFileTime(QDateTime::fromString(QStringLiteral("2000-01-01T00:00:00Z"),
                                                        Qt::ISODate),
                                  QFileDevice::FileModificationTime));
    validFile.close();

    QFile corruptFile(dir.filePath(QStringLiteral("corrupt.qce")));
    QVERIFY(corruptFile.open(QIODevice::WriteOnly));
    QCOMPARE(corruptFile.write("QCCH-truncated"), qint64(14));
    corruptFile.close();

    QCNetworkDiskCache cache;
    cache.setCacheDirectory(cacheDir);
    QCOMPARE(cache.cacheSize(), qint64(body.size()));
    QCOMPARE(cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly).body(), body);
    QVERIFY(!QFileInfo::exists(corruptFile.fileName()));
}

void TestQCNetworkCache::testDiskCacheCorruptRemovalKeepsAccounting_data()
{
    QTest::addColumn<int>("operation");
    QTest::newRow("startup") << 0;
    QTest::newRow("lookup") << 1;
    QTest::newRow("clear") << 2;
}

void TestQCNetworkCache::testDiskCacheCorruptRemovalKeepsAccounting()
{
    QFETCH(int, operation);
    const auto dir = uniqueCacheDir(m_tempDir, QString::fromLatin1(QTest::currentDataTag()));
    const auto key = requestKeyFor(QUrl("https://example.test/corrupt-removal"));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(dir);
    cache.insert(key, "body", metadataFor(key.normalizedUrl(), 60));
    const auto entries = QDir(dir).entryList({QStringLiteral("*.qce")}, QDir::Files);
    QCOMPARE(entries.size(), 1);
    QFile file(QDir(dir).filePath(entries.constFirst()));
    QVERIFY(file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly));
    QVERIFY(file.seek(file.size() - 1));
    QCOMPARE(file.write("X", 1), qint64(1));
    file.close();
    qputenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME", entries.constFirst().toUtf8());
    const auto reset = qScopeGuard(
        [] { qunsetenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME"); });

    if (operation == 0) {
        cache.setCacheDirectory(dir);
    } else if (operation == 1) {
        QVERIFY(!cache.lookup(key, QCNetworkCacheReadMode::FreshOnly).hit());
    } else {
        const auto result = cache.clear();
        QCOMPARE(result.status(), QCNetworkCacheClearResult::Status::Failure);
        QCOMPARE(result.failedCount(), qint64(1));
        QCOMPARE(result.remainingBytes(), qint64(4));
    }
    QVERIFY(QFileInfo::exists(file.fileName()));
    QCOMPARE(cache.cacheSize(), qint64(4));
    qunsetenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME");
    QVERIFY(cache.clear().isSuccess());
    QCOMPARE(cache.cacheSize(), qint64(0));
    QVERIFY(!QFileInfo::exists(file.fileName()));
}

void TestQCNetworkCache::testDiskCacheLookupRefreshesLruOrder()
{
    const QString cacheDir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-lru-lookup"));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(cacheDir);
    cache.setMaxCacheSize(8);

    const QUrl firstUrl(QStringLiteral("https://example.com/lru-first"));
    const QUrl secondUrl(QStringLiteral("https://example.com/lru-second"));
    const QUrl thirdUrl(QStringLiteral("https://example.com/lru-third"));
    cache.insert(requestKeyFor(firstUrl), QByteArrayLiteral("aaaa"), metadataFor(firstUrl, 60));

    QDir dir(cacheDir);
    const QStringList firstFiles = dir.entryList({QStringLiteral("*.qce")}, QDir::Files);
    QCOMPARE(firstFiles.size(), 1);
    const QString firstPath = dir.filePath(firstFiles.constFirst());

    cache.insert(requestKeyFor(secondUrl), QByteArrayLiteral("bbbb"), metadataFor(secondUrl, 60));
    const QStringList bothFiles = dir.entryList({QStringLiteral("*.qce")}, QDir::Files);
    QCOMPARE(bothFiles.size(), 2);
    QString secondPath;
    for (const QString &file : bothFiles) {
        const QString path = dir.filePath(file);
        if (path != firstPath) {
            secondPath = path;
            break;
        }
    }
    QVERIFY(!secondPath.isEmpty());

    QFile firstFile(firstPath);
    QVERIFY(firstFile.open(QIODevice::ReadWrite));
    QVERIFY(firstFile.setFileTime(QDateTime::fromString(QStringLiteral("2000-01-01T00:00:00Z"),
                                                        Qt::ISODate),
                                  QFileDevice::FileModificationTime));
    firstFile.close();
    QFile secondFile(secondPath);
    QVERIFY(secondFile.open(QIODevice::ReadWrite));
    QVERIFY(secondFile.setFileTime(QDateTime::fromString(QStringLiteral("2010-01-01T00:00:00Z"),
                                                         Qt::ISODate),
                                   QFileDevice::FileModificationTime));
    secondFile.close();

    QCOMPARE(cache.lookup(requestKeyFor(firstUrl), QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("aaaa"));
    cache.insert(requestKeyFor(thirdUrl), QByteArrayLiteral("cccc"), metadataFor(thirdUrl, 60));

    QCOMPARE(cache.lookup(requestKeyFor(firstUrl), QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("aaaa"));
    QCOMPARE(cache.lookup(requestKeyFor(secondUrl), QCNetworkCacheReadMode::FreshOnly).status(),
             QCNetworkCacheLookupStatus::Miss);
    QCOMPARE(cache.lookup(requestKeyFor(thirdUrl), QCNetworkCacheReadMode::FreshOnly).body(),
             QByteArrayLiteral("cccc"));
}

void TestQCNetworkCache::testDiskCacheRejectsEmptyDirectory()
{
    QCNetworkDiskCache cache;
    const QString cacheDir = uniqueCacheDir(m_tempDir, QStringLiteral("non-empty-directory"));
    cache.setCacheDirectory(cacheDir);
    const QString previousDirectory = QDir::currentPath();
    const auto restoreDirectory     = qScopeGuard([previousDirectory] {
        if (!QDir::setCurrent(previousDirectory)) {
            qFatal("无法恢复测试工作目录");
        }
    });
    QVERIFY(QDir::setCurrent(m_tempDir.path()));
    QFile unrelated(QStringLiteral("current-directory.qce"));
    QVERIFY(unrelated.open(QIODevice::WriteOnly));
    QCOMPARE(unrelated.write("QCCH-truncated"), qint64(14));
    unrelated.close();

    cache.setCacheDirectory(QString());
    QVERIFY(QFileInfo::exists(unrelated.fileName()));
    QCOMPARE(cache.cacheDirectory(), cacheDir);
    QCOMPARE(cache.cacheSize(), qint64(0));
    QVERIFY(cache.clear().isSuccess());
    QVERIFY(QFileInfo::exists(unrelated.fileName()));
}

void TestQCNetworkCache::testDiskCacheLookupTimestamp_data()
{
    QTest::addColumn<bool>("writable");
    QTest::newRow("refreshes-existing") << true;
    QTest::newRow("rejects-unwritable") << false;
}

void TestQCNetworkCache::testDiskCacheLookupTimestamp()
{
    QFETCH(bool, writable);
    const QString cacheDir = uniqueCacheDir(m_tempDir, QString::fromLatin1(QTest::currentDataTag()));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(cacheDir);
    const auto key = requestKeyFor(QUrl("https://example.test/timestamp"));
    cache.insert(key, "body", metadataFor(key.normalizedUrl(), 60));
    const auto entries = QDir(cacheDir).entryList({QStringLiteral("*.qce")}, QDir::Files);
    QCOMPARE(entries.size(), 1);
    const QString path = QDir(cacheDir).filePath(entries.constFirst());
    const auto oldTime = QDateTime::fromString(QStringLiteral("2000-01-01T00:00:00Z"), Qt::ISODate);
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly));
    QVERIFY(file.setFileTime(oldTime, QFileDevice::FileModificationTime));
    file.close();
    const auto permissions        = file.permissions();
    const auto restorePermissions = qScopeGuard([path, permissions] {
        if (!QFile::setPermissions(path, permissions)) {
            qFatal("无法恢复测试文件权限");
        }
    });
    if (!writable) {
        QVERIFY(file.setPermissions(QFileDevice::ReadOwner));
    }
    const auto result = cache.lookup(key, QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(result.hit(), writable);
    QCOMPARE(QFileInfo(path).lastModified() > oldTime, writable);
    QCOMPARE(cache.cacheSize(), qint64(4));
}

void TestQCNetworkCache::testDiskCacheEnvelopeRejectsMalformedLengths()
{
    const QString cacheDir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-envelope-bounds"));
    const QUrl url(QStringLiteral("https://example.com/hostile-envelope"));
    const auto key           = requestKeyFor(url);
    const QByteArray primary = Internal::cachePrimaryDigest(key);
    const QByteArray variant = Internal::cacheVariantDigest(key, {});

    const QList<QByteArray> hostileEntries{
        envelopeFor({}, 3),
        envelopeFor({}, 99),
        envelopeFor({}, 5, std::numeric_limits<quint64>::max()),
        envelopeFor(QByteArray(31, '\0')),
        envelopeFor(minimalPayload(primary, variant, 0, 65536)),
        envelopeFor(minimalPayload(primary, variant, 256 * 1024 * 1024ULL)),
    };

    for (qsizetype index = 0; index < hostileEntries.size(); ++index) {
        const QString path = QDir(cacheDir).filePath(
            QStringLiteral("%1-hostile-%2.qce").arg(QString::fromLatin1(primary.toHex())).arg(index));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(hostileEntries.at(index)), qint64(hostileEntries.at(index).size()));
    }

    QCNetworkDiskCache cache;
    cache.setCacheDirectory(cacheDir);
    QCOMPARE(cache.lookup(key, QCNetworkCacheReadMode::FreshOnly).status(),
             QCNetworkCacheLookupStatus::Miss);
    QCOMPARE(cache.cacheSize(), qint64(0));
    QVERIFY(QDir(cacheDir).entryList({QStringLiteral("*.qce")}, QDir::Files).isEmpty());
}

void TestQCNetworkCache::testDiskCacheRejectsV4AndSeparatesDecoding()
{
    const auto dir = uniqueCacheDir(m_tempDir, QStringLiteral("disk-decoding-version"));
    auto wire      = requestKeyFor(QUrl("https://example.com/encoded"),
                                   HttpMethod::Get,
                                   {{"accept-language", "en"}},
                                   "tenant",
                                   true);
    auto decoded   = wire;
    decoded.setResponseBodyDecodingEnabled(true);
    auto meta = metadataFor(wire.normalizedUrl(), 60);
    meta.setVaryHeaderNames({"accept-language"});
    {
        QCNetworkDiskCache cache;
        cache.setCacheDirectory(dir);
        cache.insert(wire, "encoded", meta);
        cache.insert(decoded, "decoded", meta);
    }
    const auto oldPath = QDir(dir).filePath(Internal::cacheEntryId(wire, meta.varyHeaderNames())
                                            + ".qce");
    QFile old(oldPath);
    QVERIFY(old.open(QIODevice::ReadWrite));
    auto bytes = old.readAll();
    writeU16At(bytes, 4, 4);
    QVERIFY(old.seek(0));
    QCOMPARE(old.write(bytes), bytes.size());
    old.close();
    QFile unrelated(QDir(dir).filePath("notes.qce"));
    QVERIFY(unrelated.open(QIODevice::WriteOnly));
    QCOMPARE(unrelated.write("not a cache"), 11);
    unrelated.close();
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(dir);
    QVERIFY(!cache.lookup(wire, QCNetworkCacheReadMode::FreshOnly).hit());
    QCOMPARE(cache.lookup(decoded, QCNetworkCacheReadMode::FreshOnly).body(), QByteArray("decoded"));
    QVERIFY(!QFileInfo::exists(oldPath));
    cache.insert(wire, "encoded", meta);
    QCOMPARE(cache.lookup(wire, QCNetworkCacheReadMode::FreshOnly).body(), QByteArray("encoded"));
    auto french = decoded;
    french.setRequestHeader("accept-language", "fr");
    QVERIFY(!cache.lookup(french, QCNetworkCacheReadMode::FreshOnly).hit());
    auto otherTenant = decoded;
    otherTenant.setCachePartitionKey("other");
    QVERIFY(!cache.lookup(otherTenant, QCNetworkCacheReadMode::FreshOnly).hit());
    QVERIFY(cache.clear().isSuccess());
    QVERIFY(unrelated.open(QIODevice::ReadOnly));
    QCOMPARE(unrelated.readAll(), QByteArray("not a cache"));
}

void TestQCNetworkCache::testMemoryCacheEmptyEntriesRespectCapacity()
{
    QCNetworkMemoryCache cache;
    const QUrl url(QStringLiteral("https://example.com/empty"));
    const auto key  = requestKeyFor(url);
    const auto meta = metadataFor(url, 60);
    cache.setMaxCacheSize(8);
    cache.insert(key, {}, meta);
    QVERIFY(cache.lookup(key, QCNetworkCacheReadMode::FreshOnly).hit());
    cache.setMaxCacheSize(0);
    QVERIFY(!cache.lookup(key, QCNetworkCacheReadMode::FreshOnly).hit());
    for (int i = 0; i < 5000; ++i) {
        cache.insert(requestKeyFor(QUrl(url.toString() + QString::number(i))), {}, meta);
    }
    QVERIFY(!cache
                 .lookup(requestKeyFor(QUrl(url.toString() + "4999")),
                         QCNetworkCacheReadMode::FreshOnly)
                 .hit());
    cache.setMaxCacheSize(8);
    for (int i = 0; i < 4096; ++i) {
        cache.insert(requestKeyFor(QUrl(url.toString() + QString::number(i))), {}, meta);
    }
    const auto oldest = requestKeyFor(QUrl(url.toString() + "0"));
    QVERIFY(cache.lookup(oldest, QCNetworkCacheReadMode::FreshOnly).hit());
    cache.insert(key, {}, meta);
    QVERIFY(cache.lookup(oldest, QCNetworkCacheReadMode::FreshOnly).hit());
    QVERIFY(
        !cache.lookup(requestKeyFor(QUrl(url.toString() + "1")), QCNetworkCacheReadMode::FreshOnly)
             .hit());
    QCOMPARE(cache.cacheSize(), 0);
}

void TestQCNetworkCache::testDiskCacheRemoveFailureKeepsAccounting()
{
    const auto dir = uniqueCacheDir(m_tempDir, QStringLiteral("remove-failure"));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(dir);
    auto key  = requestKeyFor(QUrl(QStringLiteral("https://example.com/remove")));
    auto meta = metadataFor(key.normalizedUrl(), 60);
    cache.insert(key, "1234", meta);
    const auto file = QDir(dir).entryList({"*.qce"}, QDir::Files).constFirst();
    meta.setVaryHeaderNames({"accept-language"});
    cache.insert(key, "12345678", meta);
    qputenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME", file.toUtf8());
    const auto reset = qScopeGuard(
        [] { qunsetenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME"); });
    QVERIFY(!cache.remove(key));
    QCOMPARE(cache.cacheSize(), 4);
    QVERIFY(QFileInfo::exists(QDir(dir).filePath(file)));
    qunsetenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME");
    QVERIFY(cache.remove(key));
    QCOMPARE(cache.cacheSize(), 0);
    QVERIFY(!cache.remove(key));
}

void TestQCNetworkCache::testDiskCacheFailedEvictionRejectsInsertion()
{
    const auto dir = uniqueCacheDir(m_tempDir, QStringLiteral("eviction-failure"));
    QCNetworkDiskCache cache;
    cache.setCacheDirectory(dir);
    cache.setMaxCacheSize(8);
    const auto a = requestKeyFor(QUrl(QStringLiteral("https://example.com/a")));
    const auto b = requestKeyFor(QUrl(QStringLiteral("https://example.com/b")));
    cache.insert(a, "12345678", metadataFor(a.normalizedUrl(), 60));
    const auto file = QDir(dir).entryList({"*.qce"}, QDir::Files).constFirst();
    qputenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME", file.toUtf8());
    const auto reset = qScopeGuard(
        [] { qunsetenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME"); });
    cache.insert(b, "abcdefgh", metadataFor(b.normalizedUrl(), 60));
    QCOMPARE(cache.cacheSize(), 8);
    QVERIFY(!cache.lookup(b, QCNetworkCacheReadMode::FreshOnly).hit());
    QCOMPARE(QDir(dir).entryList({"*.qce"}, QDir::Files).size(), 1);
    qunsetenv("QCURL_TEST_DISK_CACHE_REMOVE_FAILURE_BASENAME");
    cache.insert(b, "abcdefgh", metadataFor(b.normalizedUrl(), 60));
    QCOMPARE(cache.lookup(b, QCNetworkCacheReadMode::FreshOnly).body(), QByteArray("abcdefgh"));
    QVERIFY(!cache.lookup(a, QCNetworkCacheReadMode::FreshOnly).hit());
}

void TestQCNetworkCache::testDiskCacheMetadataBudget_data()
{
    QTest::addColumn<int>("metadataBytes");
    QTest::newRow("near-limit") << (1024 * 1024 - 7);
    QTest::newRow("at-limit") << (1024 * 1024);
    QTest::newRow("over-limit") << (1024 * 1024 + 1);
}

void TestQCNetworkCache::testDiskCacheMetadataBudget()
{
    QFETCH(int, metadataBytes);
    const auto dir = uniqueCacheDir(m_tempDir, QString::fromLatin1(QTest::currentDataTag()));
    const auto key = requestKeyFor(QUrl("https://example.com/budget"));
    auto meta      = metadataFor(key.normalizedUrl(), 60);
    // Fixed metadata: two digests, counts/URL, seven i64 values and status.
    int remaining = metadataBytes - (136 + key.normalizedUrl().toEncoded().size());
    QList<RawHeaderPair> headers;
    while (remaining > 0) {
        const int valueSize = qMin(60000, remaining - 9);
        QVERIFY(valueSize >= 0);
        headers.append({"x", QByteArray(valueSize, 'v')});
        remaining -= 9 + valueSize;
    }
    meta.setRawHeaders(headers);
    {
        QCNetworkDiskCache cache;
        cache.setCacheDirectory(dir);
        cache.insert(key, "body", meta);
    }
    QCNetworkDiskCache reopened;
    reopened.setCacheDirectory(dir);
    const auto result = reopened.lookup(key, QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(result.hit(), metadataBytes <= 1024 * 1024);
    if (result.hit()) {
        QCOMPARE(result.body(), QByteArray("body"));
        QCOMPARE(result.metadata().rawHeaders(), headers);
    }
}

void TestQCNetworkCache::testManagerUsesExplicitDiskCacheInjection()
{
    QCNetworkAccessManager manager;

    auto *diskCache = new QCNetworkDiskCache(&manager);
    diskCache->setCacheDirectory(uniqueCacheDir(m_tempDir, QStringLiteral("explicit-disk")));
    diskCache->setMaxCacheSize(1024 * 1024);

    manager.setCache(diskCache);
    QCOMPARE(manager.cache(), diskCache);
    QCOMPARE(diskCache->maxCacheSize(), qint64(1024 * 1024));

    auto *memoryCache = new QCNetworkMemoryCache(&manager);
    QPointer<QObject> diskGuard(diskCache);
    manager.setCache(memoryCache);

    QCOMPARE(manager.cache(), memoryCache);
    QVERIFY(!diskGuard.isNull());
}

void TestQCNetworkCache::testManagerCachePointerClearsOnDestruction()
{
    QCNetworkAccessManager manager;
    auto *cache = new QCNetworkMemoryCache;

    manager.setCache(cache);
    QCOMPARE(manager.cache(), cache);

    delete cache;
    QCOMPARE(manager.cache(), nullptr);
}

void TestQCNetworkCache::testCustomCacheSubclassCanImplementLookupOnly()
{
    LookupOnlyCache cache;

    const auto result = cache.lookup(requestKeyFor(
                                         QUrl(QStringLiteral("https://example.com/custom-cache"))),
                                     QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(result.status(), QCNetworkCacheLookupStatus::Miss);
}

// ============================================================================
// HTTP 缓存头解析测试
// ============================================================================

void TestQCNetworkCache::testCacheControlMaxAge()
{
    const QList<RawHeaderPair> headers{
        qMakePair(QByteArrayLiteral("Cache-Control"), QByteArrayLiteral("max-age=3600")),
    };

    const QDateTime expiration = QCNetworkCache::parseExpirationDate(headers);
    QVERIFY(expiration.isValid());

    // 应该在未来约 1 小时
    qint64 secondsToExpire = QDateTime::currentDateTime().secsTo(expiration);
    QVERIFY(secondsToExpire > 3500 && secondsToExpire < 3700);
}

void TestQCNetworkCache::testCacheControlNoStore()
{
    const QList<RawHeaderPair> headers{
        qMakePair(QByteArrayLiteral("Cache-Control"), QByteArrayLiteral("no-store")),
    };

    QVERIFY(!QCNetworkCache::isCacheable(headers));
}

void TestQCNetworkCache::testCacheControlNoCacheAndMaxAgeZeroAreStoredStale()
{
    const QList<RawHeaderPair> noCacheHeaders{
        qMakePair(QByteArrayLiteral("cAcHe-CoNtRoL"), QByteArrayLiteral("no-cache")),
    };
    QVERIFY(QCNetworkCache::isCacheable(noCacheHeaders));

    const QList<RawHeaderPair> maxAgeHeaders{
        qMakePair(QByteArrayLiteral("CACHE-CONTROL"), QByteArrayLiteral("public, max-age=0")),
    };
    const QDateTime expiration = QCNetworkCache::parseExpirationDate(maxAgeHeaders);
    QVERIFY(expiration.isValid());
    QVERIFY(expiration <= QDateTime::currentDateTime().addSecs(1));
}

void TestQCNetworkCache::testVaryStarIsNotCacheable()
{
    const QList<RawHeaderPair> headers{
        qMakePair(QByteArrayLiteral("VaRy"), QByteArrayLiteral("*")),
    };

    QVERIFY(!QCNetworkCache::isCacheable(headers));
}

void TestQCNetworkCache::testRawCacheControlCombinesMixedCaseLines()
{
    const QList<RawHeaderPair> headers{
        qMakePair(QByteArrayLiteral("Cache-Control"), QByteArrayLiteral("public, no-store")),
        qMakePair(QByteArrayLiteral("cAcHe-CoNtRoL"), QByteArrayLiteral("max-age=3600")),
    };

    QVERIFY(!QCNetworkCache::isCacheable(headers));
}

void TestQCNetworkCache::testRawVaryCombinesMixedCaseLines()
{
    QList<RawHeaderPair> headers{
        qMakePair(QByteArrayLiteral("Vary"), QByteArrayLiteral("Accept-Language")),
        qMakePair(QByteArrayLiteral("vArY"), QByteArrayLiteral("Accept-Encoding, User-Agent")),
    };

    QCOMPARE(QCNetworkCache::varyHeaderNames(headers),
             QList<QByteArray>({QByteArrayLiteral("accept-encoding"),
                                QByteArrayLiteral("accept-language"),
                                QByteArrayLiteral("user-agent")}));
    QVERIFY(QCNetworkCache::isCacheable(headers));

    headers.append(qMakePair(QByteArrayLiteral("VARY"), QByteArrayLiteral("*")));
    QVERIFY(!QCNetworkCache::isCacheable(headers));
}

void TestQCNetworkCache::testRawSetCookieIsNeverCacheableOrFresh_data()
{
    QTest::addColumn<QByteArray>("name");
    QTest::newRow("set-cookie") << QByteArray("Set-Cookie");
    QTest::newRow("padded-set-cookie") << QByteArray(" Set-Cookie ");
    QTest::newRow("padded-authorization") << QByteArray("\tAuthorization ");
    QTest::newRow("padded-proxy-authorization") << QByteArray(" Proxy-Authorization\t");
    QTest::newRow("padded-set-cookie2") << QByteArray(" Set-Cookie2 ");
}

void TestQCNetworkCache::testRawSetCookieIsNeverCacheableOrFresh()
{
    QFETCH(QByteArray, name);
    const QList<RawHeaderPair> headers{
        qMakePair(QByteArrayLiteral("Cache-Control"), QByteArrayLiteral("public, max-age=3600")),
        qMakePair(name, QByteArrayLiteral("a=1; HttpOnly")),
        qMakePair(name.toLower(), QByteArrayLiteral("b=2; Secure")),
    };
    QVERIFY(!QCNetworkCache::isCacheable(headers));

    QCNetworkCacheMetadata metadata;
    metadata.setRawHeaders(headers);
    metadata.setExpirationDate(QDateTime::currentDateTimeUtc().addSecs(3600));
    QVERIFY(!metadata.isValid());
}

void TestQCNetworkCache::testStandardHttpDateWithGmtZoneIsCacheable()
{
    const QList<RawHeaderPair> headers{
        qMakePair(QByteArrayLiteral("Date"), QByteArrayLiteral("Fri, 31 Jul 2026 14:47:56 GMT")),
    };

    QVERIFY(QCNetworkCache::isCacheable(headers));
}

void TestQCNetworkCache::testConflictingOrInvalidDateAgeIsNotCacheable()
{
    const QByteArray date = QDateTime::currentDateTimeUtc().toString(Qt::RFC2822Date).toLatin1();
    const QList<RawHeaderPair> duplicateDate{
        qMakePair(QByteArrayLiteral("Date"), date),
        qMakePair(QByteArrayLiteral("dAtE"), date),
    };
    QVERIFY(!QCNetworkCache::isCacheable(duplicateDate));

    const QList<RawHeaderPair> duplicateAge{
        qMakePair(QByteArrayLiteral("Age"), QByteArrayLiteral("1")),
        qMakePair(QByteArrayLiteral("aGe"), QByteArrayLiteral("2")),
    };
    QVERIFY(!QCNetworkCache::isCacheable(duplicateAge));

    const QList<RawHeaderPair> invalidAge{
        qMakePair(QByteArrayLiteral("Age"), QByteArrayLiteral("-1")),
    };
    QVERIFY(!QCNetworkCache::isCacheable(invalidAge));
}

void TestQCNetworkCache::testAgeInt64MaxUsesSaturatedFreshnessArithmetic()
{
    const QList<RawHeaderPair> headers{
        qMakePair(QByteArrayLiteral("Cache-Control"), QByteArrayLiteral("max-age=60")),
        qMakePair(QByteArrayLiteral("Age"), QByteArray::number(std::numeric_limits<qint64>::max())),
    };
    QVERIFY(QCNetworkCache::isCacheable(headers));

    QCNetworkCacheMetadata metadata;
    metadata.setRawHeaders(headers);
    metadata.setCorrectedInitialAgeSeconds(std::numeric_limits<qint64>::max());
    metadata.setResponseTime(QDateTime::currentDateTimeUtc().addSecs(-1));
    metadata.setExpirationDate(QDateTime::currentDateTimeUtc());
    QCOMPARE(metadata.currentAgeSeconds(), std::numeric_limits<qint64>::max());
    QVERIFY(!metadata.isValid());
}

void TestQCNetworkCache::testExpiresHeader()
{
    const QDateTime futureDate = QDateTime::currentDateTime().addSecs(7200);
    const QList<RawHeaderPair> headers{
        qMakePair(QByteArrayLiteral("Expires"), futureDate.toString(Qt::RFC2822Date).toLatin1()),
    };

    const QDateTime expiration = QCNetworkCache::parseExpirationDate(headers);
    QVERIFY(expiration.isValid());

    qint64 diff = expiration.secsTo(futureDate);
    QVERIFY(qAbs(diff) < 5); // 允许 5 秒误差
}

void TestQCNetworkCache::testHttpDateFormats_data()
{
    QTest::addColumn<QByteArray>("date");
    QTest::addColumn<QByteArray>("expires");
    QTest::newRow("IMF-fixdate") << QByteArray("Sun, 06 Nov 1994 08:49:37 GMT")
                                 << QByteArray("Sun, 06 Nov 1994 08:50:37 GMT");
    QTest::newRow("RFC850") << QByteArray("Sunday, 06-Nov-94 08:49:37 GMT")
                            << QByteArray("Sunday, 06-Nov-94 08:50:37 GMT");
    QTest::newRow("asctime") << QByteArray("Sun Nov  6 08:49:37 1994")
                             << QByteArray("Sun Nov  6 08:50:37 1994");
}

void TestQCNetworkCache::testHttpDateFormats()
{
    QFETCH(QByteArray, date);
    QFETCH(QByteArray, expires);
    const auto previousLocale = QLocale();
    const auto restoreLocale  = qScopeGuard(
        [previousLocale]() { QLocale::setDefault(previousLocale); });
    QLocale::setDefault(QLocale(QLocale::German, QLocale::Germany));
    const auto received = QDateTime::fromString(QStringLiteral("1994-11-06T08:49:37Z"), Qt::ISODate);
    QCOMPARE(Internal::parseHttpDate(date, received), received);
    QCOMPARE(Internal::parseHttpDate(date, received).timeSpec(), Qt::UTC);
    const QList<RawHeaderPair> headers{{"Date", date}, {"Expires", expires}};
    QVERIFY(QCNetworkCache::isCacheable(headers));
    const auto meta = Internal::buildCacheMetadata(requestKeyFor(QUrl("http://example.test/")),
                                                   200,
                                                   headers,
                                                   0,
                                                   received);
    QCOMPARE(meta.correctedInitialAgeSeconds(), qint64(0));
    QCOMPARE(meta.expirationDate(), received.addSecs(60));
}

void TestQCNetworkCache::testRfc850CenturyWindow()
{
    const auto now = QDateTime::fromString(QStringLiteral("2026-11-06T08:49:37Z"), Qt::ISODate);
    QCOMPARE(Internal::parseHttpDate("Friday, 06-Nov-76 08:49:37 GMT", now), now.addYears(50));
    QCOMPARE(Internal::parseHttpDate("Friday, 06-Nov-76 08:49:38 GMT", now),
             now.addYears(-50).addSecs(1));
    const auto lateCentury = now.addYears(73);
    QCOMPARE(Internal::parseHttpDate("Saturday, 06-Nov-00 08:49:37 GMT", lateCentury).date(),
             QDate(2100, 11, 6));
    QVERIFY(!Internal::parseHttpDate("Sunday, 31-Feb-94 08:49:37 GMT", now).isValid());
}

void TestQCNetworkCache::testHttpDateRejectsInvalid_data()
{
    QTest::addColumn<QByteArray>("date");
    QTest::newRow("invalid-day") << QByteArray("Sun, 31 Nov 1994 08:49:37 GMT");
    QTest::newRow("invalid-month") << QByteArray("Sun, 06 Xyz 1994 08:49:37 GMT");
    QTest::newRow("RFC850-invalid-time") << QByteArray("Sunday, 06-Nov-94 25:49:37 GMT");
    QTest::newRow("RFC850-invalid-weekday") << QByteArray("Sundog, 06-Nov-94 08:49:37 GMT");
    QTest::newRow("asctime-invalid-day") << QByteArray("Sun Nov 32 08:49:37 1994");
    QTest::newRow("empty") << QByteArray();
}

void TestQCNetworkCache::testHttpDateRejectsInvalid()
{
    QFETCH(QByteArray, date);
    QVERIFY(!Internal::parseHttpDate(date).isValid());
    QVERIFY(!QCNetworkCache::isCacheable({{"Date", date}}));
    QVERIFY(!QCNetworkCache::isCacheable({{"Expires", date}}));
}

void TestQCNetworkCache::testRevalidatedAgeUsesValidationExchange_data()
{
    QTest::addColumn<QByteArray>("age");
    QTest::addColumn<QByteArray>("date");
    QTest::addColumn<qint64>("expectedAge");
    const QByteArray currentDate("Fri, 06 Nov 2026 08:49:37 GMT");
    QTest::newRow("omitted") << QByteArray() << currentDate << qint64(2);
    QTest::newRow("zero") << QByteArray("0") << currentDate << qint64(2);
    QTest::newRow("positive") << QByteArray("17") << currentDate << qint64(19);
    QTest::newRow("apparent-age") << QByteArray("17") << QByteArray("Fri, 06 Nov 2026 08:49:15 GMT")
                                  << qint64(22);
    QTest::newRow("no-Date-no-Age") << QByteArray() << QByteArray() << qint64(2);
}

void TestQCNetworkCache::testRevalidatedAgeUsesValidationExchange()
{
    QFETCH(QByteArray, age);
    QFETCH(QByteArray, date);
    QFETCH(qint64, expectedAge);
    const auto time = QDateTime::fromString(QStringLiteral("2026-11-06T08:49:37Z"), Qt::ISODate);
    const auto key  = requestKeyFor(QUrl("http://example.test/revalidate-age"));
    const QList<RawHeaderPair> oldHeaders{{"Date", "Sun, 06 Nov 1994 08:49:37 GMT"},
                                          {"Age", "120"},
                                          {"Cache-Control", "max-age=60"},
                                          {"ETag", "\"v1\""}};
    const auto old = Internal::buildCacheMetadata(key, 200, oldHeaders, 0, time.addSecs(-10));
    QList<RawHeaderPair> validationHeaders;
    if (!date.isEmpty()) {
        validationHeaders.append({"Date", date});
    }
    if (!age.isEmpty()) {
        validationHeaders.append({"aGe", age});
    }
    const auto meta = Internal::buildRevalidatedCacheMetadata(key,
                                                              old,
                                                              validationHeaders,
                                                              2000,
                                                              time);
    QCOMPARE(meta.correctedInitialAgeSeconds(), expectedAge);
    QCOMPARE(meta.responseTime(), time);
    QCOMPARE(meta.requestTime(), time.addSecs(-2));
    QCOMPARE(meta.responseTime().secsTo(meta.expirationDate()), 60 - expectedAge);
    QCOMPARE(meta.headers().value("etag"), QByteArray("\"v1\""));
    QCOMPARE(meta.headers().value("age"), age);
    auto resident       = meta;
    const auto storedAt = QDateTime::currentDateTimeUtc().addSecs(-9);
    resident.setResponseTime(storedAt);
    QVERIFY(resident.currentAgeSeconds() >= expectedAge + 9);
    QCOMPARE(resident.correctedInitialAgeSeconds(), expectedAge);
}

QTEST_MAIN(TestQCNetworkCache)
#include "tst_QCNetworkCache.moc"
