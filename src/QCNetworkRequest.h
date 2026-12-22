/**
 * @file
 * @brief 声明网络请求配置对象。
 */

#ifndef QCNETWORKREQUEST_H
#define QCNETWORKREQUEST_H

#include "QCGlobal.h"
#include "QCNetworkLaneKey.h"
#include "QCNetworkRequestConfig.h"
#include "QCNetworkTypes.h"

#include <QByteArray>
#include <QList>
#include <QSharedDataPointer>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <chrono>
#include <optional>

class QDebug;
namespace QCurl {
class QCNetworkRequestPrivate;
class QCNetworkSslConfig;
class QCNetworkProxyConfig;
class QCNetworkTimeoutConfig;
class QCNetworkRetryPolicy;
enum class QCNetworkHttpVersion;
enum class QCNetworkRequestPriority;
enum class QCNetworkCachePolicy;
enum class QCNetworkDiagnosticQueryPolicy;

/** HTTP 请求值语义配置对象。 */
class QCURL_EXPORT QCNetworkRequest
{
public:
    QCNetworkRequest();
    explicit QCNetworkRequest(const QUrl &url);
    QCNetworkRequest(const QCNetworkRequest &other);
    /// 移动共享状态；源对象可析构或重新赋值。
    QCNetworkRequest(QCNetworkRequest &&other) noexcept;
    ~QCNetworkRequest();

    QCNetworkRequest &operator=(const QCNetworkRequest &other);
    /// 移动赋值共享状态；源对象可析构或重新赋值。
    QCNetworkRequest &operator=(QCNetworkRequest &&other) noexcept;

    /// 交换共享状态，不分离或分配数据。
    void swap(QCNetworkRequest &other) noexcept;

    /// 比较请求身份字段及有序头字段对；名称忽略大小写，值区分大小写，执行配置族不参与。
    friend bool operator==(const QCNetworkRequest &lhs, const QCNetworkRequest &rhs)
    {
        return comparesEqual(lhs, rhs);
    }
    /// 返回请求身份字段是否不同；比较规则与 operator== 相同。
    friend bool operator!=(const QCNetworkRequest &lhs, const QCNetworkRequest &rhs)
    {
        return !comparesEqual(lhs, rhs);
    }

    /// 返回请求 URL；默认构造时为空 URL。
    QUrl url() const;
    /// 设置请求 URL；不做网络访问或合法性探测。
    QCNetworkRequest &setUrl(const QUrl &url);

    /// 设置是否跟随重定向；默认关闭，传入 true 才会自动访问跳转目标。
    QCNetworkRequest &setFollowLocation(bool followLocation);
    /// 返回是否跟随重定向。
    bool followLocation() const;

    /**
     * @brief 设置最大重定向次数。
     * @return 成功时返回 `Applied`；负值返回 `InvalidArgument`，请求保持原状态。
     */
    [[nodiscard]] QCNetworkConfigUpdateResult setMaxRedirects(int maxRedirects);
    /// 返回最大重定向次数；`std::nullopt` 表示使用底层默认。
    [[nodiscard]] std::optional<int> maxRedirects() const;

    QCNetworkRequest &setPostRedirectPolicy(QCNetworkPostRedirectPolicy policy);
    [[nodiscard]] QCNetworkPostRedirectPolicy postRedirectPolicy() const;

    QCNetworkRequest &setAutoRefererEnabled(bool enabled = true);
    [[nodiscard]] bool autoRefererEnabled() const;

    QCNetworkRequest &setReferer(const QString &referer);
    [[nodiscard]] QString referer() const;

    QCNetworkRequest &setAllowUnrestrictedSensitiveHeadersOnRedirect(bool enabled = true);
    [[nodiscard]] bool allowUnrestrictedSensitiveHeadersOnRedirect() const;

    /// 忽略名称大小写替换全部同名字段，保留首项位置并使用新名称拼写；不存在时追加到尾部。
    /// 名称与值在发送前逐项校验；空值沿用 libcurl 的自动字段抑制语义，不删除配置项。
    QCNetworkRequest &setRawHeader(const QByteArray &headerName, const QByteArray &headerValue);
    /// 在尾部追加字段，保留名称拼写及重复值，不合并；校验与空值语义同 setRawHeader()。
    QCNetworkRequest &appendRawHeader(const QByteArray &headerName, const QByteArray &headerValue);
    /// 返回全部有序字段对，保留重复项及名称拼写；修改返回值不改变请求。
    QList<RawHeaderPair> rawHeaders() const;
    /// 忽略名称大小写查询最后一个匹配值；未设置和末项为空时均返回空数组。
    QByteArray rawHeader(const QByteArray &headerName) const;

    /// 设置 64 位闭区间字节范围；仅 start >= 0 且 end >= start 时生成 Range 策略。
    QCNetworkRequest &setRange(qint64 start, qint64 end);
    /// 返回字节范围起点；默认 -1 表示未设置。
    qint64 rangeStart() const;
    /// 返回字节范围终点（含）；默认 -1 表示未设置。
    qint64 rangeEnd() const;

    QCNetworkRequest &setSslConfig(const QCNetworkSslConfig &config);
    [[nodiscard]] QCNetworkSslConfig sslConfig() const;

    /// 显式 None 强制直连；有效端点强制代理并忽略 NO_PROXY；无效配置发送前拒绝。
    QCNetworkRequest &setProxyConfig(const QCNetworkProxyConfig &config);
    /// 未配置时为空，由 libcurl 处理环境代理；不继承 Qt/KDE 全局代理或 PAC。
    [[nodiscard]] std::optional<QCNetworkProxyConfig> proxyConfig() const;

    QCNetworkRequest &setTimeoutConfig(const QCNetworkTimeoutConfig &config);
    [[nodiscard]] QCNetworkTimeoutConfig timeoutConfig() const;

    QCNetworkRequest &setHttpVersion(QCNetworkHttpVersion version);
    [[nodiscard]] QCNetworkHttpVersion httpVersion() const;
    [[nodiscard]] bool isHttpVersionExplicit() const noexcept;

    QCNetworkRequest &setRetryPolicy(const QCNetworkRetryPolicy &policy);
    [[nodiscard]] QCNetworkRetryPolicy retryPolicy() const;
    [[nodiscard]] bool isRetryPolicyExplicit() const noexcept;

    QCNetworkRequest &setHttpAuth(const QCNetworkHttpAuthConfig &config);
    [[nodiscard]] std::optional<QCNetworkHttpAuthConfig> httpAuth() const;
    /// 清空请求级 HTTP 认证配置；不会清理已设置的 raw Authorization header。
    QCNetworkRequest &clearHttpAuth();

    QCNetworkRequest &setRedirectConfig(const QCNetworkRedirectConfig &config);
    [[nodiscard]] QCNetworkRedirectConfig redirectConfig() const;

    QCNetworkRequest &setTransferConfig(const QCNetworkTransferConfig &config);
    [[nodiscard]] QCNetworkTransferConfig transferConfig() const;

    QCNetworkRequest &setTimeout(std::chrono::milliseconds timeout);
    QCNetworkRequest &setConnectTimeout(std::chrono::milliseconds timeout);

    QCNetworkRequest &setAutoDecompressionEnabled(bool enabled = true);
    [[nodiscard]] bool autoDecompressionEnabled() const;

    QCNetworkRequest &setAcceptedEncodings(const QStringList &encodings);
    [[nodiscard]] QStringList acceptedEncodings() const;

    /**
     * @brief 设置请求级下载限速。
     * @param bytesPerSec 正值表示每秒字节上限，`0` 表示清除限速。
     * @return 成功时返回 `Applied`；负值返回 `InvalidArgument`，请求保持原状态。
     */
    [[nodiscard]] QCNetworkConfigUpdateResult setMaxDownloadBytesPerSec(qint64 bytesPerSec);
    [[nodiscard]] std::optional<qint64> maxDownloadBytesPerSec() const;

    /**
     * @brief 设置请求级上传限速。
     * @param bytesPerSec 正值表示每秒字节上限，`0` 表示清除限速。
     * @return 成功时返回 `Applied`；负值返回 `InvalidArgument`，请求保持原状态。
     */
    [[nodiscard]] QCNetworkConfigUpdateResult setMaxUploadBytesPerSec(qint64 bytesPerSec);
    [[nodiscard]] std::optional<qint64> maxUploadBytesPerSec() const;

    /**
     * @brief 设置接收 backpressure 高水位。
     * @param bytes 非负高水位；`0` 表示关闭流控并清除恢复低水位。
     * @return 成功时返回 `Applied`；负值或不高于既有非零低水位时返回
     *         `InvalidArgument`，请求的完整传输配置保持不变。
     */
    [[nodiscard]] QCNetworkConfigUpdateResult setBackpressureLimitBytes(qint64 bytes);
    [[nodiscard]] qint64 backpressureLimitBytes() const noexcept;

    /**
     * @brief 设置接收 backpressure 恢复低水位。
     * @param bytes 非负低水位；`0` 表示使用默认低水位。
     * @return 成功时返回 `Applied`；负值或不小于已启用的高水位时返回
     *         `InvalidArgument`，请求保持原状态。
     */
    [[nodiscard]] QCNetworkConfigUpdateResult setBackpressureResumeBytes(qint64 bytes);
    [[nodiscard]] qint64 backpressureResumeBytes() const noexcept;

    /**
     * @brief 设置 Expect: 100-continue 超时。
     * @param timeout 非负超时时间；`0ms` 表示立即继续发送请求体。
     * @return 成功时返回 `Applied`；负值返回 `InvalidArgument`，请求保持原状态。
     */
    [[nodiscard]] QCNetworkConfigUpdateResult setExpect100ContinueTimeout(
        std::chrono::milliseconds timeout);
    [[nodiscard]] std::optional<std::chrono::milliseconds> expect100ContinueTimeout() const;

    QCNetworkRequest &setIpResolve(QCNetworkIpResolve resolve);
    [[nodiscard]] std::optional<QCNetworkIpResolve> ipResolve() const;

    /**
     * @brief 原子更新 host:port:IPv4 解析覆盖；空列表清除，非法条目保留原值。
     * @note 只改变地址解析，URL、Host 与 TLS 验证主机保持原域名。
     * 原列表按 CURLOPT_RESOLVE 适配，同键后条目生效；地址族选择仍限制可用地址。
     * 此值属于请求副本；缓存传播由 resolveIsolation() 决定，清除列表不等于清空缓存。
     * 更新不改变隔离策略或内部 CONNECT_TO 列表。
     * Unicode 与 ACE 主机按 QUrl::toAce() 统一规范化；编码失败返回 InvalidArgument。
     */
    [[nodiscard]] QCNetworkConfigUpdateResult setResolveOverride(const QStringList &entries);
    /** 返回 Qt URL 可匹配的 ACE 主机条目；未配置或已清除时返回 nullopt。 */
    [[nodiscard]] std::optional<QStringList> resolveOverride() const;

    /**
     * @brief 原子更新解析隔离策略；不修改解析覆盖或内部 CONNECT_TO 列表。
     * @return 两个合法值及重复设置返回 Applied；非法枚举值返回 InvalidArgument，
     *         请求完整配置保持不变。
     * @note 仅更新请求值，不创建网络资源、清理缓存或修改已经提交的传输快照。
     */
    [[nodiscard]] QCNetworkConfigUpdateResult setResolveIsolation(
        QCNetworkResolveIsolation isolation);
    /// 返回解析隔离策略；默认 Isolated，空解析列表不改变此值。
    [[nodiscard]] QCNetworkResolveIsolation resolveIsolation() const noexcept;

#ifdef QCURL_ENABLE_ADVANCED_REQUEST_NETWORK_PATH_API
    /**
     * @brief 设置 Happy Eyeballs 连接尝试间隔；0ms 表示立即尝试。
     * @return 非负值返回 Applied；负值返回 InvalidArgument，保留原配置。
     */
    [[nodiscard]] QCNetworkConfigUpdateResult setHappyEyeballsTimeout(
        std::chrono::milliseconds timeout);
    /// 清除显式间隔、恢复底层默认，并返回当前请求；重复清除不改变其它配置。
    QCNetworkRequest &clearHappyEyeballsTimeout();
    [[nodiscard]] std::optional<std::chrono::milliseconds> happyEyeballsTimeout() const;

    QCNetworkRequest &setNetworkInterface(const QString &interfaceName);
    [[nodiscard]] std::optional<QString> networkInterface() const;

    /**
     * @brief 原子设置本地端口及原生尝试范围；range 为 0 时仅使用指定端口。
     * @param port 本地端口，取值为 [1, 65535]。
     * @param range 原生端口尝试范围，取值为 [0, 65535]。
     * @return 合法值返回 Applied；任一参数越界返回 InvalidArgument，保留两个原值。
     */
    [[nodiscard]] QCNetworkConfigUpdateResult setLocalPortRange(int port, int range = 0);
    /// 同时清除端口及尝试范围、恢复系统默认分配，并返回当前请求。
    QCNetworkRequest &clearLocalPortRange();
    [[nodiscard]] std::optional<int> localPort() const;
    [[nodiscard]] std::optional<int> localPortRange() const;

    /// 整体替换原生 CONNECT_TO 列表；保留 first-match 和空字段语义，空列表仅清除此项。
    QCNetworkRequest &setConnectTo(const QStringList &entries);
    /// 返回独立的 CONNECT_TO 列表；不修改 resolveOverride 或 resolveIsolation。
    [[nodiscard]] std::optional<QStringList> connectTo() const;

    QCNetworkRequest &setDnsServers(const QStringList &servers);
    [[nodiscard]] std::optional<QStringList> dnsServers() const;

    QCNetworkRequest &setDohUrl(const QUrl &url);
    [[nodiscard]] std::optional<QUrl> dohUrl() const;
#endif

    /// 设置初始协议集合并返回自身；空集合恢复 HTTP 与 HTTPS，非法标志在发送前被拒绝。
    QCNetworkRequest &setAllowedProtocols(QCNetworkProtocols protocols);
    /// 返回显式初始协议集合；未设置或已清空时返回 std::nullopt。
    [[nodiscard]] std::optional<QCNetworkProtocols> allowedProtocols() const;

    /// 设置重定向协议集合并返回自身；空集合恢复默认，非法标志在初始网络访问前被拒绝。
    QCNetworkRequest &setAllowedRedirectProtocols(QCNetworkProtocols protocols);
    /// 返回显式重定向协议集合；未设置或已清空时返回 std::nullopt。
    [[nodiscard]] std::optional<QCNetworkProtocols> allowedRedirectProtocols() const;

    QCNetworkRequest &setUnsupportedSecurityOptionPolicy(QCUnsupportedSecurityOptionPolicy policy);
    [[nodiscard]] QCUnsupportedSecurityOptionPolicy unsupportedSecurityOptionPolicy() const;

    QCNetworkRequest &setLane(const QCNetworkLaneKey &lane);
    [[nodiscard]] QCNetworkLaneKey lane() const;

    QCNetworkRequest &setPriority(QCNetworkRequestPriority priority);
    [[nodiscard]] QCNetworkRequestPriority priority() const;

    QCNetworkRequest &setCachePolicy(QCNetworkCachePolicy policy);
    [[nodiscard]] QCNetworkCachePolicy cachePolicy() const;

    /**
     * @brief 设置初始 query 或完整 URL 的诊断可见性；默认 Redacted，不改变传输或缓存身份。
     * RedactedUrl 隐藏私密地址的主机／路径，以及可能回显地址的 trace／错误自由文本。
     * @return 当前请求，供链式配置使用。
     */
    QCNetworkRequest &setDiagnosticQueryPolicy(QCNetworkDiagnosticQueryPolicy policy);
    /// 返回请求级诊断策略；Full 不开放 userinfo、fragment、敏感头或重定向 query。
    [[nodiscard]] QCNetworkDiagnosticQueryPolicy diagnosticQueryPolicy() const;

    /**
     * @brief 设置认证缓存的 opaque 分区标识。
     *
     * 存在 Authorization、Cookie、HTTP auth 或 TLS client certificate 身份时，
     * 未设置该值的响应不会进入缓存。缓存实现只能持久化其摘要。
     */
    QCNetworkRequest &setCachePartitionKey(const QByteArray &partitionKey);
    [[nodiscard]] QByteArray cachePartitionKey() const;

private:
    friend QCURL_EXPORT bool comparesEqual(const QCNetworkRequest &lhs, const QCNetworkRequest &rhs);

    QSharedDataPointer<QCurl::QCNetworkRequestPrivate> d;
};

QCURL_EXPORT QDebug operator<<(QDebug dbg, const QCNetworkRequest &req);

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCNetworkRequest)

#endif // QCNETWORKREQUEST_H
