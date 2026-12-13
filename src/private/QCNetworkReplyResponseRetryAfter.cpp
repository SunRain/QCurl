/**
 * @file
 * @brief 以查询时钟解释最终响应头中的 Retry-After。
 */

#include "QCNetworkHttpHeaders.h"
#include "private/QCNetworkReplyResponse_p.h"

#include <QDebug>

#include <curl/curl.h>

namespace QCurl::Internal {
namespace {

std::chrono::milliseconds secondsToDelay(quint64 seconds)
{
    constexpr auto maximum = std::chrono::milliseconds::max();
    if (seconds > static_cast<quint64>(maximum.count() / 1000)) {
        return maximum;
    }
    return std::chrono::milliseconds(static_cast<qint64>(seconds) * 1000);
}

std::optional<std::chrono::milliseconds> dateToDelay(const QString &raw, std::time_t now)
{
    const QByteArray bytes   = raw.toUtf8();
    const std::time_t parsed = curl_getdate(bytes.constData(), nullptr);
    if (parsed < 0) {
        qWarning() << "QCurl ignored invalid Retry-After HTTP-date";
        return std::nullopt;
    }
    if (parsed <= now) {
        return std::chrono::milliseconds(0);
    }
    // parsed > now；无符号差值能完整表示跨越 time_t 符号边界的秒数。
    const quint64 seconds = static_cast<quint64>(parsed) - static_cast<quint64>(now);
    return secondsToDelay(seconds);
}

} // namespace

std::optional<std::chrono::milliseconds> QCReplyResponse::retryAfterDelay(std::time_t now) const
{
    for (const auto &[name, value] : m_finalHeaders) {
        if (name.compare(httpheaders::kRetryAfter, Qt::CaseInsensitive) != 0) {
            continue;
        }
        const QString raw = QString::fromUtf8(value).trimmed();
        if (raw.isEmpty()) {
            qWarning() << "QCurl ignored empty Retry-After header";
            return std::nullopt;
        }
        bool ok              = false;
        const qint64 seconds = raw.toLongLong(&ok);
        if (!ok) {
            return dateToDelay(raw, now);
        }
        if (seconds < 0) {
            qWarning() << "QCurl ignored negative Retry-After header";
            return std::nullopt;
        }
        return secondsToDelay(static_cast<quint64>(seconds));
    }
    return std::nullopt;
}

} // namespace QCurl::Internal
