#include "QCNetworkProxyConfig.h"

#include <QRegularExpression>
#include <QSharedData>
#include <QUrl>

namespace QCurl {
namespace {

QString normalizedProxyHost(const QString &host)
{
    if (!host.contains(u':')) {
        const auto ace = QUrl::toAce(host);
        // DNS 全名的文本长度上限不计末尾可选的根标签点。
        if (ace.size() > (ace.endsWith('.') ? 254 : 253)) {
            return {};
        }
        return QString::fromLatin1(ace);
    }

    const QString literal = host.startsWith(u'[') && host.endsWith(u']')
                                ? host.sliced(1, host.size() - 2)
                                : host;
    // 单独解析 IPv6 地址；可选的 scope id 只接受未保留字符。
    static const QRegularExpression ipv6Literal(
        QStringLiteral("\\A([0-9A-Fa-f:.]+)(%[A-Za-z0-9._~-]+)?\\z"));
    const auto match = ipv6Literal.match(literal);
    if (!match.hasMatch()) {
        return {};
    }
    QUrl address;
    address.setHost(match.captured(1), QUrl::StrictMode);
    if (!address.isValid()) {
        return {};
    }
    return u'[' + address.host() + match.captured(2) + u']';
}

} // namespace

/// @brief 保存代理 TLS 策略的隐式共享配置。
class QCNetworkProxyTlsConfigData : public QSharedData
{
public:
    bool verifyPeer = true;
    bool verifyHost = true;
    QString caCertPath;
    std::optional<QCNetworkTlsVersion> minTlsVersion = std::nullopt;
    QString cipherList;
    QString tls13Ciphers;
    QCUnsupportedSecurityOptionPolicy unsupportedSecurityPolicy
        = QCUnsupportedSecurityOptionPolicy::Fail;
};

/// @brief 保存代理连接参数的隐式共享配置。
class QCNetworkProxyConfigData : public QSharedData
{
public:
    QCNetworkProxyConfig::ProxyType type = QCNetworkProxyConfig::ProxyType::None;
    QString hostName;
    bool hasValidHost = false;
    quint16 port      = 0;
    QString userName;
    QString password;
    std::optional<QCNetworkProxyConfig::ProxyTlsConfig> tlsConfig = std::nullopt;
};

QCNetworkProxyConfig::ProxyTlsConfig::ProxyTlsConfig()
    : d(new QCNetworkProxyTlsConfigData)
{}

QCNetworkProxyConfig::ProxyTlsConfig::ProxyTlsConfig(const ProxyTlsConfig &other) = default;

QCNetworkProxyConfig::ProxyTlsConfig::ProxyTlsConfig(ProxyTlsConfig &&other) noexcept = default;

QCNetworkProxyConfig::ProxyTlsConfig::~ProxyTlsConfig() = default;

QCNetworkProxyConfig::ProxyTlsConfig &QCNetworkProxyConfig::ProxyTlsConfig::operator=(
    const ProxyTlsConfig &other) = default;

QCNetworkProxyConfig::ProxyTlsConfig &QCNetworkProxyConfig::ProxyTlsConfig::operator=(
    ProxyTlsConfig &&other) noexcept = default;

void QCNetworkProxyConfig::ProxyTlsConfig::swap(ProxyTlsConfig &other) noexcept
{
    d.swap(other.d);
}

bool QCNetworkProxyConfig::ProxyTlsConfig::verifyPeer() const
{
    return d->verifyPeer;
}

void QCNetworkProxyConfig::ProxyTlsConfig::setVerifyPeer(bool value)
{
    d->verifyPeer = value;
}

bool QCNetworkProxyConfig::ProxyTlsConfig::verifyHost() const
{
    return d->verifyHost;
}

void QCNetworkProxyConfig::ProxyTlsConfig::setVerifyHost(bool value)
{
    d->verifyHost = value;
}

QString QCNetworkProxyConfig::ProxyTlsConfig::caCertPath() const
{
    return d->caCertPath;
}

void QCNetworkProxyConfig::ProxyTlsConfig::setCaCertPath(const QString &path)
{
    d->caCertPath = path;
}

std::optional<QCNetworkTlsVersion> QCNetworkProxyConfig::ProxyTlsConfig::minTlsVersion() const
{
    return d->minTlsVersion;
}

void QCNetworkProxyConfig::ProxyTlsConfig::setMinTlsVersion(
    const std::optional<QCNetworkTlsVersion> &version)
{
    d->minTlsVersion = version;
}

QString QCNetworkProxyConfig::ProxyTlsConfig::cipherList() const
{
    return d->cipherList;
}

void QCNetworkProxyConfig::ProxyTlsConfig::setCipherList(const QString &cipherList)
{
    d->cipherList = cipherList;
}

QString QCNetworkProxyConfig::ProxyTlsConfig::tls13Ciphers() const
{
    return d->tls13Ciphers;
}

void QCNetworkProxyConfig::ProxyTlsConfig::setTls13Ciphers(const QString &cipherList)
{
    d->tls13Ciphers = cipherList;
}

QCUnsupportedSecurityOptionPolicy QCNetworkProxyConfig::ProxyTlsConfig::unsupportedSecurityPolicy()
    const
{
    return d->unsupportedSecurityPolicy;
}

void QCNetworkProxyConfig::ProxyTlsConfig::setUnsupportedSecurityPolicy(
    QCUnsupportedSecurityOptionPolicy policy)
{
    d->unsupportedSecurityPolicy = policy;
}

QCNetworkProxyConfig::QCNetworkProxyConfig()
    : d(new QCNetworkProxyConfigData)
{}

QCNetworkProxyConfig::QCNetworkProxyConfig(const QCNetworkProxyConfig &other) = default;

QCNetworkProxyConfig::QCNetworkProxyConfig(QCNetworkProxyConfig &&other) noexcept = default;

QCNetworkProxyConfig::~QCNetworkProxyConfig() = default;

QCNetworkProxyConfig &QCNetworkProxyConfig::operator=(const QCNetworkProxyConfig &other) = default;

QCNetworkProxyConfig &QCNetworkProxyConfig::operator=(
    QCNetworkProxyConfig &&other) noexcept = default;

void QCNetworkProxyConfig::swap(QCNetworkProxyConfig &other) noexcept
{
    d.swap(other.d);
}

QCNetworkProxyConfig::ProxyType QCNetworkProxyConfig::type() const
{
    return d->type;
}

void QCNetworkProxyConfig::setType(ProxyType value)
{
    d->type = value;
}

QString QCNetworkProxyConfig::hostName() const
{
    return d->hostName;
}

void QCNetworkProxyConfig::setHostName(const QString &hostName)
{
    const auto normalized = normalizedProxyHost(hostName);
    d->hasValidHost       = !normalized.isEmpty();
    d->hostName           = d->hasValidHost ? normalized : hostName;
}

quint16 QCNetworkProxyConfig::port() const
{
    return d->port;
}

void QCNetworkProxyConfig::setPort(quint16 port)
{
    d->port = port;
}

QString QCNetworkProxyConfig::userName() const
{
    return d->userName;
}

void QCNetworkProxyConfig::setUserName(const QString &userName)
{
    d->userName = userName;
}

QString QCNetworkProxyConfig::password() const
{
    return d->password;
}

void QCNetworkProxyConfig::setPassword(const QString &password)
{
    d->password = password;
}

std::optional<QCNetworkProxyConfig::ProxyTlsConfig> QCNetworkProxyConfig::tlsConfig() const
{
    return d->tlsConfig;
}

void QCNetworkProxyConfig::setTlsConfig(const ProxyTlsConfig &config)
{
    d->tlsConfig = config;
}

void QCNetworkProxyConfig::clearTlsConfig()
{
    d->tlsConfig.reset();
}

bool QCNetworkProxyConfig::isValid() const noexcept
{
    switch (d->type) {
        case ProxyType::None:
            return true;
        case ProxyType::Http:
        case ProxyType::Https:
        case ProxyType::Socks4:
        case ProxyType::Socks4A:
        case ProxyType::Socks5:
        case ProxyType::Socks5Hostname:
            return d->hasValidHost && d->port > 0;
    }
    return false;
}

} // namespace QCurl
