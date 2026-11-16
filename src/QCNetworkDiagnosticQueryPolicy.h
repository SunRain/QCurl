/**
 * @file
 * @brief 声明请求级诊断 query 可见性策略。
 */

#ifndef QCNETWORKDIAGNOSTICQUERYPOLICY_H
#define QCNETWORKDIAGNOSTICQUERYPOLICY_H

namespace QCurl {

/**
 * @brief 控制内建日志的初始 query 呈现，或选择完整 URL 脱敏；不改变实际请求。
 *
 * 所有档位移除 userinfo/fragment，并保护凭据。RedactedUrl 还隐藏主机与路径、
 * 重定向 URL、错误自由文本及 trace 文本／头；只保留类型、关联 ID
 * 和结构化传输状态。
 */
enum class QCNetworkDiagnosticQueryPolicy {
    Redacted,    ///< 默认：完整 query 显示为 ?[REDACTED]。
    Full,        ///< 显式允许初始请求 query 可见；调用方须确认其中没有敏感信息。
    RedactedUrl, ///< 隐藏完整 URL；trace
                 ///< 文本与头只输出固定标记，适用于私密对象地址。
};

} // namespace QCurl

#endif // QCNETWORKDIAGNOSTICQUERYPOLICY_H
