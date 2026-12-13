/**
 * @file
 * @brief 定义诊断实现共用的明细键，不承诺稳定公共 schema。
 */

#ifndef QCNETWORKDIAGNOSTICKEYS_P_H
#define QCNETWORKDIAGNOSTICKEYS_P_H

#include <QString>

namespace QCurl::Internal::diagnostickeys {

inline const QString &target()
{
    static const QString kTarget = QStringLiteral("target");
    return kTarget;
}

inline const QString &host()
{
    static const QString kHost = QStringLiteral("host");
    return kHost;
}

inline const QString &resolvedIp()
{
    static const QString kResolvedIp = QStringLiteral("resolvedIP");
    return kResolvedIp;
}

inline const QString &errorString()
{
    static const QString kErrorString = QStringLiteral("errorString");
    return kErrorString;
}

} // namespace QCurl::Internal::diagnostickeys

#endif // QCNETWORKDIAGNOSTICKEYS_P_H
