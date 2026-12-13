#include "QCNetworkAccessManager.h"

#include <QSharedData>

namespace QCurl {

bool QCNetworkAccessManager::importCookies(const QList<QCCookie> &cookies)
{
    return importCookies(cookies, QUrl());
}

std::optional<QList<QCCookie>> QCNetworkAccessManager::exportCookies() const
{
    return exportCookies(QUrl());
}

QFuture<QCCookieOperationResult> QCNetworkAccessManager::importCookiesAsync(
    const QList<QCCookie> &cookies)
{
    return importCookiesAsync(cookies, QUrl());
}

QFuture<QCCookieExportResult> QCNetworkAccessManager::exportCookiesAsync() const
{
    return exportCookiesAsync(QUrl());
}

/// @brief 保存 access manager share handle 的隐式共享配置。
class ShareHandleConfigData : public QSharedData
{
public:
    bool shareCookies    = false;
    bool shareSslSession = false;
};

/// @brief 保存 HSTS 与 Alt-Svc 持久化的隐式共享配置。
class HstsAltSvcCacheConfigData : public QSharedData
{
public:
    QString hstsFilePath;
    QString altSvcFilePath;
};

QCNetworkAccessManager::ShareHandleConfig::ShareHandleConfig()
    : d(new ShareHandleConfigData)
{}

QCNetworkAccessManager::ShareHandleConfig::ShareHandleConfig(
    const ShareHandleConfig &other) = default;

QCNetworkAccessManager::ShareHandleConfig::ShareHandleConfig(
    ShareHandleConfig &&other) noexcept = default;

QCNetworkAccessManager::ShareHandleConfig::~ShareHandleConfig() = default;

QCNetworkAccessManager::ShareHandleConfig &QCNetworkAccessManager::ShareHandleConfig::operator=(
    const ShareHandleConfig &other) = default;

QCNetworkAccessManager::ShareHandleConfig &QCNetworkAccessManager::ShareHandleConfig::operator=(
    ShareHandleConfig &&other) noexcept = default;

void QCNetworkAccessManager::ShareHandleConfig::swap(ShareHandleConfig &other) noexcept
{
    d.swap(other.d);
}

bool QCNetworkAccessManager::ShareHandleConfig::shareCookies() const noexcept
{
    return d->shareCookies;
}

void QCNetworkAccessManager::ShareHandleConfig::setShareCookies(bool enabled)
{
    d->shareCookies = enabled;
}

bool QCNetworkAccessManager::ShareHandleConfig::shareSslSession() const noexcept
{
    return d->shareSslSession;
}

void QCNetworkAccessManager::ShareHandleConfig::setShareSslSession(bool enabled)
{
    d->shareSslSession = enabled;
}

bool QCNetworkAccessManager::ShareHandleConfig::enabled() const noexcept
{
    return d->shareCookies || d->shareSslSession;
}

QCNetworkAccessManager::HstsAltSvcCacheConfig::HstsAltSvcCacheConfig()
    : d(new HstsAltSvcCacheConfigData)
{}

QCNetworkAccessManager::HstsAltSvcCacheConfig::HstsAltSvcCacheConfig(
    const HstsAltSvcCacheConfig &other) = default;

QCNetworkAccessManager::HstsAltSvcCacheConfig::HstsAltSvcCacheConfig(
    HstsAltSvcCacheConfig &&other) noexcept = default;

QCNetworkAccessManager::HstsAltSvcCacheConfig::~HstsAltSvcCacheConfig() = default;

QCNetworkAccessManager::HstsAltSvcCacheConfig &
QCNetworkAccessManager::HstsAltSvcCacheConfig::operator=(
    const HstsAltSvcCacheConfig &other) = default;

QCNetworkAccessManager::HstsAltSvcCacheConfig &
QCNetworkAccessManager::HstsAltSvcCacheConfig::operator=(
    HstsAltSvcCacheConfig &&other) noexcept = default;

void QCNetworkAccessManager::HstsAltSvcCacheConfig::swap(HstsAltSvcCacheConfig &other) noexcept
{
    d.swap(other.d);
}

QString QCNetworkAccessManager::HstsAltSvcCacheConfig::hstsFilePath() const
{
    return d->hstsFilePath;
}

void QCNetworkAccessManager::HstsAltSvcCacheConfig::setHstsFilePath(const QString &path)
{
    d->hstsFilePath = path;
}

QString QCNetworkAccessManager::HstsAltSvcCacheConfig::altSvcFilePath() const
{
    return d->altSvcFilePath;
}

void QCNetworkAccessManager::HstsAltSvcCacheConfig::setAltSvcFilePath(const QString &path)
{
    d->altSvcFilePath = path;
}

bool QCNetworkAccessManager::HstsAltSvcCacheConfig::enabled() const noexcept
{
    return !d->hstsFilePath.isEmpty() || !d->altSvcFilePath.isEmpty();
}

} // namespace QCurl
