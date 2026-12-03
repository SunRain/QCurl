/**
 * @file
 * @brief HTTP-date 解析的内部统一入口。
 */

#ifndef QCHTTPDATE_P_H
#define QCHTTPDATE_P_H

#include <QByteArray>
#include <QByteArrayView>
#include <QDateTime>
#include <QLocale>
#include <QTimeZone>

namespace QCurl::Internal {

[[nodiscard]] inline QDateTime parseHttpDate(QByteArrayView value, const QDateTime &reference = {})
{
    QByteArray normalized = value.toByteArray().trimmed();
    const auto comma      = normalized.indexOf(", ");
    constexpr QByteArrayView gmtSuffix(" GMT");
    if (normalized.endsWith(gmtSuffix)) {
        normalized.chop(gmtSuffix.size());
        normalized.append(QByteArrayLiteral(" +0000"));
        if (comma > 3) {
            // RFC 850：先在含闰世纪的 2000–2099 解释月日，再按完整 UTC 时刻选世纪。
            const auto fields = QLocale::c().toDateTime(QString::fromLatin1(
                                                            normalized.sliced(comma + 2)),
                                                        QStringLiteral("dd-MMM-yy HH:mm:ss tt"),
                                                        2000);
            if (!fields.isValid()) {
                return {};
            }
            const auto cutoff    = (reference.isValid() ? reference.toUTC()
                                                        : QDateTime::currentDateTimeUtc())
                                       .addYears(50);
            const int cutoffYear = cutoff.date().year();
            const QDate cutoffDate(2000 + cutoffYear % 100,
                                   cutoff.date().month(),
                                   cutoff.date().day());
            const auto cutoffFields = QDateTime(cutoffDate, cutoff.time(), QTimeZone::UTC);
            const int century = cutoffYear - cutoffYear % 100 - (fields > cutoffFields ? 100 : 0);
            const QDate date(century + fields.date().year() % 100,
                             fields.date().month(),
                             fields.date().day());
            // 星期名称只校验英语 token；按 50 年规则换世纪后星期可能不同。
            const auto weekday = QString::fromLatin1(normalized.first(comma));
            for (int day = 1; day <= 7; ++day) {
                if (QLocale::c().dayName(day) == weekday) {
                    return QDateTime(date, fields.time(), QTimeZone::UTC);
                }
            }
            return {};
        }
    } else if (normalized.size() == 24 && normalized.at(3) == ' ') {
        // asctime 的一位日以空格补齐，且不带时区；HTTP 固定按 UTC 解释。
        return QLocale::c()
            .toDateTime(QString::fromLatin1(normalized.simplified()) + QStringLiteral(" +0000"),
                        QStringLiteral("ddd MMM d HH:mm:ss yyyy tt"))
            .toUTC();
    }

    return QDateTime::fromString(QString::fromLatin1(normalized), Qt::RFC2822Date).toUTC();
}

} // namespace QCurl::Internal

#endif // QCHTTPDATE_P_H
