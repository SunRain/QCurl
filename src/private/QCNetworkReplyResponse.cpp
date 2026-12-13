/**
 * @file
 * @brief 统一解析原始头和最终响应块，不覆盖已提交的权威状态码。
 */

#include "QCNetworkHttpHeaders.h"
#include "private/QCNetworkReplyResponse_p.h"

namespace QCurl::Internal {
namespace {

constexpr qsizetype kMaximumResponseHeaderBytes = 1024 * 1024;

QByteArray joinedSegments(const QList<QByteArray> &segments)
{
    QByteArray value;
    for (const QByteArray &segment : segments) {
        const QByteArray part = segment.trimmed();
        if (!part.isEmpty()) {
            if (!value.isEmpty()) {
                value.append(' ');
            }
            value.append(part);
        }
    }
    return value;
}

void flushHeader(QList<RawHeaderPair> &headers,
                 const QByteArray &name,
                 const QList<QByteArray> &segments)
{
    if (!name.isEmpty()) {
        headers.append({name, joinedSegments(segments)});
    }
}

void parseStatusLine(const QByteArray &line, int *status)
{
    if (!status) {
        return;
    }
    const auto parts = line.split(' ');
    if (parts.size() >= 2) {
        bool ok          = false;
        const int parsed = parts.at(1).trimmed().toInt(&ok);
        if (ok) {
            *status = parsed;
        }
    }
}

QList<RawHeaderPair> parseHeaderPairs(const QByteArray &data, bool finalOnly, int *status)
{
    QList<RawHeaderPair> headers;
    QByteArray name;
    QList<QByteArray> segments;
    for (QByteArray line : data.split('\n')) {
        if (line.endsWith('\r')) {
            line.chop(1);
        }
        if (line.isEmpty() || line.startsWith("HTTP/")) {
            flushHeader(headers, name, segments);
            name.clear();
            segments.clear();
            if (line.startsWith("HTTP/")) {
                if (finalOnly) {
                    headers.clear();
                }
                parseStatusLine(line, status);
            }
            continue;
        }
        if (!name.isEmpty() && (line.startsWith(' ') || line.startsWith('\t'))) {
            segments.append(line);
            continue;
        }
        const qsizetype colon = line.indexOf(':');
        if (colon > 0) {
            flushHeader(headers, name, segments);
            name     = line.first(colon).trimmed();
            segments = {line.sliced(colon + 1)};
        }
    }
    flushHeader(headers, name, segments);
    return headers;
}

} // namespace

void QCReplyResponse::collectExchangeTiming(bool enabled)
{
    m_collectTiming = enabled;
    m_exchangeClock.invalidate();
    m_timing.reset();
    m_headerBlockOpen = false;
}

void QCReplyResponse::beginExchange()
{
    if (m_collectTiming) {
        m_exchangeClock.start();
        m_timing.reset();
        m_headerBlockOpen = false;
    }
}

void QCReplyResponse::observeHeaderTiming(QByteArrayView bytes)
{
    if (!m_collectTiming || !m_exchangeClock.isValid()) {
        return;
    }
    if (bytes.startsWith("HTTP/")) {
        m_headerBlockStatus = 0;
        parseStatusLine(bytes.toByteArray(), &m_headerBlockStatus);
        m_headerBlockOpen = true;
        m_timing.reset();
    } else if (m_headerBlockOpen && (bytes == "\r\n" || bytes == "\n")) {
        m_headerBlockOpen = false;
        if (m_headerBlockStatus >= 200) {
            m_timing = ReplyResponseTiming{QDateTime::currentDateTimeUtc(),
                                           m_exchangeClock.elapsed()};
        }
    }
}

bool QCReplyResponse::appendHeaders(QByteArrayView bytes)
{
    if (bytes.size() > kMaximumResponseHeaderBytes - m_headerData.size()) {
        return false;
    }
    observeHeaderTiming(bytes);
    m_headerData.append(bytes.data(), bytes.size());
    if (m_headerData.endsWith("\r\n\r\n") || m_headerData.endsWith("\n\n")) {
        parseHeaders();
    }
    return true;
}

void QCReplyResponse::parseHeaders()
{
    int parsedStatus = m_status;
    m_finalHeaders   = parseHeaderPairs(m_headerData, true, &parsedStatus);
    m_finalHeaderMap.clear();
    for (const auto &[name, value] : m_finalHeaders) {
        m_finalHeaderMap.insert(name.trimmed().toLower(), value);
    }
    // CONNECT 拒绝时 RESPONSE_CODE=0；原始头的 403 不能替换 completion 的事实。
    if (!m_authoritativeStatus) {
        m_status = parsedStatus;
    }
}

void QCReplyResponse::commitStatus(int status)
{
    m_status              = status;
    m_authoritativeStatus = true;
}

QByteArray QCReplyResponse::rawHeader(const QByteArray &name) const
{
    return m_finalHeaderMap.value(name.trimmed().toLower());
}

bool QCReplyResponse::hasRawHeader(const QByteArray &name) const
{
    return m_finalHeaderMap.contains(name.trimmed().toLower());
}

QMap<QByteArray, QByteArray> QCReplyResponse::parsedResponseHeaders() const
{
    QMap<QByteArray, QByteArray> headers;
    // 此查询保留旧接口对所有原始块及字段名的语义，最终块查询另由 rawHeaders 提供。
    for (const auto &[name, value] : parseHeaderPairs(m_headerData, false, nullptr)) {
        headers.insert(name, value);
    }
    return headers;
}

bool QCReplyResponse::rangeAlreadyComplete(qint64 existingSize) const
{
    const QByteArray value  = rawHeader(httpheaders::kContentRange.toByteArray()).trimmed();
    const QByteArray prefix = QByteArrayLiteral("bytes */");
    if (existingSize < 0 || !value.startsWith(prefix)) {
        return false;
    }
    bool ok            = false;
    const qint64 total = value.sliced(prefix.size()).toLongLong(&ok);
    return ok && total >= 0 && total == existingSize;
}

void QCReplyResponse::applyReplayHeaders(int status,
                                         const QMap<QByteArray, QByteArray> &headers,
                                         const std::optional<QByteArray> &rawHeaders)
{
    // 回放头在本地一次提交，不包含真实连接或前序 attempt 的耗时。
    m_timing = ReplyResponseTiming{QDateTime::currentDateTimeUtc(), 0};
    if (rawHeaders) {
        applyResponseHeaders(status, *rawHeaders);
        return;
    }
    QByteArray data;
    for (auto it = headers.cbegin(); it != headers.cend(); ++it) {
        data.append(it.key());
        data.append(": ");
        data.append(it.value());
        data.append('\n');
    }
    applyResponseHeaders(status, data);
}

void QCReplyResponse::applyResponseHeaders(int status, const QByteArray &headers)
{
    commitStatus(status);
    m_headerData = headers;
    parseHeaders();
}

} // namespace QCurl::Internal
