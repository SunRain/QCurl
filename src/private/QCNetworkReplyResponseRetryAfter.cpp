/**
 * @file
 * @brief 记录最终普通响应段到达时的 Retry-After 建议。
 */

#include "QCNetworkHttpHeaders.h"
#include "private/QCNetworkReplyResponse_p.h"

#include <QDebug>

#include <curl/curl.h>

namespace QCurl::Internal {
namespace {

constexpr quint64 kMaximumRetryAfterSeconds = 21600;

std::chrono::milliseconds secondsToDelay(quint64 seconds)
{
    return std::chrono::milliseconds(
        static_cast<qint64>(qMin(seconds, kMaximumRetryAfterSeconds) * 1000));
}

std::chrono::milliseconds dateToDelay(std::time_t parsed, std::time_t now)
{
    if (parsed == static_cast<std::time_t>(-2) || parsed <= now) {
        return std::chrono::milliseconds(0);
    }
    const quint64 seconds = static_cast<quint64>(parsed) - static_cast<quint64>(now);
    return secondsToDelay(seconds);
}

std::optional<std::chrono::milliseconds> parseRetryAfter(const QByteArray &value, std::time_t now)
{
    const QString raw = QString::fromUtf8(value).trimmed();
    if (raw.isEmpty()) {
        qWarning() << "QCurl ignored empty Retry-After header";
        return std::nullopt;
    }
    const QByteArray bytes = raw.toUtf8();
    const std::time_t date = curl_getdate(bytes.constData(), nullptr);
    if (date != static_cast<std::time_t>(-1)) {
        return dateToDelay(date, now);
    }
    for (const char digit : bytes) {
        if (digit < '0' || digit > '9') {
            qWarning() << "QCurl ignored invalid Retry-After header";
            return std::nullopt;
        }
    }
    bool ok              = false;
    const qint64 seconds = raw.toLongLong(&ok);
    if (!ok) {
        qWarning() << "QCurl ignored out-of-range Retry-After header";
        return std::nullopt;
    }
    return secondsToDelay(static_cast<quint64>(seconds));
}

} // namespace

void QCReplyResponse::observeRetryAfterField(const RawHeaderPair &field, bool continuation)
{
    if (field.first.compare(httpheaders::kRetryAfter, Qt::CaseInsensitive) != 0) {
        return;
    }
    m_retryAfterSeen = true;
    if (!continuation || !m_retryAfterReceivedAt) {
        m_retryAfterReceivedAt = std::time(nullptr);
    }
    // 末项无效同样覆盖前值；日期在字段到达时固定，而不是完成或查询时计算。
    m_retryAfterDelay = parseRetryAfter(field.second, *m_retryAfterReceivedAt);
}

} // namespace QCurl::Internal
