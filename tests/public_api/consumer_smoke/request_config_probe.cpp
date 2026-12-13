#include "../shared_value_contract.h"
#include "contract_probes.h"

#include <QCNetworkBody.h>
#include <QCNetworkConnectionPoolConfig.h>
#include <QCNetworkContentEncoding.h>
#include <QCNetworkHttpHeaders.h>
#include <QCNetworkLaneCancelResult.h>
#include <QCNetworkProxyConfig.h>
#include <QCNetworkRequest.h>
#include <QCNetworkRetryPolicy.h>
#include <QCNetworkSchedulerPolicy.h>
#include <QCNetworkTimeoutConfig.h>
#include <QJsonObject>
#include <QString>

#include <type_traits>
#include <utility>

namespace {

using QCurl::PublicApiTest::checkSharedValue;
using QCurl::PublicApiTest::kSharedValueContract;

static_assert(kSharedValueContract<QCurl::QCNetworkRequest>);
static_assert(kSharedValueContract<QCurl::QCNetworkHttpAuthConfig>);
static_assert(kSharedValueContract<QCurl::QCNetworkRedirectConfig>);
static_assert(kSharedValueContract<QCurl::QCNetworkTransferConfig>);
static_assert(kSharedValueContract<QCurl::QCNetworkRetryPolicy>);
static_assert(kSharedValueContract<QCurl::QCNetworkTimeoutConfig>);
static_assert(kSharedValueContract<QCurl::QCNetworkSslConfig>);
static_assert(kSharedValueContract<QCurl::QCNetworkProxyConfig>);
static_assert(kSharedValueContract<QCurl::QCNetworkProxyConfig::ProxyTlsConfig>);
static_assert(kSharedValueContract<QCurl::QCNetworkBody>);
static_assert(kSharedValueContract<QCurl::QCNetworkLaneKey>);
static_assert(kSharedValueContract<QCurl::QCNetworkLaneCancelResult>);
static_assert(kSharedValueContract<QCurl::QCNetworkSchedulerStatistics>);
static_assert(kSharedValueContract<QCurl::QCNetworkSchedulerPolicy>);
static_assert(kSharedValueContract<QCurl::QCNetworkSchedulerPolicy::LaneConfig>);
static_assert(kSharedValueContract<QCurl::QCNetworkConnectionPoolConfig>);

bool checkRequestValueMoves()
{
    using namespace QCurl;
    return checkSharedValue<QCNetworkRequest>(
               [](auto &value, int seed) {
                   value.setRange(seed, seed + 1);
                   return true;
               },
               [](const auto &value) {
                   return std::make_pair(value.rangeStart(), value.rangeEnd());
               })
           && checkSharedValue<QCNetworkHttpAuthConfig>(
               [](auto &value, int seed) {
                   value.setUserName(QString::number(seed));
                   return true;
               },
               [](const auto &value) { return value.userName(); })
           && checkSharedValue<QCNetworkRedirectConfig>(
               [](auto &value, int seed) {
                   return value.setMaxRedirects(seed) == QCNetworkConfigUpdateResult::Applied;
               },
               [](const auto &value) { return value.maxRedirects(); })
           && checkSharedValue<QCNetworkTransferConfig>(
               [](auto &value, int seed) {
                   return value.setMaxDownloadBytesPerSec(seed)
                          == QCNetworkConfigUpdateResult::Applied;
               },
               [](const auto &value) { return value.maxDownloadBytesPerSec(); });
}

bool checkExecutionConfigMoves()
{
    using namespace QCurl;
    return checkSharedValue<QCNetworkRetryPolicy>(
               [](auto &value, int seed) {
                   return value.setMaxRetries(seed) == QCNetworkRetryPolicy::UpdateResult::Applied;
               },
               [](const auto &value) { return value.maxRetries(); })
           && checkSharedValue<QCNetworkTimeoutConfig>(
               [](auto &value, int seed) {
                   value.setTotalTimeout(std::chrono::milliseconds(seed));
                   return true;
               },
               [](const auto &value) { return value.totalTimeout(); })
           && checkSharedValue<QCNetworkSslConfig>(
               [](auto &value, int seed) {
                   value.setCaCertPath(QString::number(seed));
                   return true;
               },
               [](const auto &value) { return value.caCertPath(); })
           && checkSharedValue<QCNetworkProxyConfig>(
               [](auto &value, int seed) {
                   value.setPort(quint16(seed));
                   return true;
               },
               [](const auto &value) { return value.port(); })
           && checkSharedValue<QCNetworkProxyConfig::ProxyTlsConfig>(
               [](auto &value, int seed) {
                   value.setCaCertPath(QString::number(seed));
                   return true;
               },
               [](const auto &value) { return value.caCertPath(); });
}

bool checkPayloadAndLaneMoves()
{
    using namespace QCurl;
    return checkSharedValue<QCNetworkBody>(
               [](auto &value, int seed) {
                   value = QCNetworkBody::fromJson(QJsonObject{{QStringLiteral("seed"), seed}});
                   return true;
               },
               [](const auto &value) { return value.data(); })
           && checkSharedValue<QCNetworkLaneKey>(
               [](auto &value, int seed) {
                   return QCNetworkLaneKey::fromName(QString::number(seed), &value);
               },
               [](const auto &value) { return value.name(); })
           && checkSharedValue<QCNetworkLaneCancelResult>(
               [](auto &value, int seed) {
                   value = QCNetworkLaneCancelResult::success(seed);
                   return true;
               },
               [](const auto &value) { return value.cancelledRequests(); });
}

bool checkSchedulerAndPoolMoves()
{
    using namespace QCurl;
    return checkSharedValue<QCNetworkSchedulerStatistics>(
               [](auto &value, int seed) {
                   value.setCompletedRequests(seed);
                   return true;
               },
               [](const auto &value) { return value.completedRequests(); })
           && checkSharedValue<QCNetworkSchedulerPolicy>(
               [](auto &value, int seed) {
                   value.setMaxConcurrentRequests(seed);
                   return true;
               },
               [](const auto &value) { return value.maxConcurrentRequests(); })
           && checkSharedValue<QCNetworkSchedulerPolicy::LaneConfig>(
               [](auto &value, int seed) {
                   value.setWeight(seed);
                   return true;
               },
               [](const auto &value) { return value.weight(); })
           && checkSharedValue<QCNetworkConnectionPoolConfig>(
               [](auto &value, int seed) {
                   value.setMaxIdleTime(seed);
                   return true;
               },
               [](const auto &value) { return value.maxIdleTime(); });
}

bool checkSchedulerEquality()
{
    using namespace QCurl;
    QCNetworkSchedulerPolicy::LaneConfig lane;
    auto changedLane = lane;
    changedLane.setReservedPerHost(1);
    if (!operator==(lane, lane) || !operator==(lane, QCNetworkSchedulerPolicy::LaneConfig{})
        || operator==(lane, changedLane)) {
        return false;
    }
    const auto original = QCNetworkSchedulerPolicy::defaultPolicy();
    auto changed        = original;
    if (!operator==(original, changed)
        || !operator==(original, QCNetworkSchedulerPolicy::defaultPolicy())
        || !changed.setLaneConfig(QCNetworkLaneKey::control(), changedLane)
        || operator==(original, changed)) {
        return false;
    }
    QCNetworkSchedulerPolicy reordered;
    for (const auto &key : {QCNetworkLaneKey::control(),
                            QCNetworkLaneKey::defaultLane(),
                            QCNetworkLaneKey::transfer(),
                            QCNetworkLaneKey::background()}) {
        if (!reordered.setLaneConfig(key, lane)) {
            return false;
        }
    }
    return !operator==(original, reordered);
}

int checkResolveIsolation(QCurl::QCNetworkRequest &request)
{
    using Isolation  = QCurl::QCNetworkResolveIsolation;
    using Update     = QCurl::QCNetworkConfigUpdateResult;
    const auto rules = QStringList{QStringLiteral("example.invalid:443:127.0.0.1")};
    if (request.resolveIsolation() != Isolation::Isolated
        || request.setResolveOverride(rules) != Update::Applied
        || request.setResolveIsolation(Isolation::NativeShared) != Update::Applied
        || request.resolveOverride() != rules) {
        return 8;
    }
    auto copy = request;
    if (copy.setResolveIsolation(static_cast<Isolation>(-1)) != Update::InvalidArgument
        || copy.resolveIsolation() != Isolation::NativeShared || copy.resolveOverride() != rules
        || copy.setResolveIsolation(Isolation::Isolated) != Update::Applied
        || copy.setResolveOverride({}) != Update::Applied || copy.resolveOverride()
        || request.resolveIsolation() != Isolation::NativeShared
        || request.resolveOverride() != rules) {
        return 8;
    }
    if (request.setResolveOverride({}) != Update::Applied
        || request.resolveIsolation() != Isolation::NativeShared) {
        return 8;
    }
    return 0;
}

int checkResolveRules(QCurl::QCNetworkRequest &request)
{
    const auto resolve = QStringList{QStringLiteral("example.invalid:443:127.0.0.1")};
    using Update       = QCurl::QCNetworkConfigUpdateResult;
    if (request.setResolveOverride(resolve) != Update::Applied
        || request.resolveOverride() != resolve
        || request.setResolveOverride({QStringLiteral("invalid")}) != Update::InvalidArgument
        || request.resolveOverride() != resolve) {
        return 8;
    }
    auto copy = request;
    if (copy.setResolveOverride({}) != Update::Applied || copy.resolveOverride()
        || request.resolveOverride() != resolve) {
        return 8;
    }
    if (request.setResolveOverride({QStringLiteral("BÜCHER.INVALID:443:127.0.0.1")})
            != Update::Applied
        || request.resolveOverride()
               != QStringList{QStringLiteral("xn--bcher-kva.invalid:443:127.0.0.1")}) {
        return 8;
    }
    return 0;
}

} // namespace

int runRequestConfigProbe(QCurl::QCNetworkRequest &request)
{
    static_assert(!std::is_invocable_v<decltype(&QCurl::QCNetworkRequest::setAllowedProtocols),
                                       QCurl::QCNetworkRequest &,
                                       QStringList>);
    if (!checkRequestValueMoves() || !checkExecutionConfigMoves() || !checkPayloadAndLaneMoves()
        || !checkSchedulerAndPoolMoves() || !checkSchedulerEquality()) {
        return 8;
    }
    request.setRawHeader(QCurl::httpheaders::kContentType.toByteArray(),
                         QByteArrayLiteral("application/json"));
    if (request.rawHeader(QByteArrayLiteral("content-type"))
        != QByteArrayLiteral("application/json")) {
        return 8;
    }
    QCurl::QCNetworkRedirectConfig redirectConfig;
    redirectConfig.setFollowLocation(false);
    if (redirectConfig.setMaxRedirects(3) != QCurl::QCNetworkConfigUpdateResult::Applied) {
        return 8;
    }
    redirectConfig.setPostRedirectPolicy(QCurl::QCNetworkPostRedirectPolicy::KeepPost301);

    QCurl::QCNetworkTransferConfig transferConfig;
    transferConfig.setAcceptedEncodings({QString(QCurl::contentencoding::kGzip)});
    transferConfig.setIpResolve(QCurl::QCNetworkIpResolve::Ipv4);
    transferConfig.setAllowedProtocols(QCurl::QCNetworkProtocol::Https);

    request.setRedirectConfig(redirectConfig);
    request.setTransferConfig(transferConfig);
    if (request.followLocation() || request.maxRedirects().value_or(-1) != 3
        || !request.autoDecompressionEnabled()
        || request.ipResolve().value_or(QCurl::QCNetworkIpResolve::Any)
               != QCurl::QCNetworkIpResolve::Ipv4
        || request.allowedProtocols()
               != QCurl::QCNetworkProtocols(QCurl::QCNetworkProtocol::Https)) {
        return 8;
    }

    if (checkResolveIsolation(request) != 0 || checkResolveRules(request) != 0) {
        return 8;
    }
    return 0;
}
