/**
 * @file
 * @brief 提供 multipart header 参数和值的内部编码 helper。
 */

#ifndef QCMULTIPARTHEADERENCODING_P_H
#define QCMULTIPARTHEADERENCODING_P_H

#include <QByteArray>
#include <QString>

namespace QCurl::Internal {

[[nodiscard]] QByteArray encodeMultipartHeaderQuotedString(const QString &value);

[[nodiscard]] QByteArray sanitizeMultipartHeaderValue(const QString &value,
                                                      const QByteArray &fallback);

} // namespace QCurl::Internal

#endif // QCMULTIPARTHEADERENCODING_P_H
