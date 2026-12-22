/**
 * @file
 * @brief 以目标请求边界和原生事实确认普通响应，增量保存当前段字段。
 */

#include "QCNetworkHttpHeaders.h"
#include "private/QCNetworkReplyResponse_p.h"

namespace QCurl::Internal {
namespace {

constexpr qsizetype kMaximumResponseHeaderBytes = 8 * 1024 * 1024;

int statusFromLine(QByteArrayView line)
{
    if (!line.startsWith("HTTP/")) {
        return 0;
    }
    qsizetype position = 5;
    while (position < line.size() && line[position] != ' ' && line[position] != '\t') {
        ++position;
    }
    while (position < line.size() && (line[position] == ' ' || line[position] == '\t')) {
        ++position;
    }
    if (line.size() - position < 3) {
        return 0;
    }
    int status = 0;
    for (qsizetype i = position; i < position + 3; ++i) {
        if (line[i] < '0' || line[i] > '9') {
            return 0;
        }
        status = status * 10 + line[i] - '0';
    }
    return status;
}

} // namespace

void QCReplyResponse::resetHeaderBlock()
{
    m_headerBlockOpen   = false;
    m_ordinaryBlock     = false;
    m_targetConfirmed   = false;
    m_retryAfterSeen    = false;
    m_nativeHeaderBlock = false;
    m_retryAfterReceivedAt.reset();
    m_retryAfterDelay.reset();
    m_finalHeaders.clear();
    m_finalHeaderMap.clear();
    m_ordinaryHeaderBytes = 0;
    m_timing.reset();
}

void QCReplyResponse::collectExchangeTiming(bool enabled)
{
    m_collectTiming = enabled;
    m_exchangeClock.invalidate();
    m_timing.reset();
}

void QCReplyResponse::beginExchange(bool followRedirects)
{
    resetHeaderBlock();
    m_requestPending  = true;
    m_followRedirects = followRedirects;
    if (m_collectTiming) {
        m_exchangeClock.start();
    }
}

void QCReplyResponse::beginHeaderBlock(QByteArrayView line, CURL *handle)
{
    resetHeaderBlock();
    const int parsedStatus = statusFromLine(line);
    long nativeStatus      = 0;
    const bool target      = !handle
                             || (m_requestPending
                                 && curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &nativeStatus)
                                        == CURLE_OK
                                 && nativeStatus == parsedStatus);
    m_headerBlockOpen      = true;
    m_ordinaryBlock        = target && parsedStatus >= 200;
    if (!m_ordinaryBlock) {
        return;
    }
    m_requestPending    = false;
    m_nativeHeaderBlock = handle != nullptr;
    if (handle) {
        curl_easy_getinfo(handle, CURLINFO_REDIRECT_COUNT, &m_blockRedirectCount);
    }
    if (!m_authoritativeStatus) {
        m_status = parsedStatus;
    }
}

void QCReplyResponse::appendOrdinaryField(QByteArrayView line)
{
    const bool continuation = !m_finalHeaders.isEmpty()
                              && (line.startsWith(' ') || line.startsWith('\t'));
    if (continuation) {
        m_finalHeaders.last().second.append(' ');
        m_finalHeaders.last().second.append(line.toByteArray().trimmed());
        observeRetryAfterField(m_finalHeaders.last(), true);
        return;
    }
    const qsizetype colon = line.indexOf(':');
    if (colon <= 0) {
        return;
    }
    m_finalHeaders.append({line.first(colon).toByteArray().trimmed(),
                           line.sliced(colon + 1).toByteArray().trimmed()});
    observeRetryAfterField(m_finalHeaders.last(), false);
}

void QCReplyResponse::confirmHeaderBlock(bool finalAttempt)
{
    if (!m_ordinaryBlock) {
        return;
    }
    parseHeaders();
    const bool pendingFollow = m_nativeHeaderBlock && m_followRedirects && m_status >= 300
                               && m_status < 400
                               && !rawHeader(QByteArrayLiteral("Location")).isEmpty();
    // Location 只用于暂缓发布，不能作为已经跟随或最终响应的证明。
    m_targetConfirmed = finalAttempt || !pendingFollow;
    if (!m_timing && m_collectTiming && m_exchangeClock.isValid()) {
        m_timing = ReplyResponseTiming{QDateTime::currentDateTimeUtc(), m_exchangeClock.elapsed()};
    }
}

void QCReplyResponse::confirmBodyResponse()
{
    if (m_ordinaryBlock && !m_headerBlockOpen && !m_targetConfirmed) {
        confirmHeaderBlock(true);
    }
}

void QCReplyResponse::observeNativeHeader()
{
    // libcurl 的头收集器可拒绝残缺末字段，但 DONE 仍成功；debug 装饰不能证明行完整。
    ++m_pendingNativeHeaders;
}

void QCReplyResponse::observeHeaderLine(QByteArrayView line, CURL *handle)
{
    const auto size = line.size();
    if (line.endsWith('\n')) {
        line = line.first(line.size() - 1);
    }
    if (line.endsWith('\r')) {
        line = line.first(line.size() - 1);
    }
    if (line.startsWith("HTTP/")) {
        beginHeaderBlock(line, handle);
    } else if (!m_headerBlockOpen) {
        return; // 已闭合段之后的字段是 Trailer，不改变普通字段和 D3。
    } else if (line.isEmpty()) {
        confirmHeaderBlock();
        m_headerBlockOpen = false;
    } else if (m_ordinaryBlock) {
        appendOrdinaryField(line);
    }
    if (m_ordinaryBlock) {
        m_ordinaryHeaderBytes += size;
        m_cumulativeOrdinaryHeaderBytes += size;
    }
}

bool QCReplyResponse::appendHeaders(QByteArrayView bytes, CURL *handle)
{
    if (handle && m_pendingNativeHeaders > 0) {
        --m_pendingNativeHeaders;
    }
    if (bytes.size() > kMaximumResponseHeaderBytes - m_headerData.size()) {
        return false;
    }
    m_headerData.append(bytes.data(), bytes.size());
    auto newline = m_headerData.indexOf('\n', m_nextHeaderOffset);
    while (newline >= 0) {
        observeHeaderLine(QByteArrayView(m_headerData)
                              .sliced(m_nextHeaderOffset, newline + 1 - m_nextHeaderOffset),
                          handle);
        m_nextHeaderOffset = newline + 1;
        newline            = m_headerData.indexOf('\n', m_nextHeaderOffset);
    }
    return true;
}

void QCReplyResponse::observeNativeFollow(CURL *handle)
{
    long redirects = 0;
    if (handle && m_ordinaryBlock
        && curl_easy_getinfo(handle, CURLINFO_REDIRECT_COUNT, &redirects) == CURLE_OK
        && redirects > m_blockRedirectCount) {
        // 下一跳可能在 PREREQ 前失败，不能把前跳仍留在 getinfo 中的状态当作目标。
        resetHeaderBlock();
    }
}

void QCReplyResponse::completeNativeHeaders(CURL *handle, CURLcode result)
{
    observeNativeFollow(handle);
    if (!m_ordinaryBlock) {
        return;
    }
    if (m_headerBlockOpen
        && (result != CURLE_OK || m_pendingNativeHeaders != 0
            || m_nextHeaderOffset != m_headerData.size())) {
        m_targetConfirmed = false;
        m_retryAfterDelay.reset();
        return;
    }
    confirmHeaderBlock(true);
}

void QCReplyResponse::parseHeaders()
{
    m_finalHeaderMap.clear();
    for (const auto &[name, value] : m_finalHeaders) {
        m_finalHeaderMap.insert(name.trimmed().toLower(), value);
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
    if (rawHeaders) {
        applyResponseHeaders(status, *rawHeaders);
        m_timing = ReplyResponseTiming{QDateTime::currentDateTimeUtc(), 0};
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
    m_timing = ReplyResponseTiming{QDateTime::currentDateTimeUtc(), 0};
}

void QCReplyResponse::applyResponseHeaders(int status,
                                           const QByteArray &headers,
                                           bool preserveNetworkRetryAfter)
{
    const bool keepNetworkField = preserveNetworkRetryAfter && m_retryAfterSeen;
    const auto networkDelay     = m_retryAfterDelay;
    const auto networkTiming    = m_timing;
    resetHeaderBlock();
    commitStatus(status);
    m_headerData       = headers;
    m_nextHeaderOffset = 0;
    m_headerBlockOpen  = true;
    m_ordinaryBlock    = status >= 200;
    // 合成响应允许没有状态行；不要求缓存/mock 提供不存在的原生交换。
    auto newline = headers.indexOf('\n');
    while (newline >= 0) {
        observeHeaderLine(QByteArrayView(headers).sliced(m_nextHeaderOffset,
                                                         newline + 1 - m_nextHeaderOffset),
                          nullptr);
        m_nextHeaderOffset = newline + 1;
        newline            = headers.indexOf('\n', m_nextHeaderOffset);
    }
    m_targetConfirmed = status >= 200;
    if (m_headerBlockOpen && m_nextHeaderOffset != headers.size()) {
        // 合成 raw 头的末字段同样不能用前一完整字段补值。
        m_retryAfterDelay.reset();
    }
    m_headerBlockOpen = false;
    parseHeaders();
    if (keepNetworkField) {
        m_retryAfterDelay = networkDelay;
    }
    m_timing = preserveNetworkRetryAfter ? networkTiming : std::optional<ReplyResponseTiming>{};
}

} // namespace QCurl::Internal
