#ifndef QCNETWORKPING_P_H
#define QCNETWORKPING_P_H

#include "QCNetworkDiagnostics.h"

namespace QCurl::Internal {

/** 解析 Ping 包统计与 RTT，并保留进程失败分类。 */
[[nodiscard]] DiagResult pingProcessResult(const QString &host,
                                           const QString &resolvedIp,
                                           const QString &output,
                                           int exitCode);

} // namespace QCurl::Internal

#endif
