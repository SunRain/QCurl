#ifndef QCNETWORKCACHEPOLICYHELPERS_P_H
#define QCNETWORKCACHEPOLICYHELPERS_P_H

#include "QCNetworkTypes.h"

#include <QDateTime>
#include <QHash>
#include <QStringList>
#include <QTimeZone>

#include <limits>
#include <optional>

namespace QCurl::Internal {

// 仅借用本次解析期间存活的响应头，元数据与集成路径共用同一规范化规则。
class ResponseHeaderIndex
{
public:
    explicit ResponseHeaderIndex(const QList<RawHeaderPair> &headers);

    [[nodiscard]] const QList<RawHeaderPair> &rawHeaders() const { return m_headers; }

    [[nodiscard]] QList<QByteArray> values(QByteArrayView wantedName) const;

    [[nodiscard]] QByteArray joined(QByteArrayView wantedName) const;

private:
    const QList<RawHeaderPair> &m_headers;
    QHash<QByteArray, QList<qsizetype>> m_positions;
};

[[nodiscard]] inline bool isCacheSensitiveHeader(QByteArrayView name)
{
    return name.compare("set-cookie", Qt::CaseInsensitive) == 0
           || name.compare("set-cookie2", Qt::CaseInsensitive) == 0
           || name.compare("authorization", Qt::CaseInsensitive) == 0
           || name.compare("proxy-authorization", Qt::CaseInsensitive) == 0;
}

[[nodiscard]] bool parseDeltaSeconds(const QByteArray &text, qint64 *result);

[[nodiscard]] inline qint64 saturatedAdd(qint64 left, qint64 right)
{
    if (right > 0 && left > std::numeric_limits<qint64>::max() - right) {
        return std::numeric_limits<qint64>::max();
    }
    if (right < 0 && left < std::numeric_limits<qint64>::min() - right) {
        return std::numeric_limits<qint64>::min();
    }
    return left + right;
}

[[nodiscard]] QDateTime saturatedDateAddSecs(const QDateTime &base, qint64 seconds);

[[nodiscard]] QStringList responseCacheControlDirectives(const ResponseHeaderIndex &headers);

// 缺省 max-age 与非法/冲突 max-age 必须分开，后者不能回退到 Expires。
[[nodiscard]] bool parseMaxAge(const QStringList &directives, std::optional<qint64> &maxAge);

} // namespace QCurl::Internal

#endif // QCNETWORKCACHEPOLICYHELPERS_P_H
