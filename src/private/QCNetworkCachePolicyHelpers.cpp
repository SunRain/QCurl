#include "private/QCNetworkCachePolicyHelpers_p.h"

namespace QCurl::Internal {

ResponseHeaderIndex::ResponseHeaderIndex(const QList<RawHeaderPair> &headers)
    : m_headers(headers)
{
    for (qsizetype index = 0; index < headers.size(); ++index) {
        const QByteArray name = headers.at(index).first.trimmed().toLower();
        if (!name.isEmpty()) {
            m_positions[name].append(index);
        }
    }
}

QList<QByteArray> ResponseHeaderIndex::values(QByteArrayView wantedName) const
{
    QList<QByteArray> result;
    const auto positions = m_positions.value(wantedName.toByteArray().toLower());
    for (const qsizetype position : positions) {
        result.append(m_headers.at(position).second.trimmed());
    }
    return result;
}

QByteArray ResponseHeaderIndex::joined(QByteArrayView wantedName) const
{
    return values(wantedName).join(QByteArrayLiteral(","));
}

bool parseDeltaSeconds(const QByteArray &text, qint64 *result)
{
    const QByteArray value = text.trimmed();
    if (value.isEmpty()) {
        return false;
    }
    for (const char character : value) {
        if (character < '0' || character > '9') {
            return false;
        }
    }
    bool ok                 = false;
    const qulonglong parsed = value.toULongLong(&ok);
    if (!ok || parsed > static_cast<qulonglong>(std::numeric_limits<qint64>::max())) {
        return false;
    }
    *result = static_cast<qint64>(parsed);
    return true;
}

QDateTime saturatedDateAddSecs(const QDateTime &base, qint64 seconds)
{
    if (!base.isValid() || seconds <= 0) {
        return base;
    }
    const QDateTime maxDate(QDate(9999, 12, 31), QTime(23, 59, 59), QTimeZone::UTC);
    const qint64 available = base.secsTo(maxDate);
    return available <= 0 || seconds >= available ? maxDate : base.addSecs(seconds);
}

QStringList responseCacheControlDirectives(const ResponseHeaderIndex &headers)
{
    return QString::fromLatin1(headers.joined("cache-control"))
        .split(QLatin1Char(','), Qt::SkipEmptyParts);
}

bool parseMaxAge(const QStringList &directives, std::optional<qint64> &maxAge)
{
    constexpr QLatin1StringView kPrefix{"max-age="};
    maxAge.reset();
    for (const QString &directive : directives) {
        const QString trimmed = directive.trimmed();
        if (!trimmed.startsWith(kPrefix, Qt::CaseInsensitive)) {
            continue;
        }
        qint64 value = 0;
        if (!parseDeltaSeconds(trimmed.mid(kPrefix.size()).toLatin1(), &value)
            || (maxAge.has_value() && value != *maxAge)) {
            maxAge.reset();
            return false;
        }
        maxAge = value;
    }
    return true;
}

} // namespace QCurl::Internal
