/**
 * @file tst_QCNetworkCacheIntegration.cpp
 * @brief 覆盖缓存策略、命中路径和边界条件的集成语义。
 *
 * 该套件验证自动缓存读写、五类策略、信号顺序和过期/no-cache 等边界。
 */

#include "QCCookie.h"
#include "QCNetworkAccessManager.h"
#include "QCNetworkCache.h"
#include "QCNetworkCachePolicy.h"
#include "QCNetworkCacheRequestKey.h"
#include "QCNetworkDiskCache.h"
#include "QCNetworkError.h"
#include "QCNetworkMemoryCache.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "private/QCHttpDate_p.h"
#include "private/QCNetworkCacheIntegration_p.h"
#include "private/QCNetworkRetryPolicy_p.h"
#include "qcnetwork_retry_policy_test_helper.h"
#include "qcurl_http_script_server.h"
#include "test_httpbin_env.h"

#include <QCoreApplication>
#include <QEvent>
#include <QEventLoop>
#include <QHash>
#include <QHostAddress>
#include <QPointer>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QTimer>
#include <QVector>
#include <QtTest/QtTest>

#include <limits>

using namespace QCurl;

namespace {

QCNetworkCacheRequestKey requestKeyFor(const QCNetworkRequest &request,
                                       HttpMethod method = HttpMethod::Get)
{
    QCNetworkCacheRequestKey key(method, request.url());
    for (const auto &[name, value] : request.rawHeaders()) {
        key.setRequestHeader(name, value);
    }
    key.setCachePartitionKey(request.cachePartitionKey());
    return key;
}

QCNetworkCacheRequestKey requestKeyFor(const QUrl &url)
{
    return QCNetworkCacheRequestKey(HttpMethod::Get, url);
}

QCNetworkCacheMetadata englishMetadata(const QCNetworkCacheRequestKey &key, bool stale)
{
    return Internal::buildCacheMetadata(key,
                                        200,
                                        {{"Cache-Control", "max-age=60"},
                                         {"ETag", "\"one\""},
                                         {"Last-Modified", "Sun, 06 Nov 1994 08:49:37 GMT"},
                                         {"Content-Length", "7"},
                                         {"Age", stale ? "120" : "0"}});
}

QList<RawHeaderPair> wireConditions(const QByteArray &request)
{
    QList<RawHeaderPair> conditions;
    for (const auto &line : request.split('\n')) {
        if (line.toLower().startsWith("if-")) {
            const auto colon = line.indexOf(':');
            conditions.append({line.left(colon).toLower(), line.mid(colon + 1).trimmed()});
        }
    }
    return conditions;
}

QList<QByteArray> wireHeaderValues(const QByteArray &request, QByteArrayView wantedName)
{
    QList<QByteArray> values;
    for (const auto &line : request.split('\n')) {
        const auto colon = line.indexOf(':');
        if (colon >= 0
            && QByteArrayView(line.first(colon).trimmed()).compare(wantedName, Qt::CaseInsensitive)
                   == 0) {
            values.append(line.mid(colon + 1).trimmed());
        }
    }
    return values;
}

class CacheContractServer final : public QObject
{
    Q_OBJECT

public:
    explicit CacheContractServer(QObject *parent = nullptr)
        : QObject(parent)
    {
        connect(&m_server, &QTcpServer::newConnection, this, [this]() {
            while (m_server.hasPendingConnections()) {
                QTcpSocket *socket = m_server.nextPendingConnection();
                if (!socket) {
                    continue;
                }
                socket->setParent(this);
                m_buffers.insert(socket, {});
                const QPointer<QTcpSocket> safeSocket(socket);
                connect(socket, &QTcpSocket::readyRead, this, [this, safeSocket]() {
                    if (safeSocket) {
                        readRequest(safeSocket.data());
                    }
                });
                connect(socket, &QTcpSocket::disconnected, this, [this, safeSocket]() {
                    if (safeSocket) {
                        m_buffers.remove(safeSocket.data());
                        safeSocket->deleteLater();
                    }
                });
            }
        });
    }

    bool start() { return m_server.listen(QHostAddress::LocalHost, 0); }

    QUrl url(const QString &path) const
    {
        return QUrl(QStringLiteral("http://127.0.0.1:%1%2").arg(m_server.serverPort()).arg(path));
    }

    static QByteArray gzipBody()
    {
        return QByteArray::fromHex("1f8b08000000000002ff4b4e4cce48d54dca4fa90400ca46fbef0a000000");
    }

    int requestCount() const { return m_requests.size(); }

    int lastResponseStatus() const { return m_lastResponseStatus; }

    QByteArray lastIfNoneMatch() const
    {
        return m_requests.constLast().headers.value("if-none-match");
    }

    QList<QByteArray> lastCookieLines() const
    {
        return m_requests.isEmpty() ? QList<QByteArray>() : m_requests.constLast().cookieLines;
    }

    void setHeadMismatchNoStore(bool noStore) { m_headMismatchNoStore = noStore; }

private:
    struct Request
    {
        QByteArray method;
        QByteArray path;
        QMap<QByteArray, QByteArray> headers;
        QList<QByteArray> cookieLines;
    };

    static QByteArray routeOf(QByteArray target)
    {
        const int queryStart = target.indexOf('?');
        if (queryStart >= 0) {
            target.truncate(queryStart);
        }
        return target;
    }

    void readRequest(QTcpSocket *socket)
    {
        QByteArray &buffer = m_buffers[socket];
        buffer.append(socket->readAll());

        const int headerEnd = buffer.indexOf(QByteArrayLiteral("\r\n\r\n"));
        if (headerEnd < 0) {
            return;
        }

        const QList<QByteArray> lines = buffer.left(headerEnd).split('\n');
        if (lines.isEmpty()) {
            return;
        }

        const QList<QByteArray> requestLine = lines.constFirst().trimmed().split(' ');
        if (requestLine.size() < 2) {
            return;
        }

        Request request;
        request.method       = requestLine.at(0);
        request.path         = requestLine.at(1);
        qint64 contentLength = 0;
        for (int i = 1; i < lines.size(); ++i) {
            const QByteArray line = lines.at(i).trimmed();
            const int separator   = line.indexOf(':');
            if (separator <= 0) {
                continue;
            }
            const QByteArray name  = line.left(separator).trimmed().toLower();
            const QByteArray value = line.mid(separator + 1).trimmed();
            request.headers.insert(name, value);
            if (name == QByteArrayLiteral("cookie")) {
                QByteArray rawLine = lines.at(i);
                if (rawLine.endsWith('\r')) {
                    rawLine.chop(1);
                }
                request.cookieLines.append(rawLine);
            }
            if (name == QByteArrayLiteral("content-length")) {
                bool ok             = false;
                const qint64 parsed = value.toLongLong(&ok);
                if (ok && parsed >= 0) {
                    contentLength = parsed;
                }
            }
        }

        const qint64 requestSize = static_cast<qint64>(headerEnd) + 4 + contentLength;
        if (buffer.size() < requestSize) {
            return;
        }
        buffer.remove(0, static_cast<qsizetype>(requestSize));
        m_requests.append(request);
        sendResponse(socket, request);
    }

    static QByteArray statusText(int status)
    {
        switch (status) {
            case 200:
                return QByteArrayLiteral("OK");
            case 201:
                return QByteArrayLiteral("Created");
            case 302:
                return QByteArrayLiteral("Found");
            case 304:
                return QByteArrayLiteral("Not Modified");
            default:
                return QByteArrayLiteral("Response");
        }
    }

    static QByteArray httpDateSecsAgo(qint64 seconds)
    {
        return QDateTime::currentDateTimeUtc().addSecs(-seconds).toString(Qt::RFC2822Date).toLatin1();
    }

    static QByteArray cookieBody(const Request &request)
    {
        QList<QByteArray> values;
        for (const QByteArray &line : request.cookieLines) {
            values.append(line.mid(line.indexOf(':') + 1).trimmed());
        }
        // 保留全部 Cookie 行，不能让后发 raw 头掩盖 cookie engine 已发送的值。
        return QByteArrayLiteral("cookie:") + values.join('\n');
    }

    void sendResponse(QTcpSocket *socket, const Request &request)
    {
        const auto route        = routeOf(request.path);
        const bool isHead       = request.method == QByteArrayLiteral("HEAD");
        const bool headMismatch = route == QByteArrayLiteral("/head-mismatch");
        if (route == QByteArrayLiteral("/prefer-network-fallback") && m_requests.size() >= 2) {
            socket->disconnectFromHost();
            return;
        }
        if (route == QByteArrayLiteral("/prefer-network-partial") && m_requests.size() >= 2) {
            socket->write(QByteArrayLiteral("HTTP/1.1 200 OK\r\nContent-Length: 20\r\n"
                                            "Connection: close\r\n\r\npartial"));
            socket->disconnectFromHost();
            return;
        }
        if (route == QByteArrayLiteral("/redirect-auto-referer")) {
            socket->write(QByteArrayLiteral("HTTP/1.1 302 Found\r\n"
                                            "Location: /vary-referer\r\n"
                                            "Content-Length: 0\r\n"
                                            "Connection: close\r\n\r\n"));
            socket->disconnectFromHost();
            return;
        }
        const QByteArray etag = route == QByteArrayLiteral("/revalidate")
                                    ? QByteArrayLiteral("\"revalidate-v1\"")
                                : route == QByteArrayLiteral("/revalidate-raw")
                                    ? QByteArrayLiteral("\"revalidate-raw-v1\"")
                                : route == QByteArrayLiteral("/nocache")
                                    ? QByteArrayLiteral("\"nocache-v1\"")
                                : route == QByteArrayLiteral("/head")
                                    ? QByteArrayLiteral("\"head-v1\"")
                                : headMismatch
                                    ? (isHead || m_headChanged ? QByteArrayLiteral("\"head-v2\"")
                                                               : QByteArrayLiteral("\"head-v1\""))
                                    : QByteArray();
        const QByteArray ifNoneMatch = request.headers.value("if-none-match");
        const bool notModified       = !etag.isEmpty() && ifNoneMatch == etag
                                       && (route == QByteArrayLiteral("/revalidate")
                                           || route == QByteArrayLiteral("/revalidate-raw")
                                           || route == QByteArrayLiteral("/nocache")
                                           || route == QByteArrayLiteral("/head"));

        int status = notModified ? 304 : 200;
        QByteArray body;
        QByteArray cacheControl = QByteArrayLiteral("max-age=3600");
        QByteArray dateHeader;
        QByteArray ageHeader;
        QByteArray vary;
        if (route == QByteArrayLiteral("/vary")) {
            body = QByteArrayLiteral("vary:") + request.headers.value("accept-language");
            vary = QByteArrayLiteral("Accept-Language");
        } else if (route == QByteArrayLiteral("/vary-referer")) {
            body = QByteArrayLiteral("referer:") + request.headers.value("referer");
            vary = QByteArrayLiteral("Referer");
        } else if (route == QByteArrayLiteral("/vary-encoding")) {
            body = QByteArrayLiteral("encoding:") + request.headers.value("accept-encoding");
            vary = QByteArrayLiteral("Accept-Encoding");
        } else if (route == QByteArrayLiteral("/vary-cookie")) {
            body = cookieBody(request);
            vary = QByteArrayLiteral("Cookie");
        } else if (route == QByteArrayLiteral("/auth")) {
            body = QByteArrayLiteral("auth:") + request.headers.value("authorization");
        } else if (route == QByteArrayLiteral("/created")) {
            status = 201;
            body   = QByteArrayLiteral("created");
        } else if (route == QByteArrayLiteral("/post")) {
            body = QByteArrayLiteral("post");
        } else if (route == QByteArrayLiteral("/head-only")) {
            body = QByteArrayLiteral("head-only");
        } else if (route == QByteArrayLiteral("/head")) {
            cacheControl = QByteArrayLiteral("max-age=0");
            body         = QByteArrayLiteral("head-body");
        } else if (headMismatch) {
            m_headChanged |= isHead;
            if (isHead && m_headMismatchNoStore) {
                cacheControl = QByteArrayLiteral("no-store");
            }
            body = m_headChanged ? QByteArrayLiteral("new-longer-head-body")
                                 : QByteArrayLiteral("old-body");
        } else if (route == QByteArrayLiteral("/gzip")) {
            body = gzipBody();
        } else if (route == QByteArrayLiteral("/age-stale")) {
            cacheControl = QByteArrayLiteral("max-age=60");
            dateHeader   = httpDateSecsAgo(120);
            ageHeader    = QByteArrayLiteral("120");
            body         = QByteArrayLiteral("age-stale:") + QByteArray::number(m_requests.size());
        } else if (route == QByteArrayLiteral("/age-hit")) {
            cacheControl = QByteArrayLiteral("max-age=3600");
            dateHeader   = httpDateSecsAgo(30);
            ageHeader    = QByteArrayLiteral("5");
            body         = QByteArrayLiteral("age-hit");
        } else if (route == QByteArrayLiteral("/age-int64-max")) {
            cacheControl = QByteArrayLiteral("max-age=60");
            ageHeader    = QByteArray::number(std::numeric_limits<qint64>::max());
            body = QByteArrayLiteral("age-int64-max:") + QByteArray::number(m_requests.size());
        } else if (route == QByteArrayLiteral("/prefer-network-fallback")) {
            body = QByteArrayLiteral("cached-fallback");
        } else if (route == QByteArrayLiteral("/prefer-network-partial")) {
            body = QByteArrayLiteral("cached-body");
        } else if (route == QByteArrayLiteral("/revalidate")) {
            cacheControl = QByteArrayLiteral("max-age=0");
            body         = QByteArrayLiteral("revalidated-body");
        } else if (route == QByteArrayLiteral("/revalidate-raw")) {
            cacheControl = QByteArrayLiteral("max-age=0");
            body         = QByteArrayLiteral("revalidated-raw-body");
        } else if (route == QByteArrayLiteral("/nocache")) {
            cacheControl = QByteArrayLiteral("no-cache");
            body         = QByteArrayLiteral("nocache-body");
        } else if (route == QByteArrayLiteral("/multi-cache-control")) {
            cacheControl = QByteArrayLiteral("no-store");
            body         = QByteArrayLiteral("not-stored");
        } else if (route == QByteArrayLiteral("/duplicate-date-age")) {
            dateHeader = httpDateSecsAgo(10);
            ageHeader  = QByteArrayLiteral("10");
            body       = QByteArrayLiteral("conflicting-single-values");
        } else {
            body = QByteArrayLiteral("default");
        }

        const QByteArray responseBody = isHead || notModified ? QByteArray() : body;
        QByteArray response = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(status) + ' '
                              + statusText(status) + QByteArrayLiteral("\r\n");
        if (!notModified) {
            response += QByteArrayLiteral("Cache-Control: ") + cacheControl
                        + QByteArrayLiteral("\r\n");
        }
        if (!etag.isEmpty()) {
            response += QByteArrayLiteral("ETag: ") + etag + QByteArrayLiteral("\r\n");
        }
        if (!dateHeader.isEmpty()) {
            response += QByteArrayLiteral("Date: ") + dateHeader + QByteArrayLiteral("\r\n");
        }
        if (!ageHeader.isEmpty()) {
            response += QByteArrayLiteral("Age: ") + ageHeader + QByteArrayLiteral("\r\n");
        }
        if (route == QByteArrayLiteral("/multi-cache-control")) {
            response += QByteArrayLiteral("cAcHe-CoNtRoL: public, max-age=3600\r\n");
        }
        if (route == QByteArrayLiteral("/duplicate-date-age")) {
            response += QByteArrayLiteral("dAtE: ") + httpDateSecsAgo(20)
                        + QByteArrayLiteral("\r\naGe: 20\r\n");
        }
        if (!vary.isEmpty()) {
            response += QByteArrayLiteral("Vary: ") + vary + QByteArrayLiteral("\r\n");
        }
        if (route == QByteArrayLiteral("/gzip")) {
            response += QByteArrayLiteral("Content-Encoding: gzip\r\n");
        }
        if (route == QByteArrayLiteral("/raw-headers")) {
            response += QByteArrayLiteral("X-Test: visible\r\nX-Dupe: first\r\nx-dupe: second\r\n");
        }
        if (route == QByteArrayLiteral("/revalidate-raw")) {
            if (notModified) {
                response += QByteArrayLiteral("X-Replace: new-first\r\n"
                                              "x-replace: new-second\r\n"
                                              "X-New: appended\r\n");
            } else {
                response += QByteArrayLiteral("X-Stable: keep\r\n"
                                              "X-Replace: old-first\r\n"
                                              "x-replace: old-second\r\n");
            }
        }
        if (route == QByteArrayLiteral("/sensitive-headers")) {
            response += QByteArrayLiteral("Set-Cookie: session=response-secret; HttpOnly\r\n");
        }
        response += QByteArrayLiteral("Content-Length: ") + QByteArray::number(body.size())
                    + QByteArrayLiteral("\r\nConnection: close\r\n\r\n") + responseBody;
        m_lastResponseStatus = status;
        socket->write(response);
        socket->disconnectFromHost();
    }

    QTcpServer m_server;
    QHash<QTcpSocket *, QByteArray> m_buffers;
    QList<Request> m_requests;
    int m_lastResponseStatus   = 0;
    bool m_headChanged         = false;
    bool m_headMismatchNoStore = false;
};

struct StoreLifetimeObservation
{
    QPointer<QObject> destroyTarget;
    bool armed          = false;
    bool destroyOnLimit = false;
    int lookups         = 0;
    int limits          = 0;
    int inserts         = 0;
    int removals        = 0;
};

class StoreLifetimeCache final : public QCNetworkMemoryCache
{
public:
    StoreLifetimeCache(StoreLifetimeObservation &observation, QObject *parent)
        : QCNetworkMemoryCache(parent)
        , m_observation(observation)
    {}

    QCNetworkCacheLookupResult lookup(const QCNetworkCacheRequestKey &key,
                                      QCNetworkCacheReadMode mode) override
    {
        const auto result = QCNetworkMemoryCache::lookup(key, mode);
        if (m_observation.armed) {
            ++m_observation.lookups;
            const auto target = m_observation.destroyTarget;
            delete target.data();
        }
        return result;
    }

    qint64 maxCacheSize() const override
    {
        const auto limit = QCNetworkMemoryCache::maxCacheSize();
        if (m_observation.armed && m_observation.destroyOnLimit) {
            ++m_observation.limits;
            const auto target = m_observation.destroyTarget;
            delete target.data();
        }
        return limit;
    }

    void insert(const QCNetworkCacheRequestKey &key,
                const QByteArray &data,
                const QCNetworkCacheMetadata &metadata) override
    {
        if (m_observation.armed) {
            ++m_observation.inserts;
        }
        QCNetworkMemoryCache::insert(key, data, metadata);
    }

    bool remove(const QCNetworkCacheRequestKey &key) override
    {
        if (m_observation.armed) {
            ++m_observation.removals;
        }
        return QCNetworkMemoryCache::remove(key);
    }

private:
    StoreLifetimeObservation &m_observation;
};

} // namespace

class TestQCNetworkCacheIntegration : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    // 基础缓存语义
    void testNoCacheBehavior();   // 无缓存时行为不变
    void testOnlyNetworkPolicy(); // OnlyNetwork 策略不缓存
    void testSignalOrder();       // 信号发射顺序正确
    void testDataConsistency();   // 数据完整性
    void testMultipleRequests();  // 多次请求一致性

    // 策略命中与写入
    void testPreferCacheHit();  // PreferCache 命中
    void testPreferCacheMiss(); // PreferCache 未命中
    void testOnlyCacheHit();    // OnlyCache 命中
    void testOnlyCacheMiss();   // OnlyCache 未命中（错误）
    void testOnlyCacheNeverUsesNetwork_data();
    void testOnlyCacheNeverUsesNetwork();
    void testContentDecodingSeparatesCache_data();
    void testContentDecodingSeparatesCache();
    void testOnlyCacheHitWithZeroByteBody();
    void testOnlyCacheHitWithZeroByteBodyAndNoHeaders();
    void testOnlyCacheHitWithExpiredBody();
    void testOnlyCacheHitWithExpiredZeroByteBody();
    void testPreferCacheHitWithZeroByteBody();
    void testAlwaysCache(); // AlwaysCache 策略
    void testAlwaysCacheHitWithExpiredBody();
    void testAlwaysCacheHitWithExpiredZeroByteBody();
    void testPreferNetworkSuccess();                    // PreferNetwork 成功
    void testAutoCacheWrite();                          // 自动缓存写入验证
    void testStaleEntryRevalidatedWith304();            // stale entry 条件重验证
    void testVaryVariantsDoNotShare();                  // Vary 变体隔离
    void testAuthenticatedPartitionsDoNotShare();       // 认证分区隔离
    void testUnpartitionedAuthenticationIsNotStored();  // 未分区认证不存储
    void testNonGetAndNon200ResponsesAreNotStored();    // method/status 资格
    void testHeadDoesNotCreateBodyEntryAndUpdatesGet(); // HEAD 元数据语义
    void testHeadMismatchInvalidatesCachedEntity_data();
    void testHeadMismatchInvalidatesCachedEntity();
    void cacheLookupLifetime_data();
    void cacheLookupLifetime();
    void cacheStoreLifetime_data();
    void cacheStoreLifetime();
    void cachedExecutionOnce_data();
    void cachedExecutionOnce();
    void cacheInsertDestroyingReply_data();
    void cacheInsertDestroyingReply();
    void testDateAgeCanMakeMaxAgeResponseStale();             // freshness 使用 RFC 9111 current-age
    void testAgeInt64MaxIsStaleWithoutOverflow();             // Age 饱和边界
    void testCacheHitUpdatesObservableAgeHeader();            // 命中更新可观测 Age
    void testPreferNetworkFallsBackBeforeResponseIsVisible(); // 前置网络失败回退缓存
    void testPreferNetworkDoesNotFallbackAfterPartialBody();  // partial body 后禁止混入缓存
    void forcedRevalidation_data();
    void forcedRevalidation();
    void callerConditions_data();
    void callerConditions();
    void automaticValidation_data();
    void automaticValidation();
    void expirationUsesCurrentAge_data();
    void expirationUsesCurrentAge();
    void rangeVariants_data();
    void rangeVariants();
    void completeResponseForRange();
    void refreshedVariants_data();
    void refreshedVariants();
    void testNoCacheResponseIsRevalidated();   // no-cache 条件重验证
    void testRequestNoCacheBypassesFreshHit(); // 请求 no-cache 强制访问网络
    void repeatedRequestFields_data();
    void repeatedRequestFields();
    void testRequestNoStorePreventsResponseStorage();    // 请求 no-store 禁止写入
    void testStreamingReadDoesNotTruncateCachedBody();   // 应用 drain 与缓存 body 解耦
    void testCachedResponsePreservesOrderedRawHeaders(); // raw header 重复项与顺序
    void testSensitiveResponseIsNotStored();             // 敏感响应整体不可存储
    void testEarlierNoStoreLinePreventsStorage();        // 多行 Cache-Control 全量生效
    void testDuplicateDateAgePreventsStorage();          // 冲突单值字段拒绝存储
    void testVaryUsesConfiguredReferer();                // Vary 使用实际 CURLOPT_REFERER
    void testVaryUsesConfiguredAcceptEncoding();         // Vary 使用 CURLOPT_ACCEPT_ENCODING
    void testEmptyRawHeaderOverridesConfiguredVary_data();
    void testEmptyRawHeaderOverridesConfiguredVary();
    void testUnknownAutoAcceptEncodingVaryIsNotStored(); // 无法重现的 Vary 维度 fail closed
    void testCookieEngineVaryIsNotStored_data();
    void testCookieEngineVaryIsNotStored();            // cookie engine 维度 fail closed
    void testAutoRefererVaryIsNotStored();             // redirect 自动 Referer fail closed
    void testRevalidationPreservesOrderedRawHeaders(); // 304 合并保留重复项与顺序

    // 边界条件
    void testCacheExpiration();    // 缓存过期处理
    void testNoCacheHeader();      // no-cache 头部
    void testConcurrentRequests(); // 并发请求
    void testEmptyRawRefererSeparatesVariants();
    void testHeadUsesFinalResponseFields_data();
    void testHeadUsesFinalResponseFields();
    void testRevalidatedAgeSurvivesDiskReopen_data();
    void testRevalidatedAgeSurvivesDiskReopen();
    void cacheTimingStopsAtFinalHeaders_data();
    void cacheTimingStopsAtFinalHeaders();
    void cachePrerequisiteFailure_data();
    void cachePrerequisiteFailure();

private:
    QCNetworkAccessManager *m_manager = nullptr;
    QCNetworkMemoryCache *m_cache     = nullptr;
    QString m_httpbinBaseUrl;

    bool waitForFinished(QCNetworkReply *reply, int timeout = 5000);
    bool isHttpbinAvailable();
    void verifyRangeReads(const HttpScriptServer &server, bool ranged);
    void verifyCacheHitSignalContract(QCNetworkCachePolicy policy,
                                      const QUrl &url,
                                      const QByteArray &cachedData,
                                      bool expectReadyRead,
                                      int expiresInSeconds = 3600);
};

void TestQCNetworkCacheIntegration::initTestCase()
{
    m_httpbinBaseUrl = TestEnv::httpbinBaseUrl();
    QVERIFY2(!m_httpbinBaseUrl.isEmpty(), qPrintable(TestEnv::httpbinMissingReason()));

    // 该套件依赖可访问的本地 httpbin。
    QVERIFY2(isHttpbinAvailable(), qPrintable(TestEnv::httpbinUnavailableReason(m_httpbinBaseUrl)));
}

void TestQCNetworkCacheIntegration::cleanupTestCase() {}

void TestQCNetworkCacheIntegration::init()
{
    // 每个用例使用独立 manager/cache，避免缓存键互相污染。
    m_manager = new QCNetworkAccessManager(this);
    m_cache   = new QCNetworkMemoryCache(m_manager);
    m_cache->setMaxCacheSize(1024 * 1024); // 1 MiB 即可覆盖当前测试数据量。
}

void TestQCNetworkCacheIntegration::cleanup()
{
    if (m_manager) {
        m_manager->setCache(nullptr);
        m_manager->deleteLater();
        m_manager = nullptr;
        m_cache   = nullptr;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
}

bool TestQCNetworkCacheIntegration::waitForFinished(QCNetworkReply *reply, int timeout)
{
    if (reply->isFinished()) {
        return true;
    }
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);

    connect(reply, &QCNetworkReply::finished, &loop, &QEventLoop::quit);
    connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);

    timer.start(timeout);
    loop.exec();

    return reply->isFinished();
}

bool TestQCNetworkCacheIntegration::isHttpbinAvailable()
{
    QCNetworkAccessManager testManager;
    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));

    auto *reply    = testManager.get(request);
    bool available = waitForFinished(reply, 2000) && reply->error() == NetworkError::NoError;
    reply->deleteLater();

    return available;
}

void TestQCNetworkCacheIntegration::verifyCacheHitSignalContract(QCNetworkCachePolicy policy,
                                                                 const QUrl &url,
                                                                 const QByteArray &cachedData,
                                                                 bool expectReadyRead,
                                                                 int expiresInSeconds)
{
    m_manager->setCache(m_cache);

    QCNetworkCacheMetadata meta;
    meta.setUrl(url);
    meta.setExpirationDate(QDateTime::currentDateTime().addSecs(expiresInSeconds));
    meta.setHeader(QByteArrayLiteral("Content-Type"), QByteArrayLiteral("text/plain"));
    meta.setSize(cachedData.size());
    m_cache->insert(requestKeyFor(url), cachedData, meta);

    QCNetworkRequest request(url);
    request.setCachePolicy(policy);

    auto *reply = m_manager->get(request);
    QVERIFY(reply);
    QVERIFY2(!reply->isFinished(), "cache hit must finish asynchronously after get returns");

    QVector<QByteArray> events;
    QSignalSpy readySpy(reply, &QCNetworkReply::readyRead);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);
    connect(reply, &QCNetworkReply::readyRead, this, [&events]() {
        events.append(QByteArrayLiteral("readyRead"));
    });
    connect(reply, &QCNetworkReply::finished, this, [&events]() {
        events.append(QByteArrayLiteral("finished"));
    });

    QVERIFY(waitForFinished(reply, 100));
    QCOMPARE(finishedSpy.count(), 1);

    if (expectReadyRead) {
        QCOMPARE(readySpy.count(), 1);
        const qsizetype readyIndex    = events.indexOf(QByteArrayLiteral("readyRead"));
        const qsizetype finishedIndex = events.indexOf(QByteArrayLiteral("finished"));
        QVERIFY(readyIndex >= 0);
        QVERIFY(finishedIndex >= 0);
        QVERIFY(readyIndex < finishedIndex);
    } else {
        QCOMPARE(readySpy.count(), 0);
        QCOMPARE(events, QVector<QByteArray>{QByteArrayLiteral("finished")});
    }

    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->httpStatusCode(), 200);
    const auto data = reply->readAll();
    QVERIFY(data.has_value());
    QCOMPARE(data.value(), cachedData);

    reply->deleteLater();
}

// ============================================================================
// 基础缓存语义
// ============================================================================

void TestQCNetworkCacheIntegration::testNoCacheBehavior()
{
    // 无缓存时，请求应保持普通网络路径语义。
    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));

    // 不设置缓存
    auto *reply = m_manager->get(request);

    QVERIFY(waitForFinished(reply));
    QCOMPARE(reply->error(), NetworkError::NoError);

    auto data = reply->readAll();
    QVERIFY(data.has_value());
    QVERIFY(!data->isEmpty());

    reply->deleteLater();
}

void TestQCNetworkCacheIntegration::testOnlyNetworkPolicy()
{
    // OnlyNetwork 只走网络路径，不应留下缓存副本。
    m_manager->setCache(m_cache);

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get?test=onlynetwork"));
    request.setCachePolicy(QCNetworkCachePolicy::OnlyNetwork);

    auto *reply = m_manager->get(request);
    QVERIFY(waitForFinished(reply));
    QCOMPARE(reply->error(), NetworkError::NoError);

    const auto cached = m_cache->lookup(requestKeyFor(request), QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(cached.status(), QCNetworkCacheLookupStatus::Miss);

    reply->deleteLater();
}

void TestQCNetworkCacheIntegration::testSignalOrder()
{
    // 命中网络路径时，readyRead 必须先于 finished。
    m_manager->setCache(m_cache);

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get"));
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

    auto *reply = m_manager->get(request);

    QSignalSpy readySpy(reply, &QCNetworkReply::readyRead);
    QSignalSpy finishedSpy(reply, &QCNetworkReply::finished);

    QVERIFY(waitForFinished(reply));

    QVERIFY(readySpy.count() >= 1);
    QCOMPARE(finishedSpy.count(), 1);

    reply->deleteLater();
}

void TestQCNetworkCacheIntegration::testDataConsistency()
{
    // 同一 URL 的缓存命中必须返回与首次网络读取一致的数据。
    m_manager->setCache(m_cache);

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get?test=consistency"));
    request.setCachePolicy(QCNetworkCachePolicy::AlwaysCache);

    auto *reply1 = m_manager->get(request);
    QVERIFY(waitForFinished(reply1));
    auto data1 = reply1->readAll();
    QVERIFY(data1.has_value());
    reply1->deleteLater();

    auto *reply2 = m_manager->get(request);
    QVERIFY(waitForFinished(reply2, 100)); // 缓存命中应该很快
    auto data2 = reply2->readAll();
    QVERIFY(data2.has_value());
    reply2->deleteLater();

    QCOMPARE(data1.value(), data2.value());
}

void TestQCNetworkCacheIntegration::testMultipleRequests()
{
    // 多次重复请求不应破坏缓存内容和成功路径。
    m_manager->setCache(m_cache);

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get?test=multiple"));
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

    for (int i = 0; i < 3; ++i) {
        auto *reply = m_manager->get(request);
        QVERIFY(waitForFinished(reply));
        QCOMPARE(reply->error(), NetworkError::NoError);

        auto data = reply->readAll();
        QVERIFY(data.has_value());
        QVERIFY(!data->isEmpty());

        reply->deleteLater();
    }
}

// ============================================================================
// 策略命中与写入
// ============================================================================

void TestQCNetworkCacheIntegration::testPreferCacheHit()
{
    // PreferCache 命中时应直接读取缓存。
    QUrl url(m_httpbinBaseUrl + "/get?test=prefercache");
    QByteArray testData = "{\"cached\": true}";
    verifyCacheHitSignalContract(QCNetworkCachePolicy::PreferCache, url, testData, true);
}

void TestQCNetworkCacheIntegration::testPreferCacheMiss()
{
    // PreferCache 未命中时应回退到网络。
    m_manager->setCache(m_cache);

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get?test=cachemiss"));
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

    auto *reply = m_manager->get(request);
    QVERIFY(waitForFinished(reply));
    QCOMPARE(reply->error(), NetworkError::NoError);

    auto data = reply->readAll();
    QVERIFY(data.has_value());
    QVERIFY(!data->isEmpty());

    reply->deleteLater();
}

void TestQCNetworkCacheIntegration::testOnlyCacheHit()
{
    // OnlyCache 命中时不应触发网络失败。
    QUrl url(m_httpbinBaseUrl + "/get?test=onlycache");
    QByteArray testData = "{\"only_cache\": true}";
    verifyCacheHitSignalContract(QCNetworkCachePolicy::OnlyCache, url, testData, true);
}

void TestQCNetworkCacheIntegration::testOnlyCacheMiss()
{
    // OnlyCache 未命中时必须稳定地走错误终态。

    m_manager->setCache(m_cache);

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get?test=onlycachemiss"));
    request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);

    auto *reply = m_manager->get(request);

    QVERIFY2(waitForFinished(reply, 1000), "OnlyCache miss should trigger error signal");

    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY(reply->isFinished());

    reply->deleteLater();
}

void TestQCNetworkCacheIntegration::testOnlyCacheHitWithZeroByteBody()
{
    const QUrl url(m_httpbinBaseUrl + "/status/204?test=onlycache-zero");
    verifyCacheHitSignalContract(QCNetworkCachePolicy::OnlyCache, url, QByteArray(), false);
}

void TestQCNetworkCacheIntegration::testOnlyCacheHitWithZeroByteBodyAndNoHeaders()
{
    m_manager->setCache(m_cache);

    const QUrl url(m_httpbinBaseUrl + "/status/204?test=onlycache-zero-no-headers");
    QCNetworkCacheMetadata meta;
    meta.setUrl(url);
    meta.setExpirationDate(QDateTime::currentDateTime().addSecs(3600));
    m_cache->insert(requestKeyFor(url), QByteArray(), meta);

    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);

    auto *reply = m_manager->get(request);
    QVERIFY(waitForFinished(reply, 100));
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->httpStatusCode(), 200);

    const auto data = reply->readAll();
    QVERIFY(data.has_value());
    QVERIFY(data->isEmpty());

    reply->deleteLater();
}

void TestQCNetworkCacheIntegration::testOnlyCacheHitWithExpiredBody()
{
    const QUrl url(m_httpbinBaseUrl + "/get?test=onlycache-expired");
    const QByteArray testData = "{\"only_cache_expired\": true}";
    verifyCacheHitSignalContract(QCNetworkCachePolicy::OnlyCache, url, testData, true, -60);
}

void TestQCNetworkCacheIntegration::testOnlyCacheHitWithExpiredZeroByteBody()
{
    const QUrl url(m_httpbinBaseUrl + "/status/204?test=onlycache-expired-zero");
    verifyCacheHitSignalContract(QCNetworkCachePolicy::OnlyCache, url, QByteArray(), false, -60);
}

void TestQCNetworkCacheIntegration::testPreferCacheHitWithZeroByteBody()
{
    const QUrl url(m_httpbinBaseUrl + "/status/204?test=prefercache-zero");
    verifyCacheHitSignalContract(QCNetworkCachePolicy::PreferCache, url, QByteArray(), false);
}

void TestQCNetworkCacheIntegration::testAlwaysCache()
{
    // AlwaysCache 只消费已有缓存，不依赖当前网络可达性。
    m_manager->setCache(m_cache);

    QUrl url(m_httpbinBaseUrl + "/get?test=alwayscache_unique_12345");

    QByteArray testData = "{\"cached\": true}";
    QCNetworkCacheMetadata meta;
    meta.setUrl(url);
    meta.setCreationDate(QDateTime::currentDateTime());
    meta.setExpirationDate(QDateTime::currentDateTime().addSecs(3600)); // 未过期（1小时后）
    meta.setSize(testData.size());

    meta.setHeader("Content-Type", "application/json");
    meta.setHeader("Content-Length", QByteArray::number(testData.size()));

    m_cache->insert(requestKeyFor(url), testData, meta);

    const auto cached = m_cache->lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly);
    QVERIFY2(cached.hit(), "Cache insert failed");
    QCOMPARE(cached.body(), testData);

    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::AlwaysCache);

    auto *reply = m_manager->get(request);
    QVERIFY(waitForFinished(reply, 200)); // 增加超时时间
    QCOMPARE(reply->error(), NetworkError::NoError);

    auto data = reply->readAll();
    QCOMPARE(data.value(), testData);

    reply->deleteLater();
}

void TestQCNetworkCacheIntegration::testAlwaysCacheHitWithExpiredBody()
{
    const QUrl url(m_httpbinBaseUrl + "/get?test=alwayscache-expired");
    const QByteArray testData = "{\"always_cache_expired\": true}";
    verifyCacheHitSignalContract(QCNetworkCachePolicy::AlwaysCache, url, testData, true, -60);
}

void TestQCNetworkCacheIntegration::testAlwaysCacheHitWithExpiredZeroByteBody()
{
    const QUrl url(m_httpbinBaseUrl + "/status/204?test=alwayscache-expired-zero");
    verifyCacheHitSignalContract(QCNetworkCachePolicy::AlwaysCache, url, QByteArray(), false, -60);
}

void TestQCNetworkCacheIntegration::testPreferNetworkSuccess()
{
    // PreferNetwork 在网络成功时应返回新鲜响应。
    m_manager->setCache(m_cache);

    QCNetworkRequest request(QUrl(m_httpbinBaseUrl + "/get?test=prefernetwork"));
    request.setCachePolicy(QCNetworkCachePolicy::PreferNetwork);

    auto *reply = m_manager->get(request);
    QVERIFY(waitForFinished(reply));
    QCOMPARE(reply->error(), NetworkError::NoError);

    auto data = reply->readAll();
    QVERIFY(data.has_value());

    reply->deleteLater();
}

void TestQCNetworkCacheIntegration::testAutoCacheWrite()
{
    // 首次网络读取后，同一 URL 应留下可用于重验证的缓存副本。
    m_manager->setCache(m_cache);

    QUrl url(m_httpbinBaseUrl + "/get?test=autowrite");

    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

    auto *reply = m_manager->get(request);
    QVERIFY(waitForFinished(reply));
    QCOMPARE(reply->error(), NetworkError::NoError);

    auto networkData = reply->readAll();
    QVERIFY(networkData.has_value());
    reply->deleteLater();

    const auto cached = m_cache->lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale);
    QVERIFY(cached.hit());
    QCOMPARE(cached.body(), networkData.value());

    auto *reply2 = m_manager->get(request);
    QVERIFY(waitForFinished(reply2, 100));

    auto cacheData = reply2->readAll();
    QCOMPARE(cacheData.value(), networkData.value());

    reply2->deleteLater();
}

void TestQCNetworkCacheIntegration::testStaleEntryRevalidatedWith304()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/revalidate"));
    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

    auto *firstReply = m_manager->get(request);
    QVERIFY(waitForFinished(firstReply));
    QCOMPARE(firstReply->error(), NetworkError::NoError);
    QCOMPARE(firstReply->httpStatusCode(), 200);
    const auto firstBody = firstReply->readAll();
    QVERIFY(firstBody.has_value());
    firstReply->deleteLater();

    const auto firstEntry = m_cache->lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale);
    QVERIFY(firstEntry.hit());
    QVERIFY(!firstEntry.metadata().headers().value("etag").isEmpty());

    auto *revalidatedReply = m_manager->get(request);
    QVERIFY(waitForFinished(revalidatedReply));
    QCOMPARE(server.requestCount(), 2);
    QCOMPARE(server.lastIfNoneMatch(), QByteArray("\"revalidate-v1\""));
    QCOMPARE(server.lastResponseStatus(), 304);
    QCOMPARE(revalidatedReply->error(), NetworkError::NoError);
    QCOMPARE(revalidatedReply->httpStatusCode(), 200);
    const auto revalidatedBody = revalidatedReply->readAll();
    QVERIFY(revalidatedBody.has_value());
    QCOMPARE(revalidatedBody.value(), firstBody.value());
    revalidatedReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testVaryVariantsDoNotShare()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/vary"));
    QCNetworkRequest english(url);
    english.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    english.setRawHeader(QByteArrayLiteral("Accept-Language"), QByteArrayLiteral("en"));
    auto *englishReply = m_manager->get(english);
    QVERIFY(waitForFinished(englishReply));
    QCOMPARE(englishReply->error(), NetworkError::NoError);
    const auto englishBody = englishReply->readAll();
    QVERIFY(englishBody.has_value());
    QCOMPARE(englishBody.value(), QByteArrayLiteral("vary:en"));
    englishReply->deleteLater();

    QCNetworkRequest french(url);
    french.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    french.setRawHeader(QByteArrayLiteral("accept-language"), QByteArrayLiteral("fr"));
    auto *frenchReply = m_manager->get(french);
    QVERIFY(waitForFinished(frenchReply));
    QCOMPARE(frenchReply->error(), NetworkError::NoError);
    const auto frenchBody = frenchReply->readAll();
    QVERIFY(frenchBody.has_value());
    QCOMPARE(frenchBody.value(), QByteArrayLiteral("vary:fr"));
    frenchReply->deleteLater();

    auto *cachedEnglishReply = m_manager->get(english);
    QVERIFY(waitForFinished(cachedEnglishReply));
    QCOMPARE(cachedEnglishReply->error(), NetworkError::NoError);
    const auto cachedEnglishBody = cachedEnglishReply->readAll();
    QVERIFY(cachedEnglishBody.has_value());
    QCOMPARE(cachedEnglishBody.value(), englishBody.value());
    cachedEnglishReply->deleteLater();

    QCOMPARE(server.requestCount(), 2);
}

void TestQCNetworkCacheIntegration::testAuthenticatedPartitionsDoNotShare()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/auth"));
    QCNetworkRequest tenantA(url);
    tenantA.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    tenantA.setRawHeader(QByteArrayLiteral("Authorization"), QByteArrayLiteral("Bearer tenant-a"));
    tenantA.setCachePartitionKey(QByteArrayLiteral("tenant-a"));
    auto *replyA = m_manager->get(tenantA);
    QVERIFY(waitForFinished(replyA));
    const auto bodyA = replyA->readAll();
    QVERIFY(bodyA.has_value());
    QCOMPARE(bodyA.value(), QByteArrayLiteral("auth:Bearer tenant-a"));
    replyA->deleteLater();

    QCNetworkRequest tenantB(url);
    tenantB.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    tenantB.setRawHeader(QByteArrayLiteral("Authorization"), QByteArrayLiteral("Bearer tenant-b"));
    tenantB.setCachePartitionKey(QByteArrayLiteral("tenant-b"));
    auto *replyB = m_manager->get(tenantB);
    QVERIFY(waitForFinished(replyB));
    const auto bodyB = replyB->readAll();
    QVERIFY(bodyB.has_value());
    QCOMPARE(bodyB.value(), QByteArrayLiteral("auth:Bearer tenant-b"));
    replyB->deleteLater();

    auto *cachedReplyA = m_manager->get(tenantA);
    QVERIFY(waitForFinished(cachedReplyA));
    const auto cachedBodyA = cachedReplyA->readAll();
    QVERIFY(cachedBodyA.has_value());
    QCOMPARE(cachedBodyA.value(), bodyA.value());
    cachedReplyA->deleteLater();

    QCOMPARE(server.requestCount(), 2);
}

void TestQCNetworkCacheIntegration::testUnpartitionedAuthenticationIsNotStored()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/auth"));
    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    request.setRawHeader(QByteArrayLiteral("Authorization"), QByteArrayLiteral("Bearer secret"));

    auto *firstReply = m_manager->get(request);
    QVERIFY(waitForFinished(firstReply));
    QVERIFY(firstReply->readAll().has_value());
    firstReply->deleteLater();

    auto *secondReply = m_manager->get(request);
    QVERIFY(waitForFinished(secondReply));
    QVERIFY(secondReply->readAll().has_value());
    secondReply->deleteLater();

    QCNetworkCacheRequestKey key(HttpMethod::Get, url);
    key.setAuthenticationContext(true);
    QVERIFY(!m_cache->lookup(key, QCNetworkCacheReadMode::AllowStale).hit());
    QCOMPARE(server.requestCount(), 2);
}

void TestQCNetworkCacheIntegration::testNonGetAndNon200ResponsesAreNotStored()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl createdUrl = server.url(QStringLiteral("/created"));
    QCNetworkRequest created(createdUrl);
    created.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    auto *createdReply = m_manager->get(created);
    QVERIFY(waitForFinished(createdReply));
    QCOMPARE(createdReply->httpStatusCode(), 201);
    QVERIFY(createdReply->readAll().has_value());
    createdReply->deleteLater();
    QVERIFY(!m_cache->lookup(requestKeyFor(createdUrl), QCNetworkCacheReadMode::AllowStale).hit());

    const QUrl postUrl = server.url(QStringLiteral("/post"));
    QCNetworkRequest post(postUrl);
    post.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    auto *postReply = m_manager->post(post, QByteArrayLiteral("request-body"));
    QVERIFY(waitForFinished(postReply));
    QCOMPARE(postReply->httpStatusCode(), 200);
    QVERIFY(postReply->readAll().has_value());
    postReply->deleteLater();

    const QCNetworkCacheRequestKey postKey(HttpMethod::Post, postUrl);
    QVERIFY(!m_cache->lookup(postKey, QCNetworkCacheReadMode::AllowStale).hit());
}

void TestQCNetworkCacheIntegration::testHeadDoesNotCreateBodyEntryAndUpdatesGet()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl headOnlyUrl = server.url(QStringLiteral("/head-only"));
    QCNetworkRequest headOnly(headOnlyUrl);
    headOnly.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    auto *headOnlyReply = m_manager->head(headOnly);
    QVERIFY(waitForFinished(headOnlyReply));
    QCOMPARE(headOnlyReply->httpStatusCode(), 200);
    QVERIFY(headOnlyReply->readAll().has_value());
    headOnlyReply->deleteLater();
    QVERIFY(!m_cache->lookup(requestKeyFor(headOnlyUrl), QCNetworkCacheReadMode::AllowStale).hit());

    const QUrl url = server.url(QStringLiteral("/head"));
    QCNetworkRequest getRequest(url);
    getRequest.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    auto *getReply = m_manager->get(getRequest);
    QVERIFY(waitForFinished(getReply));
    const auto body = getReply->readAll();
    QVERIFY(body.has_value());
    getReply->deleteLater();

    auto *headReply = m_manager->head(getRequest);
    QVERIFY(waitForFinished(headReply));
    QCOMPARE(headReply->httpStatusCode(), 200);
    const auto headBody = headReply->readAll();
    QVERIFY(headBody.has_value());
    QVERIFY(headBody->isEmpty());
    headReply->deleteLater();

    const auto cached = m_cache->lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale);
    QVERIFY(cached.hit());
    QCOMPARE(cached.body(), body.value());
}

void TestQCNetworkCacheIntegration::testOnlyCacheNeverUsesNetwork_data()
{
    QTest::addColumn<int>("cacheState");
    QTest::newRow("no-backend") << 0;
    QTest::newRow("miss") << 1;
    QTest::newRow("hit") << 2;
}

void TestQCNetworkCacheIntegration::testOnlyCacheNeverUsesNetwork()
{
    QFETCH(int, cacheState);
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(cacheState == 0 ? nullptr : m_cache);
    const auto url = server.url("/only-cache");
    if (cacheState == 2) {
        QCNetworkCacheMetadata meta;
        meta.setStatusCode(200);
        meta.setExpirationDate(QDateTime::currentDateTimeUtc().addSecs(60));
        m_cache->insert(requestKeyFor(url), "cached", meta);
    }
    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *reply = m_manager->get(request);
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    QVERIFY(waitForFinished(reply));
    QCOMPARE(finished.size(), 1);
    QCOMPARE(server.requestCount(), 0);
    QCOMPARE(reply->bytesReceived(), 0);
    QVERIFY(!reply->diagnosticCurlCode().has_value());
    QVERIFY(!reply->libcurlRetryAfterSeconds().has_value());
    QCOMPARE(reply->error(), cacheState == 2 ? NetworkError::NoError : NetworkError::InvalidRequest);
    if (cacheState == 2) {
        QCOMPARE(reply->readAll().value(), QByteArray("cached"));
    }
}

void TestQCNetworkCacheIntegration::testContentDecodingSeparatesCache_data()
{
    QTest::addColumn<bool>("decodedFirst");
    QTest::newRow("wire-first") << false;
    QTest::newRow("decoded-first") << true;
}

void TestQCNetworkCacheIntegration::testContentDecodingSeparatesCache()
{
    QFETCH(bool, decodedFirst);
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    const auto url = server.url("/gzip");
    for (bool decoded : {decodedFirst, !decodedFirst}) {
        QCNetworkRequest request(url);
        request.setCachePolicy(QCNetworkCachePolicy::PreferCache);
        request.setAutoDecompressionEnabled(decoded);
        auto *reply = m_manager->get(request);
        QVERIFY(waitForFinished(reply));
        QCOMPARE(reply->error(), NetworkError::NoError);
        const auto expected = decoded ? QByteArray("cache-body") : CacheContractServer::gzipBody();
        QCOMPARE(reply->readAll().value(), expected);
        const int requests = server.requestCount();
        request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
        auto *cached = m_manager->get(request);
        QVERIFY(waitForFinished(cached));
        QCOMPARE(cached->error(), NetworkError::NoError);
        QCOMPARE(cached->readAll().value(), expected);
        QCOMPARE(server.requestCount(), requests);
    }
    QCOMPARE(server.requestCount(), 2);
    QCNetworkRequest explicitHeader(url);
    explicitHeader.setAutoDecompressionEnabled(true);
    explicitHeader.setRawHeader("Accept-Encoding", "gzip");
    explicitHeader.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *reply = m_manager->get(explicitHeader);
    QVERIFY(waitForFinished(reply));
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->readAll().value(), CacheContractServer::gzipBody());
    QCOMPARE(server.requestCount(), 2);
}

void TestQCNetworkCacheIntegration::testHeadMismatchInvalidatesCachedEntity_data()
{
    QTest::addColumn<bool>("noStore");
    QTest::newRow("cacheable") << false;
    QTest::newRow("no-store") << true;
}

void TestQCNetworkCacheIntegration::testHeadMismatchInvalidatesCachedEntity()
{
    QFETCH(bool, noStore);
    class RejectRemovalCache final : public QCNetworkMemoryCache
    {
    public:
        bool reject = true;
        bool remove(const QCNetworkCacheRequestKey &key) override
        {
            return !reject && QCNetworkMemoryCache::remove(key);
        }
    } cache;
    CacheContractServer server;
    server.setHeadMismatchNoStore(noStore);
    QVERIFY(server.start());
    m_manager->setCache(&cache);

    const QUrl url = server.url(QStringLiteral("/head-mismatch"));
    QCNetworkRequest getRequest(url);
    getRequest.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    auto *getReply = m_manager->get(getRequest);
    QVERIFY(waitForFinished(getReply));
    QCOMPARE(getReply->readAll().value(), QByteArrayLiteral("old-body"));
    getReply->deleteLater();

    QCNetworkRequest headRequest(url);
    headRequest.setCachePolicy(QCNetworkCachePolicy::PreferNetwork);
    QTest::ignoreMessage(QtWarningMsg, "QCurl: HEAD cache invalidation failed");
    auto *headReply = m_manager->head(headRequest);
    QVERIFY(waitForFinished(headReply));
    QCOMPARE(headReply->error(), NetworkError::NoError);
    QCOMPARE(headReply->httpStatusCode(), 200);
    QCOMPARE(headReply->rawHeader(QByteArrayLiteral("ETag")), QByteArrayLiteral("\"head-v2\""));
    QCOMPARE(headReply->rawHeader(QByteArrayLiteral("Cache-Control")),
             noStore ? QByteArrayLiteral("no-store") : QByteArrayLiteral("max-age=3600"));
    QCOMPARE(server.requestCount(), 2);
    headReply->deleteLater();

    QCOMPARE(cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale).body(),
             QByteArrayLiteral("old-body"));
    cache.reject    = false;
    auto *retryHead = m_manager->head(headRequest);
    QVERIFY(waitForFinished(retryHead));
    QCOMPARE(retryHead->error(), NetworkError::NoError);
    retryHead->deleteLater();
    QVERIFY(!cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale).hit());
    auto *fresh = m_manager->get(getRequest);
    QVERIFY(waitForFinished(fresh));
    QCOMPARE(fresh->error(), NetworkError::NoError);
    QCOMPARE(fresh->readAll().value(), QByteArrayLiteral("new-longer-head-body"));
    QCOMPARE(server.requestCount(), 4);
    fresh->deleteLater();
}

void TestQCNetworkCacheIntegration::cacheLookupLifetime_data()
{
    QTest::addColumn<bool>("factory");
    QTest::addColumn<bool>("invalidate");
    QTest::newRow("factory-owner-released") << true << true;
    QTest::newRow("execution-owner-released") << false << true;
    QTest::newRow("factory-network-miss") << true << false;
    QTest::newRow("execution-cache-hit") << false << false;
}

void TestQCNetworkCacheIntegration::cacheLookupLifetime()
{
    QFETCH(bool, factory);
    QFETCH(bool, invalidate);
    class ObservedCache final : public QCNetworkMemoryCache
    {
    public:
        QPointer<QObject> owner;
        int calls = 0;
        QCNetworkCacheLookupResult lookup(const QCNetworkCacheRequestKey &key,
                                          QCNetworkCacheReadMode mode) override
        {
            ++calls;
            auto result = QCNetworkMemoryCache::lookup(key, mode);
            if (owner) {
                delete owner.data();
            }
            return result;
        }
    } cache;
    CacheContractServer server;
    QVERIFY(server.start());
    QPointer<QCNetworkAccessManager> manager = new QCNetworkAccessManager(this);
    manager->setCache(&cache);
    QCNetworkRequest request(server.url(QStringLiteral("/lookup-lifetime")));
    request.setCachePolicy(factory ? QCNetworkCachePolicy::PreferCache
                                   : QCNetworkCachePolicy::OnlyCache);
    if (factory && invalidate) {
        cache.owner = manager;
        QVERIFY(!manager->get(request));
        QVERIFY(!manager);
        QCOMPARE(cache.calls, 1);
        QCOMPARE(server.requestCount(), 0);
        return;
    }
    if (!factory) {
        QCNetworkCacheMetadata meta;
        meta.setUrl(request.url());
        cache.insert(requestKeyFor(request), "abc", meta);
    }
    QPointer<QCNetworkReply> reply = manager->get(request);
    QVERIFY(reply);
    QSignalSpy ready(reply, &QCNetworkReply::readyRead);
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    if (invalidate) {
        cache.owner = reply;
        QTRY_VERIFY(!reply);
        QCOMPARE(ready.size(), 0);
        QCOMPARE(finished.size(), 0);
        QCOMPARE(cache.calls, 1);
    } else {
        QVERIFY(finished.wait());
        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(reply->readAll().value(), factory ? QByteArray("default") : QByteArray("abc"));
    }
    QCOMPARE(server.requestCount(), factory ? 1 : 0);
    delete manager.data();
}

void TestQCNetworkCacheIntegration::cacheStoreLifetime_data()
{
    QTest::addColumn<int>("destroyTarget"); // 0 survives, 1 manager, 2 reply, 3 cache
    QTest::addColumn<bool>("mismatch");
    QTest::addColumn<bool>("hit");
    QTest::addColumn<bool>("get");
    QTest::newRow("head-owner-remove") << 1 << true << true << false;
    QTest::newRow("head-owner-insert") << 1 << false << true << false;
    QTest::newRow("head-reply-remove") << 2 << true << true << false;
    QTest::newRow("head-reply-insert") << 2 << false << true << false;
    QTest::newRow("head-cache-remove") << 3 << true << true << false;
    QTest::newRow("head-cache-insert") << 3 << false << true << false;
    QTest::newRow("head-surviving-update") << 0 << false << true << false;
    QTest::newRow("head-surviving-invalidation") << 0 << true << true << false;
    QTest::newRow("head-cache-miss") << 0 << false << false << false;
    QTest::newRow("get-owner-limit") << 1 << false << true << true;
    QTest::newRow("get-reply-limit") << 2 << false << true << true;
    QTest::newRow("get-cache-limit") << 3 << false << true << true;
    QTest::newRow("get-surviving-limit") << 0 << false << true << true;
}

void TestQCNetworkCacheIntegration::cacheStoreLifetime()
{
    QFETCH(int, destroyTarget);
    QFETCH(bool, mismatch);
    QFETCH(bool, hit);
    QFETCH(bool, get);
    const QByteArray etag = mismatch ? "\"v2\"" : "\"v1\"";
    const HttpScriptServer::Response
        response{"HTTP/1.1 200 OK\r\nETag: " + etag
                     + "\r\nContent-Length: 3\r\nCache-Control: max-age=60\r\nX-Head: final\r\n"
                       "Connection: close\r\n\r\n",
                 get ? QByteArray("abc") : QByteArray()};
    HttpScriptServer server({response});
    QVERIFY(server.start());
    StoreLifetimeObservation observation;
    observation.destroyOnLimit             = get;
    QPointer<QCNetworkAccessManager> owner = new QCNetworkAccessManager;
    const auto cleanupOwner                = qScopeGuard([&owner] { delete owner.data(); });
    QPointer<StoreLifetimeCache> cache     = new StoreLifetimeCache(observation, owner);
    owner->setCache(cache);
    QCNetworkRequest request(server.url());
    request.setCachePolicy(QCNetworkCachePolicy::PreferNetwork);
    const auto key = requestKeyFor(request);
    if (hit) {
        QCNetworkCacheMetadata metadata;
        metadata.setUrl(request.url());
        metadata.setStatusCode(200);
        metadata.setRawHeaders({{"ETag", "\"v1\""}, {"Content-Length", "3"}});
        cache->insert(key, "abc", metadata);
    }
    QPointer<QCNetworkReply> reply = get ? owner->get(request) : owner->head(request);
    QVERIFY(reply);
    observation.destroyTarget = destroyTarget == 1   ? owner.data()
                                : destroyTarget == 2 ? static_cast<QObject *>(reply.data())
                                : destroyTarget == 3 ? static_cast<QObject *>(cache.data())
                                                     : nullptr;
    connect(reply, &QCNetworkReply::stateChanged, this, [&observation](ReplyState state) {
        observation.armed = state == ReplyState::Finished;
    });
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    QTRY_VERIFY_WITH_TIMEOUT(!reply || finished.size() == 1, 5000);
    QCOMPARE(server.requests().size(), 1);
    QCOMPARE(observation.lookups, get ? 0 : 1);
    QCOMPARE(observation.limits, get ? 1 : 0);
    QCOMPARE(finished.size(), destroyTarget == 1 || destroyTarget == 2 ? 0 : 1);
    QCOMPARE(observation.inserts, destroyTarget == 0 && hit && !mismatch ? 1 : 0);
    QCOMPARE(observation.removals, destroyTarget == 0 && hit && mismatch ? 1 : 0);
    if (destroyTarget != 0) {
        QVERIFY(observation.destroyTarget.isNull());
    } else {
        const auto entry = cache->QCNetworkMemoryCache::lookup(key,
                                                               QCNetworkCacheReadMode::AllowStale);
        QCOMPARE(entry.hit(), hit && !mismatch);
        if (entry.hit()) {
            QCOMPARE(entry.body(), QByteArray("abc"));
            QCOMPARE(entry.metadata().headers().value("x-head"), QByteArray("final"));
        }
    }
}

void TestQCNetworkCacheIntegration::cachedExecutionOnce_data()
{
    QTest::addColumn<bool>("explicitExecute");
    QTest::addColumn<bool>("cancel");
    QTest::newRow("queued") << false << false;
    QTest::newRow("explicit-and-queued") << true << false;
    QTest::newRow("cancel-pending-replay") << true << true;
}

void TestQCNetworkCacheIntegration::cachedExecutionOnce()
{
    QFETCH(bool, explicitExecute);
    QFETCH(bool, cancel);
    m_manager->setCache(m_cache);
    HttpScriptServer server({});
    QVERIFY(server.start());
    QCNetworkRequest request(server.url());
    request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    QCNetworkCacheMetadata meta;
    meta.setUrl(request.url());
    m_cache->insert(requestKeyFor(request), "abcdef", meta);
    auto *reply = m_manager->get(request);
    QVERIFY(reply);
    QSignalSpy ready(reply, &QCNetworkReply::readyRead);
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    if (explicitExecute) {
        reply->execute();
        QCOMPARE(ready.size(), 0);
        QCOMPARE(reply->bytesAvailable(), 0);
        QVERIFY(!reply->readAll().has_value());
    }
    if (cancel) {
        reply->cancel();
    }
    QTRY_COMPARE(finished.size(), 1);
    QCoreApplication::processEvents();
    QCOMPARE(finished.size(), 1);
    QCOMPARE(ready.size(), cancel ? 0 : 1);
    QCOMPARE(reply->readAll().value(), cancel ? QByteArray() : QByteArray("abcdef"));
    QCOMPARE(server.connectionCount(), 0);
}

void TestQCNetworkCacheIntegration::cacheInsertDestroyingReply_data()
{
    QTest::addColumn<bool>("destroyInInsert");
    QTest::newRow("destroy-reply") << true;
    QTest::newRow("surviving-reply") << false;
}

void TestQCNetworkCacheIntegration::cacheInsertDestroyingReply()
{
    QFETCH(bool, destroyInInsert);
    class NotifyingCache final : public QCNetworkMemoryCache
    {
    public:
        QPointer<QCNetworkReply> target;
        int inserts = 0;
        void insert(const QCNetworkCacheRequestKey &key,
                    const QByteArray &data,
                    const QCNetworkCacheMetadata &meta) override
        {
            QCNetworkMemoryCache::insert(key, data, meta);
            ++inserts;
            if (target) {
                delete target.data(); // 同步通知中销毁正在完成的 reply。
            }
        }
    } cache;
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(&cache);
    const QUrl url = server.url(QStringLiteral("/insert-destroys-reply"));
    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    auto *reply = m_manager->get(request);
    const QPointer<QCNetworkReply> safeReply(reply);
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    cache.target = destroyInInsert ? reply : nullptr;
    if (destroyInInsert) {
        QTRY_VERIFY_WITH_TIMEOUT(safeReply.isNull(), 5000);
    } else {
        QVERIFY(waitForFinished(reply));
        QCOMPARE(reply->error(), NetworkError::NoError);
        reply->deleteLater();
    }
    QCOMPARE(cache.inserts, 1);
    QCOMPARE(finished.count(), destroyInInsert ? 0 : 1);
    const auto cached = cache.lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale);
    QVERIFY(cached.hit());
    QCOMPARE(cached.body(), QByteArrayLiteral("default"));
    QCOMPARE(server.requestCount(), 1);
}

void TestQCNetworkCacheIntegration::testDateAgeCanMakeMaxAgeResponseStale()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/age-stale"));
    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

    auto *firstReply = m_manager->get(request);
    QVERIFY(waitForFinished(firstReply));
    QCOMPARE(firstReply->readAll().value(), QByteArrayLiteral("age-stale:1"));
    firstReply->deleteLater();

    auto *secondReply = m_manager->get(request);
    QVERIFY(waitForFinished(secondReply));
    QCOMPARE(secondReply->readAll().value(), QByteArrayLiteral("age-stale:2"));
    QCOMPARE(server.requestCount(), 2);
    secondReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testAgeInt64MaxIsStaleWithoutOverflow()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/age-int64-max"));
    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

    auto *firstReply = m_manager->get(request);
    QVERIFY(waitForFinished(firstReply));
    QCOMPARE(firstReply->readAll().value(), QByteArrayLiteral("age-int64-max:1"));
    firstReply->deleteLater();

    auto *secondReply = m_manager->get(request);
    QVERIFY(waitForFinished(secondReply));
    QCOMPARE(secondReply->readAll().value(), QByteArrayLiteral("age-int64-max:2"));
    QCOMPARE(server.requestCount(), 2);
    secondReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testCacheHitUpdatesObservableAgeHeader()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/age-hit"));
    QCNetworkRequest networkRequest(url);
    auto *networkReply = m_manager->get(networkRequest);
    QVERIFY(waitForFinished(networkReply));
    QCOMPARE(networkReply->readAll().value(), QByteArrayLiteral("age-hit"));
    networkReply->deleteLater();

    QCNetworkRequest cacheOnly(url);
    cacheOnly.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cacheReply = m_manager->get(cacheOnly);
    QVERIFY(waitForFinished(cacheReply));
    QCOMPARE(cacheReply->error(), NetworkError::NoError);
    bool ok       = false;
    const int age = cacheReply->rawHeader(QByteArrayLiteral("Age")).toInt(&ok);
    QVERIFY(ok);
    QVERIFY2(age >= 25, qPrintable(QStringLiteral("Age header was %1").arg(age)));
    QCOMPARE(server.requestCount(), 1);
    cacheReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testPreferNetworkFallsBackBeforeResponseIsVisible()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    const QUrl url = server.url(QStringLiteral("/prefer-network-fallback"));

    QCNetworkRequest firstRequest(url);
    auto *firstReply = m_manager->get(firstRequest);
    QVERIFY(waitForFinished(firstReply));
    QCOMPARE(firstReply->readAll().value(), QByteArrayLiteral("cached-fallback"));
    firstReply->deleteLater();

    QCNetworkRequest retryRequest(url);
    retryRequest.setCachePolicy(QCNetworkCachePolicy::PreferNetwork);
    auto *retryReply = m_manager->get(retryRequest);
    QVERIFY(waitForFinished(retryReply));
    QCOMPARE(retryReply->error(), NetworkError::NoError);
    QCOMPARE(retryReply->readAll().value(), QByteArrayLiteral("cached-fallback"));
    QCOMPARE(server.requestCount(), 2);
    retryReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testPreferNetworkDoesNotFallbackAfterPartialBody()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    const QUrl url = server.url(QStringLiteral("/prefer-network-partial"));

    QCNetworkRequest firstRequest(url);
    auto *firstReply = m_manager->get(firstRequest);
    QVERIFY(waitForFinished(firstReply));
    QCOMPARE(firstReply->readAll().value(), QByteArrayLiteral("cached-body"));
    firstReply->deleteLater();

    QCNetworkRequest retryRequest(url);
    retryRequest.setCachePolicy(QCNetworkCachePolicy::PreferNetwork);
    auto *retryReply = m_manager->get(retryRequest);
    QByteArray streamedBody;
    connect(retryReply, &QCNetworkReply::readyRead, this, [&streamedBody, retryReply]() {
        streamedBody += retryReply->readAll().value_or(QByteArray());
    });
    QVERIFY(waitForFinished(retryReply));
    QVERIFY(retryReply->error() != NetworkError::NoError);
    QCOMPARE(streamedBody, QByteArrayLiteral("partial"));
    QCOMPARE(server.requestCount(), 2);
    retryReply->deleteLater();
}

void TestQCNetworkCacheIntegration::forcedRevalidation_data()
{
    using Policy = QCNetworkCachePolicy;
    QTest::addColumn<Policy>("policy");
    QTest::addColumn<QByteArray>("responseControl");
    QTest::addColumn<QByteArray>("requestControl");
    QTest::addColumn<bool>("canReplay");
    const QByteArray fresh("max-age=120");
    const QByteArray expired("max-age=60");
    const QByteArray noCache("no-cache");
    const QByteArray maxZero("max-age=0");
    for (const auto &response : {fresh, noCache, maxZero}) {
        for (const auto &request : {QByteArray(), noCache, maxZero, QByteArray("no-store")}) {
            QTest::addRow("fallback-%s-%s", response.constData(), request.constData())
                << Policy::PreferNetwork << response << request
                << (response == fresh && request.isEmpty());
        }
    }
    for (const auto &response : {noCache, maxZero, expired}) {
        QTest::addRow("only-%s", response.constData())
            << Policy::OnlyCache << response << QByteArray() << (response == expired);
        QTest::addRow("always-%s", response.constData())
            << Policy::AlwaysCache << response << QByteArray() << (response == expired);
        QTest::addRow("prefer-%s", response.constData())
            << Policy::PreferCache << response << QByteArray() << false;
    }
    QTest::newRow("ordinary-expiry") << Policy::PreferNetwork << expired << QByteArray() << true;
    QTest::newRow("miss") << Policy::PreferNetwork << QByteArray() << QByteArray() << false;
    QTest::newRow("network-only") << Policy::OnlyNetwork << fresh << QByteArray() << false;
}

void TestQCNetworkCacheIntegration::forcedRevalidation()
{
    QFETCH(QCNetworkCachePolicy, policy);
    QFETCH(QByteArray, responseControl);
    QFETCH(QByteArray, requestControl);
    QFETCH(bool, canReplay);
    HttpScriptServer server({}); // 收到请求后、发响应头前断线。
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    QCNetworkRequest request(server.url());
    request.setCachePolicy(policy);
    if (!responseControl.isEmpty()) {
        const auto key  = requestKeyFor(request);
        const auto age  = responseControl == "max-age=60" ? "120" : "0";
        const auto meta = Internal::buildCacheMetadata(key,
                                                       200,
                                                       {{"Cache-Control", responseControl},
                                                        {"Age", age},
                                                        {"Retry-After", "2"}});
        m_cache->insert(key, "cached", meta);
        QVERIFY(m_cache->lookup(key, QCNetworkCacheReadMode::AllowStale).hit());
    }
    if (!requestControl.isEmpty()) {
        request.setRawHeader("Cache-Control", requestControl);
    }
    auto *reply = m_manager->get(request);
    QVERIFY(!reply->diagnosticCurlCode().has_value());
    QVERIFY(!reply->libcurlRetryAfterSeconds().has_value());
    QVERIFY(waitForFinished(reply));
    const bool offline = policy == QCNetworkCachePolicy::OnlyCache;
    const bool direct  = policy == QCNetworkCachePolicy::AlwaysCache && canReplay;
    QCOMPARE(server.requests().size(), offline || direct ? 0 : 1);
    const std::optional<int> native = offline || direct ? std::nullopt : std::optional(52);
    const auto nativeDelay          = offline || direct ? std::nullopt
                                                        : std::optional(std::chrono::seconds(0));
    const auto finalDelay           = canReplay ? std::optional(std::chrono::milliseconds(2000))
                                                : std::nullopt;
    QCOMPARE(reply->diagnosticCurlCode(), native);
    QCOMPARE(reply->libcurlRetryAfterSeconds(), nativeDelay);
    QCOMPARE(reply->finalResponseRetryAfter(), finalDelay);
    QCOMPARE(reply->bytesReceived(), 0);
    if (canReplay) {
        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(reply->readAll().value(), QByteArray("cached"));
    } else if (offline) {
        QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    } else {
        QVERIFY(reply->error() != NetworkError::NoError);
        QVERIFY(reply->readAll()->isEmpty());
    }
}

void TestQCNetworkCacheIntegration::callerConditions_data()
{
    using Policy  = QCNetworkCachePolicy;
    using Headers = QList<RawHeaderPair>;
    QTest::addColumn<Policy>("policy");
    QTest::addColumn<bool>("stale");
    QTest::addColumn<Headers>("fields");
    QTest::addColumn<int>("status");
    QTest::addColumn<bool>("head");
    QTest::addColumn<bool>("typedRange");
    QTest::addColumn<bool>("cacheHit");
    const auto row = [](const QByteArray &name,
                        Policy policy,
                        bool stale,
                        const Headers &fields,
                        int status,
                        bool head       = false,
                        bool typedRange = false,
                        bool cacheHit   = false) {
        QTest::newRow(name.constData())
            << policy << stale << fields << status << head << typedRange << cacheHit;
    };
    const RawHeaderPair tag{"If-None-Match", "\"caller\""};
    const RawHeaderPair date{"If-Modified-Since", "Mon, 07 Nov 1994 08:49:37 GMT"};
    const RawHeaderPair noStore{"Cache-Control", "no-store"};
    const Headers tags{{"If-None-Match", "\"alpha\""}, {"if-NONE-match", "\"beta\""}};
    const Headers dates{date, {"if-MODIFIED-since", "Tue, 08 Nov 1994 08:49:37 GMT"}};
    for (const bool stale : {false, true}) {
        const QByteArray age = stale ? "stale" : "fresh";
        row("prefer-" + age, Policy::PreferCache, stale, tags, 304);
        row("always-" + age, Policy::AlwaysCache, stale, dates, 304, true);
        row("fallback-" + age, Policy::PreferNetwork, stale, tags, 0);
        row("network-" + age, Policy::OnlyNetwork, stale, tags, 200);
        row("offline-" + age, Policy::OnlyCache, stale, dates, 0, true);
        row("no-store-" + age, Policy::PreferCache, stale, {noStore}, 200);
    }
    row("both",
        Policy::PreferCache,
        true,
        {tags.first(), date, tags.last(), {"Cache-Control", "no-cache"}},
        304);
    row("date", Policy::PreferCache, true, {date}, 304, true);
    row("tag-head", Policy::PreferCache, false, {tag}, 304, true);
    row("empty-tag", Policy::PreferCache, true, {{tag.first, {}}}, 200);
    row("empty-date", Policy::PreferCache, true, {{date.first, {}}}, 200);
    row("empty-match-offline", Policy::OnlyCache, false, {{"IF-Match", {}}}, 0);
    row("empty-unmodified-fallback",
        Policy::PreferNetwork,
        false,
        {{"IF-Unmodified-Since", {}}},
        0,
        true);
    row("match",
        Policy::PreferCache,
        false,
        {{"If-Match", tag.second}, {"if-MATCH", "\"other\""}},
        412);
    row("unmodified",
        Policy::PreferCache,
        true,
        {{"If-Unmodified-Since", date.second}, {"IF-unmodified-since", date.second}},
        412,
        true);
    row("range", Policy::PreferCache, false, {{"If-Range", tag.second}}, 200, false, true);
    row("raw-range",
        Policy::PreferCache,
        false,
        {{"rAnGe", "bytes=1-2"}, {"If-Range", tag.second}},
        200);
    row("repeated-range",
        Policy::PreferCache,
        false,
        {{"Range", "bytes=1-2"},
         {"range", "bytes=3-4"},
         {"If-Range", tag.second},
         {"if-range", "\"other\""}},
        200);
    row("empty-if-range-offline", Policy::OnlyCache, false, {{"if-range", {}}}, 0, false, true);
    row("suppressed-range",
        Policy::OnlyCache,
        false,
        {{"Range", {}}, {"If-Range", tag.second}},
        200,
        false,
        true,
        true);
    row("if-range-without-range",
        Policy::OnlyCache,
        false,
        {{"If-Range", tag.second}},
        200,
        false,
        false,
        true);
    row("head-if-range",
        Policy::OnlyCache,
        false,
        {{"Range", "bytes=1-2"}, {"If-Range", tag.second}},
        200,
        true,
        false,
        true);
    row("no-store-explicit", Policy::PreferCache, true, {noStore, tag}, 200);
    row("no-store-offline", Policy::OnlyCache, false, {noStore}, 0);
    row("no-store-fallback", Policy::PreferNetwork, true, {noStore}, 0);
}

void TestQCNetworkCacheIntegration::callerConditions()
{
    QFETCH(QCNetworkCachePolicy, policy);
    QFETCH(bool, stale);
    QFETCH(QList<RawHeaderPair>, fields);
    QFETCH(int, status);
    QFETCH(bool, head);
    QFETCH(bool, typedRange);
    QFETCH(bool, cacheHit);
    QList<HttpScriptServer::Response> responses;
    if (status != 0 && !cacheHit) {
        responses.append(HttpScriptServer::response(status, status == 200 ? "new" : ""));
    }
    HttpScriptServer server(responses);
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    QCNetworkRequest request(server.url());
    request.setCachePolicy(policy);
    if (typedRange) {
        request.setRange(1, 2);
    }
    QList<RawHeaderPair> expected;
    QList<QByteArray> expectedRanges;
    bool hasRawRange = false;
    for (const auto &[name, value] : fields) {
        request.appendRawHeader(name, value);
        const auto normalizedName = name.toLower();
        if (normalizedName.startsWith("if-") && !value.isEmpty()) {
            expected.append({normalizedName, value});
        }
        if (normalizedName == "range") {
            hasRawRange = true;
            if (!value.trimmed().isEmpty()) {
                expectedRanges.append(value.trimmed());
            }
        }
    }
    if (!hasRawRange && typedRange) {
        expectedRanges.append("bytes=1-2");
    }
    const auto key = requestKeyFor(request);
    m_cache->insert(key, "English", englishMetadata(key, stale));
    auto *reply = head ? m_manager->head(request) : m_manager->get(request);
    QVERIFY(!reply->isFinished());
    QVERIFY(!reply->diagnosticCurlCode().has_value());
    QVERIFY(waitForFinished(reply));
    const bool offline = policy == QCNetworkCachePolicy::OnlyCache;
    QCOMPARE(server.requests().size(), offline || cacheHit ? 0 : 1);
    if (cacheHit) {
        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(reply->httpStatusCode(), 200);
    } else if (offline) {
        QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    } else {
        QCOMPARE(wireConditions(server.requests().first()), expected);
        QCOMPARE(wireHeaderValues(server.requests().first(), "range"), expectedRanges);
        QCOMPARE(reply->httpStatusCode(), status);
        QCOMPARE(reply->error() == NetworkError::NoError, status == 200 || status == 304);
    }
    const std::optional<int> native = offline || cacheHit ? std::nullopt
                                                          : std::optional(status == 0 ? 52 : 0);
    QCOMPARE(reply->diagnosticCurlCode(), native);
    QByteArray expectedBody;
    if (!head && status == 200) {
        expectedBody = cacheHit ? QByteArray("English") : QByteArray("new");
    }
    QCOMPARE(reply->readAll().value(), expectedBody);
    const bool stored = !head && !cacheHit && status == 200
                        && policy != QCNetworkCachePolicy::OnlyNetwork
                        && request.rawHeader("Cache-Control") != "no-store";
    const auto entry  = m_cache->lookup(key, QCNetworkCacheReadMode::AllowStale);
    QCOMPARE(entry.body(), stored ? QByteArray("new") : QByteArray("English"));
}

void TestQCNetworkCacheIntegration::automaticValidation_data()
{
    QTest::addColumn<QByteArray>("fields");
    QTest::addColumn<bool>("conflict");
    QTest::addColumn<bool>("detach");
    QTest::addColumn<int>("finalDelayMs");
    QTest::addColumn<int>("nativeDelaySeconds");
    const QByteArray match("ETag: \"one\"\r\n");
    const QByteArray advice("Retry-After: 7\r\n");
    QTest::newRow("matching") << match + advice << false << false << 7000 << 7;
    QTest::newRow("not-restated") << QByteArray() << false << false << 2000 << 0;
    QTest::newRow("conflict") << QByteArray("ETag: \"two\"\r\n") + advice << true << false << 7000
                              << 7;
    QTest::newRow("empty-message-length") << match + "Content-Length: 0\r\n"
                                          << false << false << 2000 << 0;
    QTest::newRow("detached-before-execute") << match + advice << false << true << 7000 << 7;
    QTest::newRow("network-zero") << match + "Retry-After: 0\r\n" << false << false << 0 << 0;
    QTest::newRow("network-invalid") << match + "Retry-After: invalid\r\n"
                                     << false << false << -1 << 0;
}

void TestQCNetworkCacheIntegration::automaticValidation()
{
    QFETCH(QByteArray, fields);
    QFETCH(bool, conflict);
    QFETCH(bool, detach);
    QFETCH(int, finalDelayMs);
    QFETCH(int, nativeDelaySeconds);
    HttpScriptServer server({HttpScriptServer::response(304, {}, fields)});
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    QCNetworkRequest request(server.url());
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    const auto key = requestKeyFor(request);
    auto metadata  = englishMetadata(key, true);
    metadata.setHeader("Retry-After", "2");
    m_cache->insert(key, "English", metadata);
    auto *reply = m_manager->get(request);
    QSignalSpy ready(reply, &QCNetworkReply::readyRead);
    qint64 receivedAtReady = -1;
    connect(reply, &QCNetworkReply::readyRead, this, [&] {
        receivedAtReady = reply->bytesReceived();
    });
    QVERIFY(!reply->diagnosticCurlCode().has_value());
    QVERIFY(!reply->libcurlRetryAfterSeconds().has_value());
    if (detach) {
        m_manager->setCache(nullptr);
    }
    QVERIFY(waitForFinished(reply));
    QCOMPARE(server.requests().size(), 1);
    const QList<RawHeaderPair> expected{{"if-none-match", "\"one\""},
                                        {"if-modified-since", "Sun, 06 Nov 1994 08:49:37 GMT"}};
    QCOMPARE(wireConditions(server.requests().first()), expected);
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->httpStatusCode(), conflict ? 304 : 200);
    QCOMPARE(ready.size(), conflict ? 0 : 1);
    QCOMPARE(receivedAtReady, conflict ? -1 : 0);
    QCOMPARE(reply->bytesReceived(), 0);
    QCOMPARE(reply->diagnosticCurlCode(), std::optional<int>(0));
    QCOMPARE(reply->libcurlRetryAfterSeconds(),
             std::optional(std::chrono::seconds(nativeDelaySeconds)));
    const auto finalDelay = finalDelayMs < 0
                                ? std::nullopt
                                : std::optional(std::chrono::milliseconds(finalDelayMs));
    QCOMPARE(reply->finalResponseRetryAfter(), finalDelay);
    QCOMPARE(reply->readAll().value(), conflict ? QByteArray() : QByteArray("English"));
    if (!conflict) {
        QCOMPARE(reply->rawHeader("Content-Length"), QByteArray("7"));
        QCOMPARE(reply->rawHeader("ETag"), QByteArray("\"one\""));
    }
    const auto entry = m_cache->lookup(key, QCNetworkCacheReadMode::AllowStale);
    QCOMPARE(entry.body(), QByteArray("English"));
    QCOMPARE(entry.metadata().headers().value("etag"), QByteArray("\"one\""));
    QCOMPARE(entry.metadata().headers().value("content-length"), QByteArray("7"));
    QCOMPARE(entry.metadata().isValid(), !detach && !conflict);
}

void TestQCNetworkCacheIntegration::testNoCacheResponseIsRevalidated()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/nocache"));
    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

    auto *firstReply = m_manager->get(request);
    QVERIFY(waitForFinished(firstReply));
    const auto firstBody = firstReply->readAll();
    QVERIFY(firstBody.has_value());
    firstReply->deleteLater();

    auto *secondReply = m_manager->get(request);
    QVERIFY(waitForFinished(secondReply));
    QCOMPARE(secondReply->httpStatusCode(), 200);
    const auto secondBody = secondReply->readAll();
    QVERIFY(secondBody.has_value());
    QCOMPARE(secondBody.value(), firstBody.value());
    secondReply->deleteLater();

    QCOMPARE(server.requestCount(), 2);
    QCOMPARE(server.lastIfNoneMatch(), QByteArray("\"nocache-v1\""));
    QCOMPARE(server.lastResponseStatus(), 304);
}

void TestQCNetworkCacheIntegration::testRequestNoCacheBypassesFreshHit()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    QCNetworkRequest initial(server.url(QStringLiteral("/request-no-cache")));
    initial.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    auto *initialReply = m_manager->get(initial);
    QVERIFY(waitForFinished(initialReply));
    QCOMPARE(initialReply->error(), NetworkError::NoError);
    QCOMPARE(server.requestCount(), 1);
    initialReply->deleteLater();

    QCNetworkRequest revalidate(initial.url());
    revalidate.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    revalidate.appendRawHeader("Cache-Control", "no-cache")
        .appendRawHeader("cache-control", "max-age=60");
    auto *revalidateReply = m_manager->get(revalidate);
    QVERIFY(waitForFinished(revalidateReply));
    QCOMPARE(revalidateReply->error(), NetworkError::NoError);
    QCOMPARE(server.requestCount(), 2);
    revalidateReply->deleteLater();
}

void TestQCNetworkCacheIntegration::repeatedRequestFields_data()
{
    QTest::addColumn<QList<RawHeaderPair>>("fields");
    QTest::addColumn<QByteArray>("vary");
    QTest::addColumn<bool>("stored");
    QTest::newRow("no-store") << QList<RawHeaderPair>{{"Cache-Control", "no-store"},
                                                      {"cache-control", "max-age=60"}}
                              << QByteArray() << false;
    QTest::newRow("authorization")
        << QList<RawHeaderPair>{{"Authorization", "synthetic"}, {"authorization", {}}}
        << QByteArray() << false;
    QTest::newRow("vary-duplicate")
        << QList<RawHeaderPair>{{"X-Edition", "one"}, {"x-edition", "two"}}
        << QByteArray("X-Edition") << false;
    QTest::newRow("vary-single") << QList<RawHeaderPair>{{"X-Edition", "two"}}
                                 << QByteArray("X-Edition") << true;
    QTest::newRow("duplicate-unrelated-to-vary")
        << QList<RawHeaderPair>{{"X-Edition", "one"}, {"x-edition", "two"}} << QByteArray() << true;
}

void TestQCNetworkCacheIntegration::repeatedRequestFields()
{
    QFETCH(QList<RawHeaderPair>, fields);
    QFETCH(QByteArray, vary);
    QFETCH(bool, stored);
    const auto headers = QByteArray("Cache-Control: max-age=60\r\n")
                         + (vary.isEmpty() ? QByteArray() : "Vary: " + vary + "\r\n");
    HttpScriptServer server({HttpScriptServer::response(200, "network", headers)});
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    QCNetworkRequest request(server.url());
    for (const auto &[name, value] : fields) {
        request.appendRawHeader(name, value);
    }
    auto *network = m_manager->get(request);
    QVERIFY(waitForFinished(network));
    QCOMPARE(network->error(), NetworkError::NoError);
    // 多值维度既不能入库，也不能误命中已经存在的单值变体。
    QCNetworkRequest single(server.url());
    if (!vary.isEmpty()) {
        single.setRawHeader(vary, "two");
    }
    single.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cached = m_manager->get(single);
    QVERIFY(waitForFinished(cached));
    QCOMPARE(cached->error(), stored ? NetworkError::NoError : NetworkError::InvalidRequest);
    if (!vary.isEmpty()) {
        const auto key = requestKeyFor(single);
        m_cache->insert(key,
                        "single",
                        Internal::buildCacheMetadata(key,
                                                     200,
                                                     {{"Cache-Control", "max-age=60"},
                                                      {"Vary", vary}}));
        request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
        auto *duplicate = m_manager->get(request);
        QVERIFY(waitForFinished(duplicate));
        QCOMPARE(duplicate->error(), stored ? NetworkError::NoError : NetworkError::InvalidRequest);
    }
    QCOMPARE(server.requests().size(), 1);
}

void TestQCNetworkCacheIntegration::testRequestNoStorePreventsResponseStorage()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    QCNetworkRequest networkRequest(server.url(QStringLiteral("/request-no-store")));
    networkRequest.setCachePolicy(QCNetworkCachePolicy::PreferNetwork);
    networkRequest.setRawHeader(QByteArrayLiteral("Cache-Control"), QByteArrayLiteral("no-store"));
    auto *networkReply = m_manager->get(networkRequest);
    QVERIFY(waitForFinished(networkReply));
    QCOMPARE(networkReply->error(), NetworkError::NoError);
    QCOMPARE(server.requestCount(), 1);
    networkReply->deleteLater();

    QCNetworkRequest cacheOnly(networkRequest.url());
    cacheOnly.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cacheReply = m_manager->get(cacheOnly);
    QVERIFY(waitForFinished(cacheReply));
    QCOMPARE(cacheReply->error(), NetworkError::InvalidRequest);
    QCOMPARE(server.requestCount(), 1);
    cacheReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testStreamingReadDoesNotTruncateCachedBody()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/streaming-cache"));
    QCNetworkRequest networkRequest(url);
    networkRequest.setCachePolicy(QCNetworkCachePolicy::PreferNetwork);
    auto *networkReply = m_manager->get(networkRequest);
    QByteArray streamedBody;
    connect(networkReply, &QCNetworkReply::readyRead, this, [&streamedBody, networkReply]() {
        const auto chunk = networkReply->readAll();
        if (chunk.has_value()) {
            streamedBody.append(chunk.value());
        }
    });
    QVERIFY(waitForFinished(networkReply));
    QCOMPARE(networkReply->error(), NetworkError::NoError);
    QCOMPARE(streamedBody, QByteArrayLiteral("default"));
    QCOMPARE(server.requestCount(), 1);
    networkReply->deleteLater();

    QCNetworkRequest cacheOnly(url);
    cacheOnly.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cacheReply = m_manager->get(cacheOnly);
    QVERIFY(waitForFinished(cacheReply));
    QCOMPARE(cacheReply->error(), NetworkError::NoError);
    QCOMPARE(cacheReply->readAll().value(), QByteArrayLiteral("default"));
    QCOMPARE(server.requestCount(), 1);
    cacheReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testCachedResponsePreservesOrderedRawHeaders()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/raw-headers"));
    QList<RawHeaderPair> networkHeaders;
    for (const auto policy : {QCNetworkCachePolicy::PreferCache, QCNetworkCachePolicy::OnlyCache}) {
        QCNetworkRequest request(url);
        request.setCachePolicy(policy);
        auto *reply = m_manager->get(request);
        QVERIFY(reply->rawHeaders().isEmpty());
        QVERIFY(reply->rawHeaderData().isEmpty());
        QVERIFY(reply->rawHeader("X-Test").isEmpty());
        QVERIFY(!reply->hasRawHeader("X-Test"));

        QList<RawHeaderPair> headers;
        QByteArray block;
        QObject context;
        connect(reply, &QCNetworkReply::readyRead, &context, [&] {
            QCOMPARE(reply->httpStatusCode(), 200);
            QVERIFY(reply->hasRawHeader("X-Test"));
            QCOMPARE(reply->rawHeader("X-Test"), QByteArray("visible"));
            headers = reply->rawHeaders();
            block   = reply->rawHeaderData();
        });
        QVERIFY(waitForFinished(reply));
        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(reply->httpStatusCode(), 200);
        QVERIFY(reply->hasRawHeader("X-Test"));
        QCOMPARE(reply->rawHeader("X-Test"), QByteArray("visible"));
        QCOMPARE(block, reply->rawHeaderData());
        QVERIFY(block.contains("X-Dupe: first\r\nx-dupe: second\r\n"));
        QCOMPARE(headers, reply->rawHeaders());
        QCOMPARE(headers.count(RawHeaderPair("X-Dupe", "first")), 1);
        QCOMPARE(headers.count(RawHeaderPair("x-dupe", "second")), 1);
        if (policy == QCNetworkCachePolicy::PreferCache) {
            networkHeaders = headers;
        } else {
            QVERIFY(reply->hasRawHeader("Age"));
            headers.removeIf([](const RawHeaderPair &header) {
                return header.first.compare("age", Qt::CaseInsensitive) == 0;
            });
            QCOMPARE(headers, networkHeaders);
        }
    }
    QCOMPARE(server.requestCount(), 1);
}

void TestQCNetworkCacheIntegration::testSensitiveResponseIsNotStored()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    const QUrl url = server.url(QStringLiteral("/sensitive-headers"));
    QCNetworkRequest networkRequest(url);
    auto *networkReply = m_manager->get(networkRequest);
    QVERIFY(waitForFinished(networkReply));
    QCOMPARE(networkReply->error(), NetworkError::NoError);
    QCOMPARE(networkReply->rawHeader(QByteArrayLiteral("Set-Cookie")),
             QByteArrayLiteral("session=response-secret; HttpOnly"));
    QCOMPARE(server.requestCount(), 1);
    networkReply->deleteLater();

    QCNetworkRequest cacheOnly(url);
    cacheOnly.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cacheReply = m_manager->get(cacheOnly);
    QVERIFY(waitForFinished(cacheReply));
    QCOMPARE(cacheReply->error(), NetworkError::InvalidRequest);
    QCOMPARE(server.requestCount(), 1);
    cacheReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testEarlierNoStoreLinePreventsStorage()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    QCNetworkRequest networkRequest(server.url(QStringLiteral("/multi-cache-control")));
    auto *networkReply = m_manager->get(networkRequest);
    QVERIFY(waitForFinished(networkReply));
    QCOMPARE(networkReply->error(), NetworkError::NoError);
    QCOMPARE(networkReply->readAll().value(), QByteArrayLiteral("not-stored"));
    networkReply->deleteLater();

    QCNetworkRequest cacheOnly(networkRequest.url());
    cacheOnly.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cacheReply = m_manager->get(cacheOnly);
    QVERIFY(waitForFinished(cacheReply));
    QCOMPARE(cacheReply->error(), NetworkError::InvalidRequest);
    QCOMPARE(server.requestCount(), 1);
    cacheReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testDuplicateDateAgePreventsStorage()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    QCNetworkRequest networkRequest(server.url(QStringLiteral("/duplicate-date-age")));
    auto *networkReply = m_manager->get(networkRequest);
    QVERIFY(waitForFinished(networkReply));
    QCOMPARE(networkReply->error(), NetworkError::NoError);
    QCOMPARE(networkReply->readAll().value(), QByteArrayLiteral("conflicting-single-values"));
    networkReply->deleteLater();

    QCNetworkRequest cacheOnly(networkRequest.url());
    cacheOnly.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cacheReply = m_manager->get(cacheOnly);
    QVERIFY(waitForFinished(cacheReply));
    QCOMPARE(cacheReply->error(), NetworkError::InvalidRequest);
    QCOMPARE(server.requestCount(), 1);
    cacheReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testVaryUsesConfiguredReferer()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    const QUrl url = server.url(QStringLiteral("/vary-referer"));

    QCNetworkRequest firstRequest(url);
    firstRequest.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    firstRequest.setReferer(QStringLiteral("https://first.example/source"));
    auto *firstReply = m_manager->get(firstRequest);
    QVERIFY(waitForFinished(firstReply));
    QCOMPARE(firstReply->readAll().value(),
             QByteArrayLiteral("referer:https://first.example/source"));
    firstReply->deleteLater();

    QCNetworkRequest secondRequest(url);
    secondRequest.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    secondRequest.setReferer(QStringLiteral("https://second.example/source"));
    auto *secondReply = m_manager->get(secondRequest);
    QVERIFY(waitForFinished(secondReply));
    QCOMPARE(secondReply->readAll().value(),
             QByteArrayLiteral("referer:https://second.example/source"));
    QCOMPARE(server.requestCount(), 2);
    secondReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testVaryUsesConfiguredAcceptEncoding()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    const QUrl url = server.url(QStringLiteral("/vary-encoding"));

    QCNetworkRequest firstRequest(url);
    firstRequest.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    firstRequest.setAutoDecompressionEnabled(true);
    firstRequest.setAcceptedEncodings({QStringLiteral("gzip")});
    auto *firstReply = m_manager->get(firstRequest);
    QVERIFY(waitForFinished(firstReply));
    QCOMPARE(firstReply->readAll().value(), QByteArrayLiteral("encoding:gzip"));
    firstReply->deleteLater();

    QCNetworkRequest secondRequest(url);
    secondRequest.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    secondRequest.setAutoDecompressionEnabled(true);
    secondRequest.setAcceptedEncodings({QStringLiteral("deflate")});
    auto *secondReply = m_manager->get(secondRequest);
    QVERIFY(waitForFinished(secondReply));
    QCOMPARE(secondReply->readAll().value(), QByteArrayLiteral("encoding:deflate"));
    QCOMPARE(server.requestCount(), 2);
    secondReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testEmptyRawHeaderOverridesConfiguredVary_data()
{
    QTest::addColumn<QByteArray>("name");
    QTest::addColumn<QString>("route");
    QTest::addColumn<QByteArray>("prefix");
    QTest::addColumn<QByteArray>("replacement");
    QTest::newRow("accept-encoding")
        << QByteArray("Accept-Encoding") << QStringLiteral("/vary-encoding")
        << QByteArray("encoding:") << QByteArray("gzip");
    QTest::newRow("cookie") << QByteArray("Cookie") << QStringLiteral("/vary-cookie")
                            << QByteArray("cookie:") << QByteArray("session=explicit");
}

void TestQCNetworkCacheIntegration::testEmptyRawHeaderOverridesConfiguredVary()
{
    QFETCH(QByteArray, name);
    QFETCH(QString, route);
    QFETCH(QByteArray, prefix);
    QFETCH(QByteArray, replacement);
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    const QUrl url = server.url(route);
    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    request.setCachePartitionKey("raw-empty-header");
    request.setAutoDecompressionEnabled(true);
    request.setAcceptedEncodings({QStringLiteral("gzip")});
    request.setRawHeader(name, QByteArray());
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto *reply = m_manager->get(request);
        QVERIFY(waitForFinished(reply));
        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(reply->readAll().value(), prefix);
        QCOMPARE(server.requestCount(), 1);
        reply->deleteLater();
    }
    request.setRawHeader(name, replacement);
    auto *variant = m_manager->get(request);
    QVERIFY(waitForFinished(variant));
    QCOMPARE(variant->error(), NetworkError::NoError);
    QCOMPARE(variant->readAll().value(), prefix + replacement);
    QCOMPARE(server.requestCount(), 2);
    variant->deleteLater();
}

void TestQCNetworkCacheIntegration::testUnknownAutoAcceptEncodingVaryIsNotStored()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    const QUrl url = server.url(QStringLiteral("/vary-encoding"));

    QCNetworkRequest networkRequest(url);
    networkRequest.setAutoDecompressionEnabled(true);
    auto *networkReply = m_manager->get(networkRequest);
    QVERIFY(waitForFinished(networkReply));
    QVERIFY(networkReply->readAll().value().startsWith(QByteArrayLiteral("encoding:")));
    QCOMPARE(server.requestCount(), 1);
    networkReply->deleteLater();

    QCNetworkRequest cacheOnly(networkRequest);
    cacheOnly.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cacheReply = m_manager->get(cacheOnly);
    QVERIFY(waitForFinished(cacheReply));
    QCOMPARE(cacheReply->error(), NetworkError::InvalidRequest);
    QCOMPARE(server.requestCount(), 1);
    cacheReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testCookieEngineVaryIsNotStored_data()
{
    QTest::addColumn<bool>("hasRawCookie");
    QTest::addColumn<QByteArray>("rawCookie");
    QTest::addColumn<QList<QByteArray>>("expectedLines");
    QTest::addColumn<QByteArray>("expectedBody");
    const QList<QByteArray> engineLines{"Cookie: session=engine-value"};
    const QByteArray engineBody("cookie:session=engine-value");
    QTest::newRow("jar-only") << false << QByteArray() << engineLines << engineBody;
    QTest::newRow("empty-raw-with-jar") << true << QByteArray() << engineLines << engineBody;
    QTest::newRow("nonempty-raw-with-jar")
        << true << QByteArray("session=explicit")
        << QList<QByteArray>{"Cookie: session=engine-value", "Cookie: session=explicit"}
        << QByteArray("cookie:session=engine-value\nsession=explicit");
}

void TestQCNetworkCacheIntegration::testCookieEngineVaryIsNotStored()
{
    QFETCH(bool, hasRawCookie);
    QFETCH(QByteArray, rawCookie);
    QFETCH(QList<QByteArray>, expectedLines);
    QFETCH(QByteArray, expectedBody);
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);

    QCNetworkAccessManager::ShareHandleConfig shareConfig;
    shareConfig.setShareCookies(true);
    m_manager->setShareHandleConfig(shareConfig);
    const QUrl url = server.url(QStringLiteral("/vary-cookie"));
    QCCookie cookie(QByteArrayLiteral("session"), QByteArrayLiteral("engine-value"));
    QString cookieError;
    QVERIFY2(m_manager->importCookies({cookie}, url, &cookieError), qPrintable(cookieError));

    QCNetworkRequest networkRequest(url);
    networkRequest.setCachePartitionKey(QByteArrayLiteral("cookie-session"));
    networkRequest.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    if (hasRawCookie) {
        networkRequest.setRawHeader("Cookie", rawCookie);
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto *networkReply = m_manager->get(networkRequest);
        QVERIFY(waitForFinished(networkReply));
        QCOMPARE(networkReply->error(), NetworkError::NoError);
        QCOMPARE(server.requestCount(), attempt + 1);
        qInfo() << "完整出站 Cookie 行：" << server.lastCookieLines();
        QCOMPARE(server.lastCookieLines(), expectedLines);
        QCOMPARE(networkReply->readAll().value(), expectedBody);
        networkReply->deleteLater();
        QCOMPARE(m_cache->cacheSize(), qint64(0));
    }

    QCNetworkRequest cacheOnly(networkRequest);
    cacheOnly.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cacheReply = m_manager->get(cacheOnly);
    QVERIFY(waitForFinished(cacheReply));
    QCOMPARE(cacheReply->error(), NetworkError::InvalidRequest);
    QCOMPARE(server.requestCount(), 2);
    cacheReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testAutoRefererVaryIsNotStored()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    const QUrl url = server.url(QStringLiteral("/redirect-auto-referer"));

    QCNetworkRequest networkRequest(url);
    networkRequest.setFollowLocation(true);
    networkRequest.setAutoRefererEnabled(true);
    auto *networkReply = m_manager->get(networkRequest);
    QVERIFY(waitForFinished(networkReply));
    QCOMPARE(networkReply->error(), NetworkError::NoError);
    QVERIFY(networkReply->readAll().value().startsWith(QByteArrayLiteral("referer:")));
    QCOMPARE(server.requestCount(), 2);
    networkReply->deleteLater();

    QCNetworkRequest cacheOnly(networkRequest);
    cacheOnly.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cacheReply = m_manager->get(cacheOnly);
    QVERIFY(waitForFinished(cacheReply));
    QCOMPARE(cacheReply->error(), NetworkError::InvalidRequest);
    QCOMPARE(server.requestCount(), 2);
    cacheReply->deleteLater();
}

void TestQCNetworkCacheIntegration::testRevalidationPreservesOrderedRawHeaders()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    const QUrl url = server.url(QStringLiteral("/revalidate-raw"));

    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    auto *firstReply = m_manager->get(request);
    QVERIFY(waitForFinished(firstReply));
    QCOMPARE(firstReply->readAll().value(), QByteArrayLiteral("revalidated-raw-body"));
    firstReply->deleteLater();

    auto *revalidatedReply = m_manager->get(request);
    QVERIFY(waitForFinished(revalidatedReply));
    QCOMPARE(revalidatedReply->error(), NetworkError::NoError);
    QCOMPARE(revalidatedReply->httpStatusCode(), 200);
    QCOMPARE(revalidatedReply->readAll().value(), QByteArrayLiteral("revalidated-raw-body"));

    const auto contractHeaders = [](const QList<RawHeaderPair> &headers) {
        QList<RawHeaderPair> result;
        for (const RawHeaderPair &header : headers) {
            const QByteArray lowerName = header.first.toLower();
            if (lowerName == QByteArrayLiteral("x-stable")
                || lowerName == QByteArrayLiteral("x-replace")
                || lowerName == QByteArrayLiteral("x-new")) {
                result.append(header);
            }
        }
        return result;
    };
    const QList<RawHeaderPair> expected{
        qMakePair(QByteArrayLiteral("X-Stable"), QByteArrayLiteral("keep")),
        qMakePair(QByteArrayLiteral("X-Replace"), QByteArrayLiteral("new-first")),
        qMakePair(QByteArrayLiteral("x-replace"), QByteArrayLiteral("new-second")),
        qMakePair(QByteArrayLiteral("X-New"), QByteArrayLiteral("appended")),
    };
    QCOMPARE(contractHeaders(revalidatedReply->rawHeaders()), expected);
    QCOMPARE(server.requestCount(), 2);
    revalidatedReply->deleteLater();

    const auto cached = m_cache->lookup(requestKeyFor(url), QCNetworkCacheReadMode::AllowStale);
    QVERIFY(cached.hit());
    QCOMPARE(contractHeaders(cached.metadata().rawHeaders()), expected);
}

// ============================================================================
// 边界条件
// ============================================================================

void TestQCNetworkCacheIntegration::testCacheExpiration()
{
    // 过期缓存不能继续满足 PreferCache。
    m_manager->setCache(m_cache);

    QUrl url(m_httpbinBaseUrl + "/get?test=expiration");

    QByteArray expiredData = "{\"expired\": true}";
    QCNetworkCacheMetadata meta;
    meta.setUrl(url);
    meta.setExpirationDate(QDateTime::currentDateTime().addSecs(-1)); // 已过期
    m_cache->insert(requestKeyFor(url), expiredData, meta);

    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

    auto *reply = m_manager->get(request);
    QVERIFY(waitForFinished(reply));
    QCOMPARE(reply->error(), NetworkError::NoError);

    auto data = reply->readAll();
    QVERIFY(data.has_value());
    QVERIFY(data.value() != expiredData);

    reply->deleteLater();
}

void TestQCNetworkCacheIntegration::testNoCacheHeader()
{
    // no-cache 可以存储，但不能直接作为新鲜条目使用。
    m_manager->setCache(m_cache);

    QUrl url(m_httpbinBaseUrl + "/response-headers?Cache-Control=no-cache");

    QCNetworkRequest request(url);
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

    auto *reply = m_manager->get(request);
    QVERIFY(waitForFinished(reply));
    QCOMPARE(reply->error(), NetworkError::NoError);

    reply->deleteLater();

    const auto cached = m_cache->lookup(requestKeyFor(url), QCNetworkCacheReadMode::FreshOnly);
    QCOMPARE(cached.status(), QCNetworkCacheLookupStatus::Miss);
}

void TestQCNetworkCacheIntegration::testConcurrentRequests()
{
    // 并发请求不应破坏完成路径或响应读取。
    m_manager->setCache(m_cache);

    QList<QCNetworkReply *> replies;

    for (int i = 0; i < 5; ++i) {
        QUrl url(m_httpbinBaseUrl + QStringLiteral("/get?test=concurrent&id=%1").arg(i));
        QCNetworkRequest request(url);
        request.setCachePolicy(QCNetworkCachePolicy::PreferCache);

        replies.append(m_manager->get(request));
    }

    for (auto *reply : replies) {
        QVERIFY(waitForFinished(reply));
        QCOMPARE(reply->error(), NetworkError::NoError);

        auto data = reply->readAll();
        QVERIFY(data.has_value());

        reply->deleteLater();
    }
}

// ============================================================================
// 缓存键、HEAD 与验证交换的回归
// ============================================================================

void TestQCNetworkCacheIntegration::testEmptyRawRefererSeparatesVariants()
{
    CacheContractServer server;
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    QCNetworkRequest configured(server.url(QStringLiteral("/vary-referer")));
    configured.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    configured.setReferer(QStringLiteral("https://example.test/source"));
    QCNetworkRequest suppressed(configured);
    suppressed.setRawHeader("rEfErEr", "");

    for (int i = 0; i < 4; ++i) {
        const bool sendsReferer = (i % 2 == 0);
        auto *reply             = m_manager->get(sendsReferer ? configured : suppressed);
        QVERIFY(waitForFinished(reply));
        QCOMPARE(reply->error(), NetworkError::NoError);
        QCOMPARE(reply->readAll().value(),
                 sendsReferer ? QByteArray("referer:https://example.test/source")
                              : QByteArray("referer:"));
        QCOMPARE(server.requestCount(), qMin(2, i + 1));
        reply->deleteLater();
    }
}

void TestQCNetworkCacheIntegration::testHeadUsesFinalResponseFields_data()
{
    QTest::addColumn<QByteArray>("interim");
    QTest::addColumn<QByteArray>("finalFields");
    QTest::addColumn<bool>("retained");
    const QByteArray v1("etag: \"v1\"\r\n");
    const QByteArray v2("etag: \"v2\"\r\n");
    const QByteArray early("HTTP/1.1 103 Early Hints\r\nETag: \"v1\"\r\n\r\n");
    QTest::newRow("single-conflict") << QByteArray() << v2 << false;
    QTest::newRow("interim-match-final-conflict") << early << v2 << false;
    QTest::newRow("interim-conflict-final-match")
        << QByteArray("HTTP/1.1 103 Early Hints\r\nETag: \"v2\"\r\n\r\n") << v1 << true;
    QTest::newRow("no-store-final-conflict")
        << early << (v2 + "Cache-Control: no-store\r\n") << false;
    QTest::newRow("last-modified-conflict")
        << QByteArray(
               "HTTP/1.1 103 Early Hints\r\nLast-Modified: Sun, 06 Nov 1994 08:49:37 GMT\r\n\r\n")
        << QByteArray("last-modified: Mon, 07 Nov 1994 08:49:37 GMT\r\n") << false;
    QTest::newRow("length-conflict")
        << QByteArray() << QByteArray("content-length: 4\r\n") << false;
}

void TestQCNetworkCacheIntegration::testHeadUsesFinalResponseFields()
{
    QFETCH(QByteArray, interim);
    QFETCH(QByteArray, finalFields);
    QFETCH(bool, retained);
    const auto get = HttpScriptServer::response(200,
                                                "abc",
                                                "ETag: \"v1\"\r\nCache-Control: max-age=60\r\n"
                                                "Last-Modified: Sun, 06 Nov 1994 08:49:37 GMT\r\n");
    const HttpScriptServer::Response head{interim + "HTTP/1.1 200 OK\r\n" + finalFields
                                              + "X-Head: final\r\nConnection: close\r\n\r\n",
                                          {}};
    HttpScriptServer server({get, head});
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    QCNetworkRequest request(server.url());
    request.setCachePolicy(QCNetworkCachePolicy::PreferNetwork);
    auto *first = m_manager->get(request);
    QVERIFY(waitForFinished(first));
    QCOMPARE(first->readAll().value(), QByteArray("abc"));
    const auto key = requestKeyFor(request);
    QVERIFY(m_cache->lookup(key, QCNetworkCacheReadMode::FreshOnly).hit());
    auto *second = m_manager->head(request);
    QVERIFY(waitForFinished(second));
    QCOMPARE(second->error(), NetworkError::NoError);
    QCOMPARE(second->httpStatusCode(), 200);
    QCOMPARE(server.requests().size(), 2);
    const auto result = m_cache->lookup(key, QCNetworkCacheReadMode::AllowStale);
    QCOMPARE(result.hit(), retained);
    if (retained) {
        QCOMPARE(result.body(), QByteArray("abc"));
        QCOMPARE(result.metadata().headers().value("x-head"), QByteArray("final"));
    }
}

void TestQCNetworkCacheIntegration::expirationUsesCurrentAge_data()
{
    QTest::addColumn<QByteArray>("age");
    QTest::addColumn<int>("dateAge");
    QTest::addColumn<int>("remaining");
    QTest::newRow("expired") << QByteArray("120") << 0 << 0;
    QTest::newRow("old-date") << QByteArray("10") << 120 << 0;
    QTest::newRow("remaining") << QByteArray("17") << 10 << 43;
    QTest::newRow("saturated") << QByteArray::number(std::numeric_limits<qint64>::max()) << 0 << 0;
    QTest::newRow("overflow") << QByteArray("9223372036854775808") << 0 << 0;
}

void TestQCNetworkCacheIntegration::expirationUsesCurrentAge()
{
    QFETCH(QByteArray, age);
    QFETCH(int, dateAge);
    QFETCH(int, remaining);
    const auto now = QDateTime::currentDateTimeUtc();
    const QList<RawHeaderPair> headers{{"Age", age},
                                       {"Date",
                                        now.addSecs(-dateAge).toString(Qt::RFC2822Date).toLatin1()},
                                       {"Cache-Control", "max-age=60"}};
    const auto parsed = QCNetworkCache::parseExpirationDate(headers);
    const auto meta   = Internal::buildCacheMetadata(requestKeyFor(QUrl("http://localhost/age")),
                                                     200,
                                                     headers,
                                                     0,
                                                     now);
    QCOMPARE(meta.expirationDate(), now.addSecs(remaining));
    QVERIFY(parsed >= meta.expirationDate());
    QVERIFY(parsed <= QDateTime::currentDateTimeUtc().addSecs(remaining));
}

void TestQCNetworkCacheIntegration::rangeVariants_data()
{
    QTest::addColumn<QByteArray>("source");
    QTest::addColumn<bool>("disk");
    for (const auto *source : {"plain", "typed", "raw", "both", "suppressed"}) {
        QTest::addRow("memory-%s", source) << QByteArray(source) << false;
        QTest::addRow("disk-%s", source) << QByteArray(source) << true;
    }
}

void TestQCNetworkCacheIntegration::verifyRangeReads(const HttpScriptServer &server, bool ranged)
{
    QCNetworkRequest plain(server.url());
    plain.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto typed = plain;
    typed.setRange(1, 2);
    auto raw = plain;
    raw.setRawHeader("Range", "bytes=1-2");
    for (const auto &read : {plain, typed, raw}) {
        auto *reply = m_manager->get(read);
        QVERIFY(waitForFinished(reply));
        const bool hit = (read == plain) != ranged;
        QCOMPARE(reply->error(), hit ? NetworkError::NoError : NetworkError::InvalidRequest);
        QCOMPARE(reply->readAll().value(), hit ? QByteArray("abcdef") : QByteArray());
    }
    QCOMPARE(server.requests().size(), 1);
}

void TestQCNetworkCacheIntegration::rangeVariants()
{
    QFETCH(QByteArray, source);
    QFETCH(bool, disk);
    HttpScriptServer server({HttpScriptServer::response(200, "abcdef", "Vary: Range\r\n")});
    QVERIFY(server.start());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QCNetworkRequest request(server.url());
    if (source == "typed" || source == "suppressed") {
        request.setRange(1, 2);
    } else if (source == "both") {
        request.setRange(3, 4);
    }
    if (source == "raw" || source == "both") {
        request.setRawHeader("rAnGe", "bytes=1-2");
    } else if (source == "suppressed") {
        request.setRawHeader("Range", {});
    }
    const bool ranged = source != "plain" && source != "suppressed";
    {
        QCNetworkDiskCache cache;
        cache.setCacheDirectory(dir.path());
        m_manager->setCache(disk ? static_cast<QCNetworkCache *>(&cache) : m_cache);
        auto *reply = m_manager->get(request);
        QVERIFY(waitForFinished(reply));
        QCOMPARE(reply->httpStatusCode(), 200);
        QCOMPARE(server.requests().size(), 1);
        const auto wire = server.requests().first().toLower();
        QCOMPARE(wire.count("\r\nrange:"), ranged ? 1 : 0);
        QCOMPARE(wire.contains("\r\nrange: bytes=1-2\r\n"), ranged);
        verifyRangeReads(server, ranged);
    }
    if (disk) {
        QCNetworkDiskCache reopened;
        reopened.setCacheDirectory(dir.path());
        m_manager->setCache(&reopened);
        verifyRangeReads(server, ranged);
    }
}

void TestQCNetworkCacheIntegration::completeResponseForRange()
{
    HttpScriptServer server(
        {HttpScriptServer::response(206, "bc", "Content-Range: bytes 1-2/6\r\n")});
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    QCNetworkRequest request(server.url());
    m_cache->insert(requestKeyFor(request), "abcdef", QCNetworkCacheMetadata());
    request.setRange(1, 2);
    request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    auto *cached = m_manager->get(request);
    QVERIFY(waitForFinished(cached));
    QCOMPARE(cached->httpStatusCode(), 200);
    QCOMPARE(cached->readAll().value(), QByteArray("abcdef"));
    QCOMPARE(server.requests().size(), 0);
    request.setCachePolicy(QCNetworkCachePolicy::OnlyNetwork);
    auto *network = m_manager->get(request);
    QVERIFY(waitForFinished(network));
    QCOMPARE(network->httpStatusCode(), 206);
    QCOMPARE(network->readAll().value(), QByteArray("bc"));
    QCOMPARE(server.requests().size(), 1);
    QVERIFY(server.requests().first().contains("Range: bytes=1-2\r\n"));
}

void TestQCNetworkCacheIntegration::refreshedVariants_data()
{
    QTest::addColumn<bool>("head");
    QTest::addColumn<bool>("disk");
    QTest::addColumn<QByteArray>("mode");
    for (const bool head : {false, true}) {
        for (const bool disk : {false, true}) {
            for (const auto *mode : {"explicit",
                                     "raw",
                                     "tighten",
                                     "sibling",
                                     "sibling-absent",
                                     "sibling-unavailable",
                                     "sibling-subset",
                                     "unknown"}) {
                QTest::addRow("%s-%s-%s", head ? "head" : "get", disk ? "disk" : "memory", mode)
                    << head << disk << QByteArray(mode);
            }
        }
    }
}

namespace {

void verifyRefreshedEntry(QCNetworkCache &cache,
                          QCNetworkCacheRequestKey key,
                          const QByteArray &mode)
{
    const bool unknown = mode == "unknown";
    const bool sibling = mode.startsWith("sibling");
    const auto entry   = cache.lookup(key, QCNetworkCacheReadMode::AllowStale);
    QCOMPARE(entry.hit(), !unknown);
    if (!unknown) {
        QCOMPARE(entry.body(), QByteArray("English"));
        const auto meta = entry.metadata();
        QList<QByteArray> expectedNames{"accept-language"};
        if (mode == "sibling-subset") {
            expectedNames.append("x-edition");
        }
        QCOMPARE(meta.varyHeaderNames(), expectedNames);
        QVERIFY(meta.isValid());
        const int expectedAge = mode == "raw" ? 17 : 0;
        QVERIFY(meta.correctedInitialAgeSeconds() >= expectedAge);
        QVERIFY(meta.correctedInitialAgeSeconds() < expectedAge + 2);
        QCOMPARE(meta.headers().contains("age"), mode == "raw");
    }
    QCOMPARE(cache.cacheSize(), unknown ? 0 : (sibling ? 11 : 7));
    key.setRequestHeader("Accept-Language", "fr");
    if (sibling) {
        QCOMPARE(cache.lookup(key, QCNetworkCacheReadMode::AllowStale).body(), QByteArray("keep"));
    }
    if (mode == "sibling-subset") {
        return; // 旧的通用项不属于本次按版本更新的条目，仍适用于其他请求。
    }
    key.setRequestHeader("X-Edition", "other");
    key.setRequestHeader("Referer", "https://example.test/");
    QVERIFY(!cache.lookup(key, QCNetworkCacheReadMode::AllowStale).hit());
}

void seedVariant(QCNetworkCache &cache, const QCNetworkCacheRequestKey &key, const QByteArray &mode)
{
    auto meta = englishMetadata(key, true);
    if (mode == "explicit" || mode == "raw") {
        meta.setVaryHeaderNames({"Accept-Language"});
    }
    if (mode == "raw") {
        meta.setHeader("Vary", "Accept-Language");
    } else if (mode.startsWith("sibling")) {
        // 独立变体可按已发送或未发送的字段匹配；自动 Referer 的实际值则不可确定。
        auto sibling = meta;
        if (mode == "sibling-subset") {
            meta.setVaryHeaderNames({"X-Edition"});
        } else {
            sibling.setVaryHeaderNames({mode == "sibling-unavailable" ? "Referer" : "X-Edition"});
        }
        sibling.setHeader("Content-Length", "4");
        sibling.setHeader("ETag", "\"other\"");
        sibling.setHeader("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
        cache.insert(key, "keep", sibling);
    }
    cache.insert(key, "English", meta);
}

} // namespace

void TestQCNetworkCacheIntegration::refreshedVariants()
{
    QFETCH(bool, head);
    QFETCH(bool, disk);
    QFETCH(QByteArray, mode);
    QByteArray fields = "Cache-Control: max-age=60\r\nETag: \"one\"\r\n";
    if (mode == "tighten" || mode.startsWith("sibling")) {
        fields += "Vary: Accept-Language\r\n";
    } else if (mode == "unknown") {
        fields += "Vary: Referer\r\n";
    } else if (mode == "raw") {
        fields += "Age: 17\r\n";
    }
    auto response = HttpScriptServer::response(head ? 200 : 304, head ? "English" : "", fields);
    response.body.clear(); // HEAD 只发送对应 GET 的长度。
    response.stampDate = true;
    HttpScriptServer server({response});
    QVERIFY(server.start());
    QCNetworkRequest request(server.url());
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    request.setRawHeader("Accept-Language", "en");
    if (mode != "sibling-absent") {
        request.setRawHeader("X-Edition", "print");
    }
    request.setFollowLocation(true);
    request.setAutoRefererEnabled(true);
    const auto key = requestKeyFor(request);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    {
        QCNetworkDiskCache backend;
        backend.setCacheDirectory(dir.path());
        m_manager->setCache(disk ? static_cast<QCNetworkCache *>(&backend) : m_cache);
        auto &cache = *m_manager->cache();
        seedVariant(cache, key, mode);
        auto *reply = head ? m_manager->head(request) : m_manager->get(request);
        QVERIFY(waitForFinished(reply));
        QCOMPARE(server.requests().size(), 1);
        QVERIFY(server.requests().first().toLower().contains("\r\nif-none-match: \"one\"\r\n"));
        QCOMPARE(reply->httpStatusCode(), 200);
        QCOMPARE(reply->readAll().value(), head ? QByteArray() : QByteArray("English"));
        verifyRefreshedEntry(cache, key, mode);
    }
    if (disk) {
        QCNetworkDiskCache reopened;
        reopened.setCacheDirectory(dir.path());
        verifyRefreshedEntry(reopened, key, mode);
    }
}

void TestQCNetworkCacheIntegration::testRevalidatedAgeSurvivesDiskReopen_data()
{
    QTest::addColumn<QByteArray>("age");
    QTest::addColumn<int>("retryDelayMs");
    QTest::newRow("omitted") << QByteArray() << -1;
    QTest::newRow("zero") << QByteArray("0") << -1;
    QTest::newRow("positive") << QByteArray("17") << -1;
    QTest::newRow("retry-no-backoff") << QByteArray("0") << 0;
    QTest::newRow("retry-with-backoff") << QByteArray("0") << 2500;
}

void TestQCNetworkCacheIntegration::testRevalidatedAgeSurvivesDiskReopen()
{
    QFETCH(QByteArray, age);
    QFETCH(int, retryDelayMs);
    Internal::setRetryJitterFractionForTest(1.0);
    const auto resetJitter = qScopeGuard(
        [] { Internal::setRetryJitterFractionForTest(std::nullopt); });
    const int freshnessSeconds = retryDelayMs >= 0 ? 2 : 60;
    const auto initial = HttpScriptServer::response(200,
                                                    "abc",
                                                    "Cache-Control: max-age="
                                                        + QByteArray::number(freshnessSeconds)
                                                        + "\r\nETag: \"v1\"\r\nAge: 120\r\n");
    const QByteArray ageField = age.isEmpty() ? QByteArray() : "Age: " + age + "\r\n";
    auto validation           = HttpScriptServer::response(304, {}, ageField);
    validation.stampDate      = true;
    QList<HttpScriptServer::Response> responses{initial};
    if (retryDelayMs >= 0) {
        responses.append(HttpScriptServer::response(503, {}));
    }
    responses.append(validation);
    HttpScriptServer server(responses);
    QVERIFY(server.start());
    QCNetworkRequest request(server.url());
    request.setCachePolicy(QCNetworkCachePolicy::PreferCache);
    request.setRetryPolicy(
        TestSupport::makeRetryPolicyOrFail(1, std::chrono::milliseconds(qMax(0, retryDelayMs))));
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    {
        QCNetworkDiskCache disk;
        disk.setCacheDirectory(dir.path());
        m_manager->setCache(&disk);
        for (int i = 1; i <= 2; ++i) {
            auto *reply = m_manager->get(request);
            QVERIFY(waitForFinished(reply));
            QCOMPARE(reply->error(), NetworkError::NoError);
            QCOMPARE(reply->httpStatusCode(), 200);
            QCOMPARE(reply->readAll().value(), QByteArray("abc"));
            QCOMPARE(server.requests().size(), i == 1 ? 1 : responses.size());
            if (i == 2) {
                bool ok                   = false;
                const auto revalidatedAge = reply->rawHeader("Age").toLongLong(&ok);
                const auto entry          = disk.lookup(requestKeyFor(request),
                                                        QCNetworkCacheReadMode::AllowStale);
                const auto meta           = entry.metadata();
                const auto requestTimes   = server.requestTimes();
                const auto actualBackoff  = retryDelayMs >= 0
                                                ? requestTimes.last() - requestTimes.at(1)
                                                : 0;
                const auto exchangeMs     = meta.requestTime().msecsTo(meta.responseTime());
                qInfo() << "validation date" << server.responseDates().last() << "wire Age"
                        << revalidatedAge << "stored Age" << meta.correctedInitialAgeSeconds()
                        << "backoff ms" << actualBackoff << "exchange ms" << exchangeMs
                        << "reply elapsed ms" << reply->durationMs();
                QVERIFY(ok && revalidatedAge >= age.toLongLong()
                        && revalidatedAge < age.toLongLong() + 2);
                QVERIFY(exchangeMs >= 0 && exchangeMs < 1500);
                if (retryDelayMs > 0) {
                    QVERIFY(actualBackoff >= retryDelayMs - 200);
                    QVERIFY(reply->durationMs() >= retryDelayMs - 200);
                }
            }
        }
        QVERIFY(server.requests().last().toLower().contains("\r\nif-none-match: \"v1\"\r\n"));
    }
    QCNetworkDiskCache reopened;
    reopened.setCacheDirectory(dir.path());
    m_manager->setCache(&reopened);
    const auto entry = reopened.lookup(requestKeyFor(request), QCNetworkCacheReadMode::AllowStale);
    QVERIFY(entry.hit());
    const auto meta       = entry.metadata();
    const auto originDate = Internal::parseHttpDate(server.responseDates().last());
    const qint64 expected = qMax(originDate.secsTo(meta.responseTime()),
                                 age.toLongLong() + meta.requestTime().secsTo(meta.responseTime()));
    QCOMPARE(meta.correctedInitialAgeSeconds(), expected);
    QCOMPARE(meta.responseTime().secsTo(meta.expirationDate()), freshnessSeconds - expected);
    QVERIFY(reopened.lookup(requestKeyFor(request), QCNetworkCacheReadMode::FreshOnly).hit());
    auto *cached = m_manager->get(request);
    QVERIFY(waitForFinished(cached));
    QCOMPARE(cached->error(), NetworkError::NoError);
    QCOMPARE(cached->readAll().value(), QByteArray("abc"));
    QCOMPARE(server.requests().size(), responses.size());
}

void TestQCNetworkCacheIntegration::cacheTimingStopsAtFinalHeaders_data()
{
    QTest::addColumn<bool>("head");
    QTest::addColumn<bool>("redirect");
    QTest::newRow("get-slow-body") << false << false;
    QTest::newRow("head-after-redirect") << true << true;
}

void TestQCNetworkCacheIntegration::cacheTimingStopsAtFinalHeaders()
{
    QFETCH(bool, head);
    QFETCH(bool, redirect);
    auto final = HttpScriptServer::response(200,
                                            head ? QByteArray() : QByteArray("abc"),
                                            "Cache-Control: max-age=60\r\nETag: \"v1\"\r\n");
    final.headers.prepend("HTTP/1.1 103 Early Hints\r\nX-Early: yes\r\n\r\n");
    final.stampDate    = true;
    final.bodyDelayMs  = head ? 0 : 2200;
    auto redirected    = HttpScriptServer::response(302, {}, "Location: /final\r\n");
    redirected.delayMs = 2200;
    HttpScriptServer server(redirect ? QList<HttpScriptServer::Response>{redirected, final}
                                     : QList<HttpScriptServer::Response>{final});
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    QCNetworkRequest request(server.url());
    if (redirect) {
        request.setFollowLocation(true);
    }
    request.setCachePolicy(QCNetworkCachePolicy::PreferNetwork);
    const auto key = requestKeyFor(request);
    if (head) {
        auto metadata = Internal::buildCacheMetadata(key,
                                                     200,
                                                     {{"ETag", "\"v1\""},
                                                      {"Cache-Control", "max-age=60"},
                                                      {"Content-Length", "0"}});
        m_cache->insert(key, "abc", metadata);
    }
    auto *reply = head ? m_manager->head(request) : m_manager->get(request);
    QVERIFY(waitForFinished(reply));
    QCOMPARE(reply->error(), NetworkError::NoError);
    const auto entry = m_cache->lookup(key, QCNetworkCacheReadMode::FreshOnly);
    QVERIFY(entry.hit());
    QCOMPARE(entry.body(), QByteArray("abc"));
    const auto meta       = entry.metadata();
    const auto exchangeMs = meta.requestTime().msecsTo(meta.responseTime());
    const auto residentMs = meta.responseTime().msecsTo(QDateTime::currentDateTimeUtc());
    qInfo() << "cache header timing" << "head" << head << "redirect" << redirect << "exchange ms"
            << exchangeMs << "resident ms" << residentMs << "reply elapsed ms"
            << reply->durationMs();
    QVERIFY(exchangeMs >= 0 && exchangeMs < 1500);
    QVERIFY(reply->durationMs() >= 2100);
    QCOMPARE(server.requests().size(), redirect ? 2 : 1);
    if (!head) {
        QVERIFY(residentMs >= 2100);
        QVERIFY(meta.currentAgeSeconds() >= 2);
        QCOMPARE(reply->readAll().value(), QByteArray("abc"));
    } else {
        QVERIFY(residentMs < 1500);
    }
}

void TestQCNetworkCacheIntegration::cachePrerequisiteFailure_data()
{
    QTest::addColumn<QByteArray>("option");
    QTest::addColumn<bool>("head");
    QTest::newRow("get-function") << QByteArray("CURLOPT_PREREQFUNCTION") << false;
    QTest::newRow("head-data") << QByteArray("CURLOPT_PREREQDATA") << true;
}

void TestQCNetworkCacheIntegration::cachePrerequisiteFailure()
{
    QFETCH(QByteArray, option);
    QFETCH(bool, head);
    HttpScriptServer server({HttpScriptServer::response(200, "abc")});
    QVERIFY(server.start());
    m_manager->setCache(m_cache);
    const auto previous = qgetenv("QCURL_TEST_FORCE_SETOPT_ERROR");
    const auto restore  = qScopeGuard(
        [previous] { qputenv("QCURL_TEST_FORCE_SETOPT_ERROR", previous); });
    qputenv("QCURL_TEST_FORCE_SETOPT_ERROR", option);
    QCNetworkRequest request(server.url());
    auto *reply = head ? m_manager->head(request) : m_manager->get(request);
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 2000);
    QVERIFY(reply->error() != NetworkError::NoError);
    QVERIFY(reply->errorString().contains(QStringLiteral("PREREQ")));
    QCOMPARE(server.requests().size(), 0);
    QCOMPARE(server.connectionCount(), 0);
    QVERIFY(!m_cache->lookup(requestKeyFor(request), QCNetworkCacheReadMode::AllowStale).hit());
    qputenv("QCURL_TEST_FORCE_SETOPT_ERROR", previous);
    auto *control = m_manager->get(request);
    QVERIFY(waitForFinished(control));
    QCOMPARE(control->error(), NetworkError::NoError);
    QCOMPARE(control->readAll().value(), QByteArray("abc"));
}

QTEST_MAIN(TestQCNetworkCacheIntegration)
#include "tst_QCNetworkCacheIntegration.moc"
