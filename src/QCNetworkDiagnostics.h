/**
 * @file
 * @brief 声明诊断与可观测信息接口。
 */

#ifndef QCNETWORKDIAGNOSTICS_H
#define QCNETWORKDIAGNOSTICS_H

#include "QCGlobal.h"

#include <QDateTime>
#include <QFuture>
#include <QSharedDataPointer>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantMap>

#include <chrono>

namespace QCurl {

class DiagResultData;
class QCNetworkCancelToken;
class QCNetworkDiagnosticsOptionsData;

/**
 * @brief 诊断结果值类型。
 *
 * 该类型使用 accessor-only shared-data 形式保持 ABI 友好。
 * `details()` 只承载当前实现的诊断线索，不承诺稳定 schema。
 *
 * @note 错误生命周期：完成后的 Future 结果是权威快照；成功结果的 `errorString()` 为空，
 * 失败结果的文本有效。Future 完成后 operation 不再修改该结果，调用方也不应构造矛盾状态。
 * 库自产摘要和错误说明使用固定英文；Qt、系统、外部程序及调用方的原始文本不翻译。
 */
class QCURL_OTHER_EXTRAS_EXPORT DiagResult
{
public:
    DiagResult();
    DiagResult(const DiagResult &other);
    /// 移动诊断快照；源对象可析构或重新赋值。
    DiagResult(DiagResult &&other) noexcept;
    ~DiagResult();

    DiagResult &operator=(const DiagResult &other);
    /// 移动赋值诊断快照；源对象可析构或重新赋值，自移动保持原值。
    DiagResult &operator=(DiagResult &&other) noexcept;

    /// 交换诊断快照，不分离或分配共享数据。
    void swap(DiagResult &other) noexcept;

    /// 返回诊断是否成功。
    [[nodiscard]] bool success() const noexcept;
    /// 设置诊断是否成功；写入共享副本时按需分离。
    void setSuccess(bool success);

    /// 返回诊断摘要。
    [[nodiscard]] QString summary() const;
    void setSummary(const QString &summary);

    /// 返回诊断明细；键集合是诊断实现细节，不承诺稳定 schema。
    [[nodiscard]] QVariantMap details() const;
    void setDetails(const QVariantMap &details);
    void setDetail(const QString &key, const QVariant &value);

    /// 返回诊断耗时，单位为毫秒。
    [[nodiscard]] qint64 durationMs() const noexcept;
    /// 设置诊断耗时，单位为毫秒；写入共享副本时按需分离。
    void setDurationMs(qint64 durationMs);

    /// 返回诊断时间戳。
    [[nodiscard]] QDateTime timestamp() const;
    void setTimestamp(const QDateTime &timestamp);

    /// 返回失败时的错误描述。
    [[nodiscard]] QString errorString() const;
    void setErrorString(const QString &errorString);

    /**
     * @brief 转换为易读的字符串格式，库自产标题使用固定英文。
     *
     * 不翻译摘要、错误说明或明细中的调用方及外部文本。
     */
    [[nodiscard]] QString toString() const;

private:
    QSharedDataPointer<DiagResultData> d;
};

/**
 * @brief 网络诊断入口的配置值类型。
 *
 * 时间统一使用 std::chrono，端口、次数和跳数通过 setter 显式校验。
 * 校验失败时，`error` 输出库自产的固定英文说明。
 */
class QCURL_OTHER_EXTRAS_EXPORT QCNetworkDiagnosticsOptions
{
public:
    QCNetworkDiagnosticsOptions();
    QCNetworkDiagnosticsOptions(const QCNetworkDiagnosticsOptions &other);
    /// 移动诊断配置；源对象可析构或重新赋值。
    QCNetworkDiagnosticsOptions(QCNetworkDiagnosticsOptions &&other) noexcept;
    ~QCNetworkDiagnosticsOptions();

    QCNetworkDiagnosticsOptions &operator=(const QCNetworkDiagnosticsOptions &other);
    /// 移动赋值诊断配置；源对象可析构或重新赋值，自移动保持原值。
    QCNetworkDiagnosticsOptions &operator=(QCNetworkDiagnosticsOptions &&other) noexcept;

    /// 交换诊断配置，不分离或分配共享数据。
    void swap(QCNetworkDiagnosticsOptions &other) noexcept;

    [[nodiscard]] std::chrono::milliseconds timeout() const noexcept;
    [[nodiscard]] bool setTimeout(std::chrono::milliseconds timeout, QString *error = nullptr);

    [[nodiscard]] int port() const noexcept;
    [[nodiscard]] bool setPort(int port, QString *error = nullptr);

    [[nodiscard]] int pingCount() const noexcept;
    [[nodiscard]] bool setPingCount(int count, QString *error = nullptr);

    [[nodiscard]] int tracerouteMaxHops() const noexcept;
    [[nodiscard]] bool setTracerouteMaxHops(int hops, QString *error = nullptr);

private:
    QSharedDataPointer<QCNetworkDiagnosticsOptionsData> d;
};

/**
 * @brief 网络诊断工具类
 *
 * 提供 DNS、连接、SSL、HTTP 和路由探测等异步诊断入口。
 * 所有入口立即返回 `QFuture<DiagResult>`，实际工作由调用线程的 Qt 事件循环推进。
 * 可选取消令牌在取消或析构时终止底层 lookup、socket、reply 或 process，并以
 * `details["cancelled"] == true` 完成 Future。
 *
 * @note QObject 借用合同：`cancelToken` 可为空且不被拥有；非空时必须与启动调用位于同一
 * affinity thread，并由调用方保活到 Future 完成。token 取消或析构会终止当前步骤，完成后
 * 诊断操作不再访问 token。
 */
class QCURL_OTHER_EXTRAS_EXPORT QCNetworkDiagnostics
{
public:
    /**
     * @brief DNS 解析（正向）
     *
     * 将域名解析为 IP 地址（支持 IPv4 和 IPv6）。
     *
     * @param hostname 要解析的域名
     * @param options 诊断配置，包含超时等参数
     * @param cancelToken 可选取消令牌；取消或析构时终止 lookup
     * @return 异步解析结果
     *
     * `details` 仅暴露当前实现可诊断信息，不保证为稳定 schema。
     */
    static QFuture<DiagResult> resolveDNS(const QString &hostname,
                                          const QCNetworkDiagnosticsOptions &options,
                                          QCNetworkCancelToken *cancelToken = nullptr);

    /**
     * @brief DNS 反向解析
     *
     * 将 IP 地址解析为域名；非数字 IP 输入直接失败，不进行正向查询。
     * 没有可用名称时返回失败，数字地址回显不视为反向解析成功。
     *
     * @param ip IP 地址（IPv4 或 IPv6）
     * @param options 诊断配置，包含超时等参数
     * @param cancelToken 可选取消令牌；取消或析构时终止 lookup
     * @return 异步解析结果
     *
     * `details` 仅暴露当前实现可诊断信息，不保证为稳定 schema。
     */
    static QFuture<DiagResult> reverseDNS(const QString &ip,
                                          const QCNetworkDiagnosticsOptions &options,
                                          QCNetworkCancelToken *cancelToken = nullptr);

    /**
     * @brief TCP 连接测试
     *
     * 测试到指定主机和端口的 TCP 连通性。
     *
     * @param host 主机名或 IP 地址
     * @param options 诊断配置，包含端口与超时
     * @param cancelToken 可选取消令牌；取消或析构时终止 socket
     * @return 异步测试结果
     *
     * `details` 仅暴露当前实现可诊断信息，不保证为稳定 schema。
     */
    static QFuture<DiagResult> testConnection(const QString &host,
                                              const QCNetworkDiagnosticsOptions &options,
                                              QCNetworkCancelToken *cancelToken = nullptr);

    /**
     * @brief SSL/TLS 证书检查
     *
     * 检查 SSL 证书的有效性和详细信息；握手成功后关闭诊断连接不改变检查结果。
     *
     * @param host 主机名
     * @param options 诊断配置，包含端口与超时
     * @param cancelToken 可选取消令牌；取消或析构时终止 socket
     * @return 异步检查结果
     *
     * `details` 仅暴露当前实现可诊断信息，不保证为稳定 schema。
     */
    static QFuture<DiagResult> checkSSL(const QString &host,
                                        const QCNetworkDiagnosticsOptions &options,
                                        QCNetworkCancelToken *cancelToken = nullptr);

    /**
     * @brief HTTP 探测
     *
     * 测试 HTTP/HTTPS 请求的连通性与响应状态。
     * 传输结果中 `url` 是起始地址，`finalURL` 是实际最终地址，无法取得时省略。
     * 两者都移除用户信息、查询和片段。
     *
     * @param url 要探测的 URL
     * @param options 诊断配置，包含超时
     * @param cancelToken 可选取消令牌；取消或析构时取消 reply
     * @return 异步探测结果
     *
     * `details` 仅暴露当前实现可诊断信息，不保证为稳定 schema。
     */
    static QFuture<DiagResult> probeHTTP(const QUrl &url,
                                         const QCNetworkDiagnosticsOptions &options,
                                         QCNetworkCancelToken *cancelToken = nullptr);

    /**
     * @brief 综合诊断
     *
     * 对指定 URL 串行执行 DNS、连接、SSL（如适用）与 HTTP 诊断。
     *
     * @param url 要诊断的 URL
     * @param options 诊断配置，子步骤共享该配置中的超时参数
     * @param cancelToken 可选取消令牌；取消或析构时终止当前子步骤
     * @return 异步诊断结果。`details` 当前包含子步骤结果与 `overallHealth`，
     * 但不保证为稳定 schema。
     */
    static QFuture<DiagResult> diagnose(const QUrl &url,
                                        const QCNetworkDiagnosticsOptions &options,
                                        QCNetworkCancelToken *cancelToken = nullptr);

    /**
     * @brief Ping 测试（ICMP Echo）
     *
     * 使用系统能力或外部命令测试主机可达性与网络延迟。
     *
     * @param host 主机名或 IP 地址
     * @param options 诊断配置，包含 ping 次数与单次超时
     * @param cancelToken 可选取消令牌；取消或析构时终止 lookup/process
     * @return 异步测试结果
     *
     * @note 当前实现可能依赖外部 `ping` 命令或原始套接字权限。
     * @note `details` 仅暴露当前实现可诊断信息，不保证为稳定 schema。
     */
    static QFuture<DiagResult> ping(const QString &host,
                                    const QCNetworkDiagnosticsOptions &options,
                                    QCNetworkCancelToken *cancelToken = nullptr);

    /**
     * @brief Traceroute 路由跟踪
     *
     * 跟踪到目标主机的网络路径，并返回逐跳诊断结果。
     *
     * @param host 主机名或 IP 地址
     * @param options 诊断配置，包含最大跳数与每跳超时
     * @param cancelToken 可选取消令牌；取消或析构时终止 lookup/process
     * @return 异步测试结果
     *
     * @note 当前实现可能依赖外部 `traceroute` / `tracert` 命令或原始套接字权限。
     * @note `details` 仅暴露当前实现可诊断信息，不保证为稳定 schema。
     */
    static QFuture<DiagResult> traceroute(const QString &host,
                                          const QCNetworkDiagnosticsOptions &options,
                                          QCNetworkCancelToken *cancelToken = nullptr);

private:
    QCNetworkDiagnostics() = delete; // 静态类，禁止实例化
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, DiagResult)
Q_DECLARE_SHARED_NS_EXT(QCurl, QCNetworkDiagnosticsOptions)

#endif // QCNETWORKDIAGNOSTICS_H
