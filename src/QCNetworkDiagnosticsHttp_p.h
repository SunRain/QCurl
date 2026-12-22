#ifndef QCNETWORKDIAGNOSTICSHTTP_P_H
#define QCNETWORKDIAGNOSTICSHTTP_P_H

#include <QUrl>

namespace QCurl::Internal {

// 仅 HTTP 探测在 reply 上预留此字符串；空串表示没有可报告的原生地址。
inline constexpr char kHttpProbeFinalUrl[] = "_qcurl_http_probe_final_url";

[[nodiscard]] inline QString redactDiagnosticUrl(const QUrl &url)
{
    return url.toString(QUrl::RemoveUserInfo | QUrl::RemoveQuery | QUrl::RemoveFragment
                        | QUrl::FullyEncoded);
}

} // namespace QCurl::Internal

#endif // QCNETWORKDIAGNOSTICSHTTP_P_H
