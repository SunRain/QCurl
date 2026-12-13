// SPDX-License-Identifier: MIT
// Copyright (c) 2025 QCurl Project

#include "QCNetworkConnectionPoolConfig.h"

#include <QSharedData>

#include <limits>

namespace QCurl {

namespace {

constexpr int kDefaultMaxIdleTimeSeconds           = 60;
constexpr int kDefaultMaxConnectionLifetimeSeconds = 120;
constexpr int kDefaultDnsCacheTimeoutSeconds       = 60;

constexpr int kConservativeMaxConnectionsPerHost        = 2;
constexpr int kConservativeMaxTotalConnections          = 10;
constexpr int kConservativeMaxIdleTimeSeconds           = 30;
constexpr int kConservativeMaxConnectionLifetimeSeconds = 60;

constexpr int kAggressiveMaxConnectionsPerHost        = 10;
constexpr int kAggressiveMaxTotalConnections          = 100;
constexpr int kAggressiveMaxIdleTimeSeconds           = 120;
constexpr int kAggressiveMaxConnectionLifetimeSeconds = 300;

constexpr int kHttp2MaxConnectionsPerHost        = 2;
constexpr int kHttp2MaxTotalConnections          = 20;
constexpr int kHttp2MaxIdleTimeSeconds           = 90;
constexpr int kHttp2MaxConnectionLifetimeSeconds = 180;

} // namespace

/// 连接池配置的共享存储；空 optional 表示保留 libcurl 默认 multi 限制。
class QCNetworkConnectionPoolConfigData : public QSharedData
{
public:
    std::optional<long> multiMaxTotalConnections  = std::nullopt;
    std::optional<long> multiMaxHostConnections   = std::nullopt;
    std::optional<long> multiMaxConcurrentStreams = std::nullopt;
    std::optional<long> multiMaxConnects          = std::nullopt;
    int maxIdleTime                               = kDefaultMaxIdleTimeSeconds;
    int maxConnectionLifetime                     = kDefaultMaxConnectionLifetimeSeconds;
    bool enableMultiplexing                       = true;
    bool enableDnsCache                           = true;
    int dnsCacheTimeout                           = kDefaultDnsCacheTimeoutSeconds;
};

QCNetworkConnectionPoolConfig::QCNetworkConnectionPoolConfig()
    : d(new QCNetworkConnectionPoolConfigData)
{}

QCNetworkConnectionPoolConfig::QCNetworkConnectionPoolConfig(
    const QCNetworkConnectionPoolConfig &other) = default;

QCNetworkConnectionPoolConfig::QCNetworkConnectionPoolConfig(
    QCNetworkConnectionPoolConfig &&other) noexcept = default;

QCNetworkConnectionPoolConfig::~QCNetworkConnectionPoolConfig() = default;

QCNetworkConnectionPoolConfig &QCNetworkConnectionPoolConfig::operator=(
    const QCNetworkConnectionPoolConfig &other) = default;

QCNetworkConnectionPoolConfig &QCNetworkConnectionPoolConfig::operator=(
    QCNetworkConnectionPoolConfig &&other) noexcept = default;

void QCNetworkConnectionPoolConfig::swap(QCNetworkConnectionPoolConfig &other) noexcept
{
    d.swap(other.d);
}

std::optional<long> QCNetworkConnectionPoolConfig::multiMaxTotalConnections() const
{
    return d->multiMaxTotalConnections;
}

void QCNetworkConnectionPoolConfig::setMultiMaxTotalConnections(long value)
{
    d->multiMaxTotalConnections = value;
}

void QCNetworkConnectionPoolConfig::clearMultiMaxTotalConnections()
{
    d->multiMaxTotalConnections.reset();
}

std::optional<long> QCNetworkConnectionPoolConfig::multiMaxHostConnections() const
{
    return d->multiMaxHostConnections;
}

void QCNetworkConnectionPoolConfig::setMultiMaxHostConnections(long value)
{
    d->multiMaxHostConnections = value;
}

void QCNetworkConnectionPoolConfig::clearMultiMaxHostConnections()
{
    d->multiMaxHostConnections.reset();
}

std::optional<long> QCNetworkConnectionPoolConfig::multiMaxConcurrentStreams() const
{
    return d->multiMaxConcurrentStreams;
}

void QCNetworkConnectionPoolConfig::setMultiMaxConcurrentStreams(long value)
{
    d->multiMaxConcurrentStreams = value;
}

void QCNetworkConnectionPoolConfig::clearMultiMaxConcurrentStreams()
{
    d->multiMaxConcurrentStreams.reset();
}

std::optional<long> QCNetworkConnectionPoolConfig::multiMaxConnects() const
{
    return d->multiMaxConnects;
}

void QCNetworkConnectionPoolConfig::setMultiMaxConnects(long value)
{
    d->multiMaxConnects = value;
}

void QCNetworkConnectionPoolConfig::clearMultiMaxConnects()
{
    d->multiMaxConnects.reset();
}

int QCNetworkConnectionPoolConfig::maxIdleTime() const
{
    return d->maxIdleTime;
}

void QCNetworkConnectionPoolConfig::setMaxIdleTime(int seconds)
{
    d->maxIdleTime = seconds;
}

int QCNetworkConnectionPoolConfig::maxConnectionLifetime() const
{
    return d->maxConnectionLifetime;
}

void QCNetworkConnectionPoolConfig::setMaxConnectionLifetime(int seconds)
{
    d->maxConnectionLifetime = seconds;
}

bool QCNetworkConnectionPoolConfig::multiplexingEnabled() const
{
    return d->enableMultiplexing;
}

void QCNetworkConnectionPoolConfig::setMultiplexingEnabled(bool enabled)
{
    d->enableMultiplexing = enabled;
}

bool QCNetworkConnectionPoolConfig::dnsCacheEnabled() const
{
    return d->enableDnsCache;
}

void QCNetworkConnectionPoolConfig::setDnsCacheEnabled(bool enabled)
{
    d->enableDnsCache = enabled;
}

int QCNetworkConnectionPoolConfig::dnsCacheTimeout() const
{
    return d->dnsCacheTimeout;
}

void QCNetworkConnectionPoolConfig::setDnsCacheTimeout(int seconds)
{
    d->dnsCacheTimeout = seconds;
}

bool QCNetworkConnectionPoolConfig::isValid() const
{
    const long streams = d->multiMaxConcurrentStreams.value_or(100);
    const long cached  = d->multiMaxConnects.value_or(0);
    return d->maxIdleTime >= 0 && d->maxConnectionLifetime >= 0 && d->dnsCacheTimeout >= -1
           && d->multiMaxTotalConnections.value_or(0) >= 0
           && d->multiMaxHostConnections.value_or(0) >= 0 && streams >= 1
           && streams <= std::numeric_limits<int>::max() && cached >= 0
           && static_cast<unsigned long>(cached) <= std::numeric_limits<unsigned int>::max();
}

QCNetworkConnectionPoolConfig QCNetworkConnectionPoolConfig::conservative()
{
    QCNetworkConnectionPoolConfig config;
    config.setMultiMaxHostConnections(kConservativeMaxConnectionsPerHost);
    config.setMultiMaxTotalConnections(kConservativeMaxTotalConnections);
    config.setMaxIdleTime(kConservativeMaxIdleTimeSeconds);
    config.setMaxConnectionLifetime(kConservativeMaxConnectionLifetimeSeconds);
    config.setMultiplexingEnabled(false);
    return config;
}

QCNetworkConnectionPoolConfig QCNetworkConnectionPoolConfig::aggressive()
{
    QCNetworkConnectionPoolConfig config;
    config.setMultiMaxHostConnections(kAggressiveMaxConnectionsPerHost);
    config.setMultiMaxTotalConnections(kAggressiveMaxTotalConnections);
    config.setMaxIdleTime(kAggressiveMaxIdleTimeSeconds);
    config.setMaxConnectionLifetime(kAggressiveMaxConnectionLifetimeSeconds);
    config.setMultiplexingEnabled(true);
    return config;
}

QCNetworkConnectionPoolConfig QCNetworkConnectionPoolConfig::http2Optimized()
{
    QCNetworkConnectionPoolConfig config;
    config.setMultiMaxHostConnections(kHttp2MaxConnectionsPerHost);
    config.setMultiMaxTotalConnections(kHttp2MaxTotalConnections);
    config.setMaxIdleTime(kHttp2MaxIdleTimeSeconds);
    config.setMaxConnectionLifetime(kHttp2MaxConnectionLifetimeSeconds);
    config.setMultiplexingEnabled(true);
    return config;
}

} // namespace QCurl
