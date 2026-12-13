#include "contract_probes.h"
#include "smoke_probes.h"

#include <QCNetworkAccessManager.h>
#include <QCNetworkCancelToken.h>
#include <QCNetworkConnectionPoolConfig.h>
#include <QCNetworkConnectionPoolManager.h>
#include <QCNetworkDefaultLogger.h>
#include <QCNetworkLaneCancelResult.h>
#include <QCNetworkLaneKey.h>
#include <QCNetworkLogger.h>
#include <QCNetworkMiddleware.h>
#include <QCNetworkProxyConfig.h>
#include <QCNetworkReply.h>
#include <QCNetworkRequest.h>
#include <QDateTime>
#include <QList>

namespace {

class ConsumerSmokeLogger : public QCurl::QCNetworkLogger
{
public:
    int count = 0;
    QCurl::NetworkLogEntry lastEntry;

    QCurl::QCNetworkLogResult log(const QCurl::NetworkLogEntry &entry) override
    {
        ++count;
        lastEntry = entry;
        return {};
    }
};

class ConsumerSmokeMiddleware : public QCurl::QCNetworkMiddleware
{
public:
    QString name() const override { return QStringLiteral("ConsumerSmokeMiddleware"); }
};

int managerConfigContract(QCurl::QCNetworkAccessManager &manager,
                          QCurl::QCNetworkRequest &request,
                          QCurl::QCNetworkProxyConfig &proxyConfig)
{
    QCurl::QCNetworkHttpAuthConfig authConfig;
    authConfig.setUserName(QStringLiteral("demo"));
    authConfig.setPassword(QStringLiteral("secret"));
    authConfig.setMethod(QCurl::QCNetworkHttpAuthMethod::AnySafe);
    request.setHttpAuth(authConfig);
    if (!request.httpAuth().has_value()
        || request.httpAuth()->method() != QCurl::QCNetworkHttpAuthMethod::AnySafe) {
        return 11;
    }

    QCurl::QCNetworkAccessManager::ShareHandleConfig shareConfig;
    shareConfig.setShareCookies(true);
    shareConfig.setShareSslSession(true);
    manager.setShareHandleConfig(shareConfig);
    const auto savedShareConfig = manager.shareHandleConfig();
    if (!savedShareConfig.enabled() || !savedShareConfig.shareCookies()
        || !savedShareConfig.shareSslSession()) {
        return 12;
    }

    QCurl::QCNetworkAccessManager::HstsAltSvcCacheConfig cacheConfig;
    cacheConfig.setHstsFilePath(QStringLiteral("/tmp/qcurl-consumer-hsts.txt"));
    cacheConfig.setAltSvcFilePath(QStringLiteral("/tmp/qcurl-consumer-altsvc.txt"));
    manager.setHstsAltSvcCacheConfig(cacheConfig);
    const auto savedCacheConfig = manager.hstsAltSvcCacheConfig();
    if (!savedCacheConfig.enabled()
        || savedCacheConfig.hstsFilePath() != QStringLiteral("/tmp/qcurl-consumer-hsts.txt")
        || savedCacheConfig.altSvcFilePath() != QStringLiteral("/tmp/qcurl-consumer-altsvc.txt")) {
        return 13;
    }

    request.clearHttpAuth();
    proxyConfig.clearTlsConfig();
    request.setProxyConfig(proxyConfig);
    if (request.httpAuth().has_value() || proxyConfig.tlsConfig().has_value()
        || !request.proxyConfig().has_value() || request.proxyConfig()->tlsConfig().has_value()) {
        return 14;
    }
    return 0;
}

int loggerContract(QCurl::QCNetworkAccessManager &manager)
{
    ConsumerSmokeLogger *consumerLogger = nullptr;
    auto logger = QCurl::QCNetworkLoggerHandle::createWithBorrow(&consumerLogger);
    manager.setLogger(logger);
    if (manager.logger() != logger) {
        return 16;
    }

    manager.setDebugTraceEnabled(true);
    if (!manager.debugTraceEnabled()) {
        return 17;
    }

    const QDateTime timestampUtc = QDateTime::currentDateTimeUtc();
    QCurl::NetworkLogEntry entry(QCurl::NetworkLogLevel::Warning,
                                 QStringLiteral("ConsumerSmoke"),
                                 QStringLiteral("manager logger contract"),
                                 timestampUtc);

    if (entry.level() != QCurl::NetworkLogLevel::Warning
        || entry.category() != QStringLiteral("ConsumerSmoke")
        || entry.message() != QStringLiteral("manager logger contract")
        || entry.timestampUtc().offsetFromUtc() != 0
        || entry.timestampUtc().toMSecsSinceEpoch() != timestampUtc.toMSecsSinceEpoch()) {
        return 18;
    }

    if (!logger->log(entry).isSuccess()) {
        return 19;
    }
    if (consumerLogger->count != 1
        || consumerLogger->lastEntry.category() != QStringLiteral("ConsumerSmoke")
        || consumerLogger->lastEntry.message() != QStringLiteral("manager logger contract")) {
        return 19;
    }

    QCurl::QCNetworkDefaultLogger *defaultLoggerImplementation = nullptr;
    auto defaultLogger = QCurl::QCNetworkLoggerHandle::createWithBorrow(
        &defaultLoggerImplementation);
    defaultLoggerImplementation->enableConsoleOutput(false);
    defaultLoggerImplementation->setMinLogLevel(QCurl::NetworkLogLevel::Warning);
    defaultLoggerImplementation->clear();
    manager.setLogger(defaultLogger);
    if (manager.logger() != defaultLogger
        || defaultLoggerImplementation->minLogLevel() != QCurl::NetworkLogLevel::Warning) {
        return 20;
    }

    if (!defaultLogger->log(entry).isSuccess()
        || defaultLoggerImplementation->entries().size() != 1) {
        return 21;
    }
    return 0;
}

int cancelTokenContract()
{
    QCurl::QCNetworkCancelToken cancelToken;
    QCurl::QCNetworkReply *replyToCancel = nullptr;
    QList<QCurl::QCNetworkReply *> repliesToCancel;
    const auto nullAttachResult   = cancelToken.attach(replyToCancel);
    const auto batchAttachResults = cancelToken.attachMultiple(repliesToCancel);
    const auto timeoutResult      = cancelToken.setAutoTimeout(0);
    if (nullAttachResult != QCurl::QCNetworkCancelToken::AttachResult::NullReply
        || !batchAttachResults.isEmpty()
        || timeoutResult != QCurl::QCNetworkCancelToken::CommandResult::NoChange
        || cancelToken.attachedCount() != 0 || cancelToken.isCancelled()) {
        return 22;
    }

    if (cancelToken.cancel() != QCurl::QCNetworkCancelToken::CommandResult::Applied
        || !cancelToken.isCancelled()) {
        return 23;
    }
    return 0;
}

int replyLifecycleContract()
{
    QCurl::QCNetworkReply *replyForDeleteLater = nullptr;
    if (replyForDeleteLater) {
        replyForDeleteLater->deleteLater();
    }
    const QMetaObject &replyMeta = QCurl::QCNetworkReply::staticMetaObject;
    const int deleteLaterIndex   = replyMeta.indexOfSlot("deleteLater()");
    if (deleteLaterIndex < 0 || deleteLaterIndex >= replyMeta.methodOffset()) {
        return 24;
    }
    return 0;
}

int connectionPoolContract()
{
    QCurl::QCNetworkConnectionPoolConfig poolConfig;
    poolConfig.setMaxIdleTime(45);
    poolConfig.setMaxConnectionLifetime(90);
    poolConfig.setMultiplexingEnabled(true);
    poolConfig.setDnsCacheEnabled(true);
    poolConfig.setDnsCacheTimeout(30);
    poolConfig.setMultiMaxTotalConnections(6);
    poolConfig.setMultiMaxHostConnections(2);
    poolConfig.setMultiMaxConcurrentStreams(8);
    poolConfig.setMultiMaxConnects(16);
    if (!poolConfig.isValid() || poolConfig.maxIdleTime() != 45
        || poolConfig.maxConnectionLifetime() != 90 || !poolConfig.multiplexingEnabled()
        || !poolConfig.dnsCacheEnabled() || poolConfig.dnsCacheTimeout() != 30
        || poolConfig.multiMaxTotalConnections().value_or(-1) != 6
        || poolConfig.multiMaxHostConnections().value_or(-1) != 2
        || poolConfig.multiMaxConcurrentStreams().value_or(-1) != 8
        || poolConfig.multiMaxConnects().value_or(-1) != 16) {
        return 24;
    }

    auto *poolManager = QCurl::QCNetworkConnectionPoolManager::instance();
    if (poolManager->setConfig(poolConfig)
        != QCurl::QCNetworkConnectionPoolManager::UpdateResult::Applied) {
        return 25;
    }
    const auto savedPoolConfig = poolManager->config();
    if (savedPoolConfig.multiMaxHostConnections().value_or(0) != 2
        || savedPoolConfig.multiMaxTotalConnections().value_or(0) != 6) {
        return 25;
    }

    const auto poolStats = poolManager->statistics();
    if (poolStats.totalRequests() < 0 || poolStats.reusedConnections() < 0
        || poolStats.reuseRate() < 0.0 || poolStats.activeRequests() < 0) {
        return 26;
    }
    if (poolManager->setConfig(QCurl::QCNetworkConnectionPoolConfig())
        != QCurl::QCNetworkConnectionPoolManager::UpdateResult::Applied) {
        return 27;
    }
    return 0;
}

int middlewareContract(QCurl::QCNetworkAccessManager &manager)
{
    ConsumerSmokeMiddleware middleware;
    manager.addMiddleware(&middleware);
    if (manager.middlewares().size() != 1 || manager.middlewares().first() != &middleware
        || middleware.name() != QStringLiteral("ConsumerSmokeMiddleware")) {
        return 27;
    }
    manager.removeMiddleware(&middleware);
    if (!manager.middlewares().isEmpty()) {
        return 28;
    }
    return 0;
}

} // namespace

int runManagerControlProbe(QCurl::QCNetworkAccessManager &manager,
                           QCurl::QCNetworkRequest &request,
                           QCurl::QCNetworkProxyConfig &proxyConfig)
{
    if (const int result = managerConfigContract(manager, request, proxyConfig); result != 0) {
        return result;
    }
    const QCurl::QCNetworkLaneCancelResult cancelledPending = manager.cancelLaneRequests(
        QCurl::QCNetworkLaneKey::control(),
        QCurl::QCNetworkAccessManager::SchedulerCancelScope::PendingOnly);
    const QCurl::QCNetworkLaneCancelResult cancelledAll = manager.cancelLaneRequests(
        QCurl::QCNetworkLaneKey::control(),
        QCurl::QCNetworkAccessManager::SchedulerCancelScope::PendingAndRunning);
    if (cancelledPending.status() != QCurl::QCNetworkLaneCancelResult::Status::SchedulerDisabled
        || cancelledAll.status() != QCurl::QCNetworkLaneCancelResult::Status::SchedulerDisabled) {
        return 15;
    }

    if (const int result = loggerContract(manager); result != 0) {
        return result;
    }
    if (const int result = cancelTokenContract(); result != 0) {
        return result;
    }
    if (const int result = replyLifecycleContract(); result != 0) {
        return result;
    }
    if (const int result = connectionPoolContract(); result != 0) {
        return result;
    }
    const int cookieStatus = runCookieAsyncResultProbe();
    if (cookieStatus != 0) {
        return cookieStatus;
    }

    if (const int result = middlewareContract(manager); result != 0) {
        return result;
    }
    manager.setLogger({});
    manager.setDebugTraceEnabled(false);
    return (!cancelledPending.isSuccess() && !cancelledAll.isSuccess()) ? 0 : 29;
}
