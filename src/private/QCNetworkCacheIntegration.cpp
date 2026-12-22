#include "QCNetworkHttpHeaders.h"
#include "QCNetworkSslConfig.h"
#include "private/QCHttpDate_p.h"
#include "private/QCNetworkCacheIntegration_p.h"
#include "private/QCNetworkCacheKey_p.h"
#include "private/QCNetworkCachePolicyHelpers_p.h"
#include "private/QCNetworkRequestPolicy_p.h"

#include <QSet>

#include <limits>
#include <optional>

namespace QCurl::Internal {
namespace {

[[nodiscard]] bool requestCacheControlContains(const QCNetworkRequest &request,
                                               QByteArrayView wantedDirective)
{
    for (const auto &[name, value] : request.rawHeaders()) {
        if (QByteArrayView(name).compare(httpheaders::kCacheControl, Qt::CaseInsensitive) != 0) {
            continue;
        }
        for (const QByteArray &part : value.split(',')) {
            if (QByteArrayView(part.trimmed()).compare(wantedDirective, Qt::CaseInsensitive) == 0) {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] bool requestHasHeader(const QCNetworkRequest &request, QByteArrayView wantedName)
{
    for (const auto &header : request.rawHeaders()) {
        if (QByteArrayView(header.first.trimmed()).compare(wantedName, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool requestHasNonEmptyHeader(const QCNetworkRequest &request,
                                            QByteArrayView wantedName)
{
    for (const auto &[name, value] : request.rawHeaders()) {
        if (QByteArrayView(name.trimmed()).compare(wantedName, Qt::CaseInsensitive) == 0
            && !value.isEmpty()) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] QByteArray metadataHeader(const QCNetworkCacheMetadata &metadata,
                                        QByteArrayView wantedName)
{
    QByteArray value;
    bool found = false;
    for (const auto &[name, candidate] : metadata.rawHeaders()) {
        if (QByteArrayView(name).compare(wantedName, Qt::CaseInsensitive) != 0) {
            continue;
        }
        if (found) {
            return {};
        }
        value = candidate.trimmed();
        found = true;
    }
    return value;
}

[[nodiscard]] bool responseRequiresRevalidation(const ResponseHeaderIndex &headers,
                                                std::optional<qint64> &maxAge)
{
    const auto directives = responseCacheControlDirectives(headers);
    if (!parseMaxAge(directives, maxAge) || maxAge == 0) {
        return true;
    }
    for (const QString &directive : directives) {
        const auto name = directive.section(QLatin1Char('='), 0, 0).trimmed();
        if (name.compare(QLatin1StringView("no-cache"), Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return headers.joined(QByteArrayView("pragma")).toLower().contains(QByteArrayLiteral("no-cache"));
}

[[nodiscard]] qint64 correctedInitialAgeSeconds(const ResponseHeaderIndex &headers,
                                                const QDateTime &requestTime,
                                                const QDateTime &responseTime)
{
    const auto dateValues = headers.values(QByteArrayView("date"));
    const auto ageValues  = headers.values(QByteArrayView("age"));
    if (dateValues.size() > 1 || ageValues.size() > 1) {
        return std::numeric_limits<qint64>::max();
    }
    const QDateTime date = dateValues.isEmpty()
                               ? QDateTime()
                               : parseHttpDate(dateValues.constFirst(), responseTime);
    if (!dateValues.isEmpty() && !date.isValid()) {
        return std::numeric_limits<qint64>::max();
    }
    const qint64 apparentAge = date.isValid() ? qMax<qint64>(0, date.secsTo(responseTime)) : 0;

    qint64 ageValue = 0;
    if (!ageValues.isEmpty() && !parseDeltaSeconds(ageValues.constFirst(), &ageValue)) {
        return std::numeric_limits<qint64>::max();
    }
    const qint64 responseDelay     = requestTime.isValid()
                                         ? qMax<qint64>(0, requestTime.secsTo(responseTime))
                                         : 0;
    const qint64 correctedAgeValue = saturatedAdd(ageValue, responseDelay);
    return qMax(apparentAge, correctedAgeValue);
}

[[nodiscard]] QDateTime cacheExpirationDate(const ResponseHeaderIndex &headers,
                                            const QDateTime &responseTime,
                                            qint64 correctedInitialAge)
{
    std::optional<qint64> maxAge;
    if (responseRequiresRevalidation(headers, maxAge)) {
        return responseTime;
    }
    if (maxAge.has_value()) {
        return correctedInitialAge >= maxAge.value()
                   ? responseTime
                   : saturatedDateAddSecs(responseTime, maxAge.value() - correctedInitialAge);
    }

    const auto expiresValues = headers.values(QByteArrayView("expires"));
    const auto dateValues    = headers.values(QByteArrayView("date"));
    if (expiresValues.size() != 1 || dateValues.size() > 1) {
        return responseTime;
    }
    const QDateTime expires = parseHttpDate(expiresValues.constFirst(), responseTime);
    if (!expires.isValid()) {
        return responseTime;
    }
    const QDateTime date  = dateValues.isEmpty()
                                ? QDateTime()
                                : parseHttpDate(dateValues.constFirst(), responseTime);
    const qint64 lifetime = date.isValid() ? qMax<qint64>(0, date.secsTo(expires))
                                           : qMax<qint64>(0, responseTime.secsTo(expires));
    return correctedInitialAge >= lifetime
               ? responseTime
               : saturatedDateAddSecs(responseTime, lifetime - correctedInitialAge);
}

[[nodiscard]] QCNetworkCacheMetadata buildMetadata(const QCNetworkCacheRequestKey &key,
                                                   int statusCode,
                                                   const ResponseHeaderIndex &representation,
                                                   const ResponseHeaderIndex &exchange,
                                                   qint64 responseDelayMs,
                                                   const QDateTime &responseTime)
{
    const qint64 boundedDelay   = qMax<qint64>(0, responseDelayMs);
    const QDateTime requestTime = boundedDelay > responseTime.toMSecsSinceEpoch()
                                      ? QDateTime::fromMSecsSinceEpoch(0, QTimeZone::UTC)
                                      : responseTime.addMSecs(-boundedDelay);
    const qint64 initialAge     = correctedInitialAgeSeconds(exchange, requestTime, responseTime);
    const auto &headers         = representation.rawHeaders();
    QCNetworkCacheMetadata metadata;
    metadata.setUrl(key.normalizedUrl());
    metadata.setRawHeaders(headers);
    metadata.setStatusCode(statusCode);
    metadata.setVaryHeaderNames(QCNetworkCache::varyHeaderNames(headers));
    metadata.setRequestTime(requestTime);
    metadata.setResponseTime(responseTime);
    metadata.setCorrectedInitialAgeSeconds(initialAge);
    metadata.setExpirationDate(cacheExpirationDate(representation, responseTime, initialAge));
    return metadata;
}

} // namespace

bool cacheResponseRequiresRevalidation(const QList<RawHeaderPair> &headers)
{
    std::optional<qint64> maxAge;
    return responseRequiresRevalidation(ResponseHeaderIndex(headers), maxAge);
}

QDateTime cacheExpirationAtReceipt(const QList<RawHeaderPair> &headers)
{
    const ResponseHeaderIndex index(headers);
    const auto now = QDateTime::currentDateTimeUtc();
    return cacheExpirationDate(index, now, correctedInitialAgeSeconds(index, now, now));
}

bool requestRequiresCacheRevalidation(const QCNetworkRequest &request)
{
    if (requestCacheControlContains(request, QByteArrayView("no-cache"))
        || requestCacheControlContains(request, QByteArrayView("no-store"))
        || requestCacheControlContains(request, QByteArrayView("max-age=0"))) {
        return true;
    }
    for (const auto &[name, value] : request.rawHeaders()) {
        if (name.compare("Pragma", Qt::CaseInsensitive) == 0
            && value.toLower().contains(QByteArrayLiteral("no-cache"))) {
            return true;
        }
    }
    return false;
}

bool requestForbidsCacheStorage(const QCNetworkRequest &request)
{
    return requestCacheControlContains(request, QByteArrayView("no-store"));
}

bool requestHasEffectiveRange(const QCNetworkRequest &request)
{
    bool hasRawRange = false;
    for (const auto &[name, value] : request.rawHeaders()) {
        if (QByteArrayView(name).compare(httpheaders::kRange, Qt::CaseInsensitive) != 0) {
            continue;
        }
        hasRawRange = true;
        if (!value.trimmed().isEmpty()) {
            return true;
        }
    }
    // 原始空 Range 会抑制 CURLOPT_RANGE，不能退回派生范围判断条件是否生效。
    return !hasRawRange && request.rangeStart() >= 0 && request.rangeEnd() >= request.rangeStart();
}

bool requestHasAuthenticationContext(const QCNetworkRequest &request, bool managerUsesCookies)
{
    const QCNetworkSslConfig ssl = request.sslConfig();
    return managerUsesCookies || request.httpAuth().has_value()
           || !request.url().userInfo().isEmpty()
           || requestHasNonEmptyHeader(request, QByteArrayView("authorization"))
           || requestHasNonEmptyHeader(request, QByteArrayView("cookie"))
           || !ssl.clientCertPath().isEmpty() || !ssl.clientKeyPath().isEmpty();
}

QCNetworkCacheRequestKey buildCacheRequestKey(const QCNetworkRequest &request,
                                              HttpMethod method,
                                              bool managerUsesCookies)
{
    const HttpMethod storageMethod = method == HttpMethod::Head ? HttpMethod::Get : method;
    QCNetworkCacheRequestKey key(storageMethod, request.url());
    const auto policy = compileRequestPolicy(request);
    key.setResponseBodyDecodingEnabled(policy.policy
                                       && policy.policy->headers.acceptEncoding.has_value());
    QSet<QByteArray> seenNames;
    for (const auto &[name, value] : request.rawHeaders()) {
        const auto normalizedName = name.toLower();
        if (seenNames.contains(normalizedName)) {
            // 缓存键只表示单值；多行字段不能折成末值后误命中 Vary 变体。
            key.markRequestHeaderUnavailable(name);
            continue;
        }
        seenNames.insert(normalizedName);
        if (normalizedName == "range" && value.trimmed().isEmpty()) {
            continue; // libcurl 将空 Range 视为禁发，不能记作已发送的空字段。
        }
        key.setRequestHeader(name, value);
    }
    const auto rangeName = httpheaders::kRange.toByteArray();
    if (!policy.policy) {
        key.markRequestHeaderUnavailable(rangeName);
    } else if (policy.policy->transfer.range && !requestHasHeader(request, httpheaders::kRange)) {
        key.setRequestHeader(rangeName, "bytes=" + *policy.policy->transfer.range);
    }
    // 编译器的 raw 字段覆盖判定包含显式空值。
    if (policy.policy && policy.policy->headers.referer) {
        key.setRequestHeader(QCurl::httpheaders::kReferer.toByteArray(),
                             *policy.policy->headers.referer);
    } else if (policy.policy && policy.policy->redirect.autoReferer
               && !requestHasHeader(request, QByteArrayView("referer"))) {
        key.markRequestHeaderUnavailable(QCurl::httpheaders::kReferer.toByteArray());
    }
    if (policy.policy && policy.policy->headers.acceptEncoding.has_value()) {
        const auto &acceptEncoding = *policy.policy->headers.acceptEncoding;
        if (acceptEncoding.isEmpty()) {
            key.markRequestHeaderUnavailable(QCurl::httpheaders::kAcceptEncoding.toByteArray());
        } else {
            key.setRequestHeader(QCurl::httpheaders::kAcceptEncoding.toByteArray(), acceptEncoding);
        }
    }
    // cookie engine 仍会发送 jar 中的值，显式 raw Cookie（包括空值）不能代表完整出站值。
    if (managerUsesCookies) {
        key.markRequestHeaderUnavailable(QCurl::httpheaders::kCookie.toByteArray());
    }
    key.setCachePartitionKey(request.cachePartitionKey());
    key.setAuthenticationContext(requestHasAuthenticationContext(request, managerUsesCookies));
    return key;
}

QCNetworkCacheMetadata buildCacheMetadata(const QCNetworkCacheRequestKey &key,
                                          int statusCode,
                                          const QList<RawHeaderPair> &rawResponseHeaders,
                                          qint64 responseDelayMs,
                                          const QDateTime &responseTime)
{
    const ResponseHeaderIndex response(rawResponseHeaders);
    return buildMetadata(key, statusCode, response, response, responseDelayMs, responseTime);
}

QCNetworkCacheMetadata buildRevalidatedCacheMetadata(const QCNetworkCacheRequestKey &key,
                                                     const QCNetworkCacheMetadata &cached,
                                                     const QList<RawHeaderPair> &validationHeaders,
                                                     qint64 responseDelayMs,
                                                     const QDateTime &responseTime)
{
    const ResponseHeaderIndex validation(validationHeaders);
    auto merged = mergeRevalidatedRawHeaders(cached.rawHeaders(), validationHeaders);
    if (validation.values("age").isEmpty()) {
        merged.removeIf([](const RawHeaderPair &header) {
            return QByteArrayView(header.first).compare("Age", Qt::CaseInsensitive) == 0;
        });
    }
    auto metadata = buildMetadata(key,
                                  cached.statusCode(),
                                  ResponseHeaderIndex(merged),
                                  validation,
                                  responseDelayMs,
                                  responseTime);
    metadata.setVaryHeaderNames(effectiveVaryHeaderNames(cached) + metadata.varyHeaderNames());
    return metadata;
}

bool responseHeadersAreCacheable(const QList<RawHeaderPair> &rawResponseHeaders)
{
    return QCNetworkCache::isCacheable(rawResponseHeaders);
}

bool cacheMetadataHasValidator(const QCNetworkCacheMetadata &metadata)
{
    return !metadataHeader(metadata, QByteArrayView("etag")).isEmpty()
           || !metadataHeader(metadata, QByteArrayView("last-modified")).isEmpty();
}

QCNetworkRequest requestWithCacheValidators(const QCNetworkRequest &request,
                                            const QCNetworkCacheMetadata &metadata)
{
    QCNetworkRequest conditioned = request;
    const QByteArray etag        = metadataHeader(metadata, QByteArrayView("etag"));
    if (!etag.isEmpty() && !requestHasHeader(request, httpheaders::kIfNoneMatch)) {
        conditioned.appendRawHeader(httpheaders::kIfNoneMatch.toByteArray(), etag);
    }
    const QByteArray lastModified = metadataHeader(metadata, QByteArrayView("last-modified"));
    if (!lastModified.isEmpty() && !requestHasHeader(request, httpheaders::kIfModifiedSince)) {
        conditioned.appendRawHeader(httpheaders::kIfModifiedSince.toByteArray(), lastModified);
    }
    return conditioned;
}

QList<RawHeaderPair> mergeRevalidatedRawHeaders(const QList<RawHeaderPair> &cachedHeaders,
                                                const QList<RawHeaderPair> &validationHeaders)
{
    // 长度属于原表示，而非 304 的空消息，也不能从解码后的正文重新推算。
    const auto canReplace = [](QByteArrayView name) {
        return !isCacheSensitiveHeader(name)
               && name.compare(httpheaders::kContentLength, Qt::CaseInsensitive) != 0;
    };
    QSet<QByteArray> replacementNames;
    for (const auto &[name, value] : validationHeaders) {
        Q_UNUSED(value);
        if (canReplace(name)) {
            replacementNames.insert(name.toLower());
        }
    }

    QList<RawHeaderPair> merged;
    QSet<QByteArray> emittedNames;
    const auto appendValidationGroup = [&](const QByteArray &normalizedName) {
        if (emittedNames.contains(normalizedName)) {
            return;
        }
        for (const auto &header : validationHeaders) {
            if (header.first.toLower() == normalizedName) {
                merged.append(header);
            }
        }
        emittedNames.insert(normalizedName);
    };

    for (const auto &header : cachedHeaders) {
        const QByteArray normalizedName = header.first.toLower();
        if (isCacheSensitiveHeader(QByteArrayView(header.first))) {
            continue;
        }
        if (replacementNames.contains(normalizedName)) {
            appendValidationGroup(normalizedName);
        } else {
            merged.append(header);
        }
    }
    for (const auto &[name, value] : validationHeaders) {
        Q_UNUSED(value);
        if (canReplace(name)) {
            appendValidationGroup(name.toLower());
        }
    }
    return merged;
}

} // namespace QCurl::Internal
