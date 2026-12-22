/**
 * @file
 * @brief 声明代理配置。
 */

#ifndef QCNETWORKPROXYCONFIG_H
#define QCNETWORKPROXYCONFIG_H

#include "QCGlobal.h"
#include "QCNetworkSslConfig.h"

#include <QSharedDataPointer>
#include <QString>

#include <optional>

namespace QCurl {

class QCNetworkProxyConfigData;
class QCNetworkProxyTlsConfigData;

/**
 * @brief 代理配置类
 *
 * 用于配置 HTTP/SOCKS 代理，支持多种代理类型和认证。
 * HTTP 请求未配置本对象时，沿用 libcurl 的环境代理与绕过规则。
 * 显式 None 强制直连；显式有效代理强制使用指定端点，不受环境 NO_PROXY 绕过。
 * 无效显式配置在发送前拒绝，不回退到环境代理或直连。
 * 环境代理不等同于 Qt/KDE 全局代理或 PAC，本配置不提供桌面代理桥接。
 *
 * @par 示例：HTTP 代理
 * @code
 * QCNetworkProxyConfig proxy;
 * proxy.setType(QCNetworkProxyConfig::ProxyType::Http);
 * proxy.setHostName("proxy.example.com");
 * proxy.setPort(8080);
 * request.setProxyConfig(proxy);
 * @endcode
 *
 * @par 示例：SOCKS5 代理（带认证）
 * @code
 * QCNetworkProxyConfig proxy;
 * proxy.setType(QCNetworkProxyConfig::ProxyType::Socks5);
 * proxy.setHostName("socks.example.com");
 * proxy.setPort(1080);
 * proxy.setUserName("user");
 * proxy.setPassword("pass");
 * request.setProxyConfig(proxy);
 * @endcode
 *
 */
class QCURL_EXPORT QCNetworkProxyConfig
{
public:
    /**
     * @brief 代理类型枚举
     */
    enum class ProxyType {
        None,           ///< 显式强制直连，忽略环境代理
        Http,           ///< HTTP 代理
        Https,          ///< 到代理使用 TLS；是否 CONNECT 取决于目标协议和隧道配置
        Socks4,         ///< SOCKS4 代理
        Socks4A,        ///< SOCKS4A 代理（支持域名解析）
        Socks5,         ///< SOCKS5 代理
        Socks5Hostname, ///< SOCKS5 代理（远程域名解析）
    };

    /**
     * @brief HTTPS proxy 的 TLS 配置（可选）
     *
     * 仅在 type == ProxyType::Https 且 tlsConfig.has_value() 时生效。
     * 默认不设置，避免 silent behavior change。
     */
    class QCURL_EXPORT ProxyTlsConfig
    {
    public:
        ProxyTlsConfig();
        ProxyTlsConfig(const ProxyTlsConfig &other);
        /// 移动共享状态；源对象可析构或重新赋值。
        ProxyTlsConfig(ProxyTlsConfig &&other) noexcept;
        ~ProxyTlsConfig();
        ProxyTlsConfig &operator=(const ProxyTlsConfig &other);
        /// 移动赋值共享状态；源对象可析构或重新赋值。
        ProxyTlsConfig &operator=(ProxyTlsConfig &&other) noexcept;

        /// 交换共享状态，不分离或分配数据。
        void swap(ProxyTlsConfig &other) noexcept;

        [[nodiscard]] bool verifyPeer() const;
        void setVerifyPeer(bool value);

        [[nodiscard]] bool verifyHost() const;
        void setVerifyHost(bool value);

        [[nodiscard]] QString caCertPath() const;
        void setCaCertPath(const QString &path);

        [[nodiscard]] std::optional<QCNetworkTlsVersion> minTlsVersion() const;
        void setMinTlsVersion(const std::optional<QCNetworkTlsVersion> &version);

        [[nodiscard]] QString cipherList() const;
        void setCipherList(const QString &cipherList);

        [[nodiscard]] QString tls13Ciphers() const;
        void setTls13Ciphers(const QString &cipherList);

        [[nodiscard]] QCUnsupportedSecurityOptionPolicy unsupportedSecurityPolicy() const;
        void setUnsupportedSecurityPolicy(QCUnsupportedSecurityOptionPolicy policy);

    private:
        QSharedDataPointer<QCNetworkProxyTlsConfigData> d;
    };

    QCNetworkProxyConfig();
    QCNetworkProxyConfig(const QCNetworkProxyConfig &other);
    /// 移动共享状态；源对象可析构或重新赋值。
    QCNetworkProxyConfig(QCNetworkProxyConfig &&other) noexcept;
    ~QCNetworkProxyConfig();
    QCNetworkProxyConfig &operator=(const QCNetworkProxyConfig &other);
    /// 移动赋值共享状态；源对象可析构或重新赋值。
    QCNetworkProxyConfig &operator=(QCNetworkProxyConfig &&other) noexcept;

    /// 交换共享状态，不分离或分配数据。
    void swap(QCNetworkProxyConfig &other) noexcept;

    [[nodiscard]] ProxyType type() const;
    void setType(ProxyType value);

    /// 有效 DNS 名返回 ASCII 兼容编码（ACE），有效 IPv6 地址返回方括号形式。
    [[nodiscard]] QString hostName() const;
    void setHostName(const QString &hostName);

    [[nodiscard]] quint16 port() const;
    void setPort(quint16 port);

    [[nodiscard]] QString userName() const;
    void setUserName(const QString &userName);

    [[nodiscard]] QString password() const;
    void setPassword(const QString &password);

    [[nodiscard]] std::optional<ProxyTlsConfig> tlsConfig() const;

    /// 设置 HTTPS proxy 的 TLS 配置；清空请使用 clearTlsConfig()。
    void setTlsConfig(const ProxyTlsConfig &config);

    /// 清空 HTTPS proxy 的 TLS 配置，恢复为“不显式设置”。
    void clearTlsConfig();

    /**
     * @brief 检查配置是否有效
     *
     * 验证规则：
     * - type == None 时始终有效，执行请求时直连并忽略其他代理字段。
     * - 未知类型无效。已支持的代理类型要求 port > 0，hostName 是 DNS 名、IPv4 或 IPv6 地址。
     *   IPv6 可带或不带方括号。主机字段不接受 URL、端口、用户信息、路径、查询或片段。
     * - 代理协议由 type 决定，端口与认证信息分别来自 port、userName 和 password 字段。
     *
     * @return bool true 表示配置有效
     */
    [[nodiscard]] bool isValid() const noexcept;

private:
    QSharedDataPointer<QCNetworkProxyConfigData> d;
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCNetworkProxyConfig)
Q_DECLARE_SHARED_NS_EXT(QCurl, QCNetworkProxyConfig::ProxyTlsConfig)

#endif // QCNETWORKPROXYCONFIG_H
