#include "private/QCMultipartHeaderEncoding_p.h"

#include <QtGlobal>

namespace QCurl::Internal {

QByteArray encodeMultipartHeaderQuotedString(const QString &value)
{
    QByteArray encoded;
    const QByteArray raw = value.toUtf8();
    encoded.reserve(raw.size());
    for (char ch : raw) {
        if (ch == '\r' || ch == '\n') {
            encoded.append(' ');
            continue;
        }
        if (ch == '"' || ch == '\\') {
            encoded.append('\\');
        }
        encoded.append(ch);
    }
    return encoded;
}

QByteArray sanitizeMultipartHeaderValue(const QString &value, const QByteArray &fallback)
{
    const QByteArray raw = value.toUtf8();
    const int cr         = raw.indexOf('\r');
    const int lf         = raw.indexOf('\n');
    int end              = raw.size();
    if (cr >= 0) {
        end = qMin(end, cr);
    }
    if (lf >= 0) {
        end = qMin(end, lf);
    }

    const QByteArray sanitized = raw.left(end).trimmed();
    return sanitized.isEmpty() ? fallback : sanitized;
}

} // namespace QCurl::Internal
