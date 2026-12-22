#include "smoke_probes.h"

#include <QCNetworkAccessManager.h>
#include <QCNetworkCachePolicy.h>
#include <QCNetworkDiagnosticQueryPolicy.h>
#include <QCNetworkHttpMethod.h>
#include <QCNetworkLaneKey.h>
#include <QCNetworkProxyConfig.h>
#include <QCNetworkReply.h>
#include <QCNetworkRequest.h>
#include <QCNetworkRetryPolicy.h>
#include <QCNetworkSchedulerPolicy.h>
#include <QCNetworkSslConfig.h>
#include <QCNetworkTimeoutConfig.h>
#include <QEventLoop>
#include <QTimer>
#include <QUrl>

#include <chrono>

namespace {

int schedulerPolicyContract(QCurl::QCNetworkAccessManager &manager)
{
    QCurl::QCNetworkSchedulerPolicy policy = QCurl::QCNetworkSchedulerPolicy::defaultPolicy();
    policy.setMaxConcurrentRequests(6);
    policy.setMaxRequestsPerHost(2);
    policy.setAdmissionByteBudget(0);

    QCurl::QCNetworkSchedulerPolicy::LaneConfig lane;
    lane.setWeight(3);
    lane.setReservedGlobal(1);
    lane.setReservedPerHost(1);
    QString laneConfigError;
    if (!policy.setLaneConfig(QCurl::QCNetworkLaneKey::control(), lane, &laneConfigError)) {
        return 2;
    }

    QString schedulerPolicyError;
    if (!manager.setSchedulerPolicy(policy, &schedulerPolicyError)) {
        return 2;
    }

    const auto appliedConfig = manager.schedulerPolicy();
    if (appliedConfig.maxConcurrentRequests() < 1 || appliedConfig.maxRequestsPerHost() < 1) {
        return 2;
    }

    QCurl::QCNetworkSchedulerPolicy::LaneConfig appliedLane;
    if (!appliedConfig.laneConfig(QCurl::QCNetworkLaneKey::control(), &appliedLane)) {
        return 3;
    }
    if (appliedLane.weight() < 1) {
        return 3;
    }
    const auto schedulerStats = manager.schedulerStatistics();
    Q_UNUSED(schedulerStats);
    return 0;
}

int securityConfigContract(QCurl::QCNetworkRequest &request,
                           QCurl::QCNetworkProxyConfig &proxyConfig)
{
    QCurl::QCNetworkSslConfig sslConfig;
    sslConfig.setVerifyPeer(true);
    sslConfig.setVerifyHost(true);
    sslConfig.setPinnedPublicKey(QStringLiteral("sha256//consumer-smoke"));
    request.setSslConfig(sslConfig);
    if (!request.sslConfig().verifyPeer() || request.sslConfig().pinnedPublicKey().isEmpty()) {
        return 4;
    }

    proxyConfig.setType(QCurl::QCNetworkProxyConfig::ProxyType::Https);
    proxyConfig.setHostName(QStringLiteral("proxy.example.invalid"));
    proxyConfig.setPort(443);
    proxyConfig.setTlsConfig({});

    QCurl::QCNetworkProxyConfig::ProxyTlsConfig proxyTls;
    proxyTls.setVerifyPeer(true);
    proxyTls.setVerifyHost(true);
    proxyTls.setCipherList(QStringLiteral("TLS_AES_128_GCM_SHA256"));
    proxyConfig.setTlsConfig(proxyTls);
    request.setProxyConfig(proxyConfig);
    if (!request.proxyConfig().has_value() || !request.proxyConfig()->tlsConfig().has_value()) {
        return 5;
    }
    return 0;
}

int orderedRequestHeadersContract()
{
    QCurl::QCNetworkRequest request;
    request.appendRawHeader("X-Order", "first");
    request.appendRawHeader("X-Other", "middle");
    request.appendRawHeader("x-order", "last");
    if (request.rawHeader("X-Order") != QByteArrayLiteral("last")) {
        return 9;
    }

    request.setRawHeader("X-ORDER", "replacement");
    const auto headers = request.rawHeaders();
    if (headers.size() != 2 || headers.at(0) != QCurl::RawHeaderPair("X-ORDER", "replacement")
        || headers.at(1) != QCurl::RawHeaderPair("X-Other", "middle")) {
        return 9;
    }

    return 0;
}

int timeoutAndRetryContract(QCurl::QCNetworkRequest &request)
{
    QCurl::QCNetworkTimeoutConfig timeoutConfig;
    timeoutConfig.setConnectTimeout(std::chrono::seconds(3));
    timeoutConfig.setTotalTimeout(std::chrono::seconds(15));
    request.setTimeoutConfig(timeoutConfig);
    if (!request.timeoutConfig().connectTimeout().has_value()
        || !request.timeoutConfig().totalTimeout().has_value()) {
        return 6;
    }

    QCurl::QCNetworkRetryPolicy retryPolicy;
    if (QCurl::QCNetworkRetryPolicy::tryCreate(3, std::chrono::milliseconds(250), 2.0, &retryPolicy)
            != QCurl::QCNetworkRetryPolicy::UpdateResult::Applied
        || retryPolicy.setRetryMethodPolicy(
               QCurl::QCNetworkRetryMethodPolicy::AllowExplicitIdempotencyKey)
               != QCurl::QCNetworkRetryPolicy::UpdateResult::Applied) {
        return 7;
    }
    request.setRawHeader("Idempotency-Key", "consumer-stable-1");
    request.setRetryPolicy(retryPolicy);
    if (request.retryPolicy().maxRetries() != 3
        || request.retryPolicy().retryMethodPolicy()
               != QCurl::QCNetworkRetryMethodPolicy::AllowExplicitIdempotencyKey) {
        return 7;
    }
    return 0;
}

} // namespace

bool nativeDiagnosticContract(QCurl::QCNetworkAccessManager &manager)
{
    QCurl::QCNetworkRequest request{QUrl()};
    request.setDiagnosticQueryPolicy(QCurl::QCNetworkDiagnosticQueryPolicy::Full);
    auto *reply = manager.get(request);
    request.setDiagnosticQueryPolicy(QCurl::QCNetworkDiagnosticQueryPolicy::Redacted);
    if (reply->diagnosticCurlCode().has_value()
        || reply->diagnosticQueryPolicy() != QCurl::QCNetworkDiagnosticQueryPolicy::Full) {
        return false;
    }
    QEventLoop loop;
    QObject::connect(reply, &QCurl::QCNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer::singleShot(1000, &loop, &QEventLoop::quit);
    loop.exec();
    return reply->isFinished() && reply->error() != QCurl::NetworkError::NoError
           && !reply->diagnosticCurlCode().has_value()
           && reply->diagnosticQueryPolicy() == QCurl::QCNetworkDiagnosticQueryPolicy::Full;
}

int runRequestSetupProbe(QCurl::QCNetworkAccessManager &manager,
                         QCurl::QCNetworkRequest &request,
                         QCurl::QCNetworkProxyConfig &proxyConfig)
{
    if (request.diagnosticQueryPolicy() != QCurl::QCNetworkDiagnosticQueryPolicy::Redacted) {
        return 31;
    }
    request.setDiagnosticQueryPolicy(QCurl::QCNetworkDiagnosticQueryPolicy::Full);
    if (request.diagnosticQueryPolicy() != QCurl::QCNetworkDiagnosticQueryPolicy::Full) {
        return 32;
    }
    request.setFollowLocation(true);
    request.setLane(QCurl::QCNetworkLaneKey::control());

    const auto method = QCurl::HttpMethod::Get;
    if (method != QCurl::HttpMethod::Get) {
        return 1;
    }

    if (const int result = schedulerPolicyContract(manager); result != 0) {
        return result;
    }
    if (const int result = securityConfigContract(request, proxyConfig); result != 0) {
        return result;
    }
    if (const int result = orderedRequestHeadersContract(); result != 0) {
        return result;
    }
    if (const int result = timeoutAndRetryContract(request); result != 0) {
        return result;
    }
    request.setCachePolicy(QCurl::QCNetworkCachePolicy::OnlyNetwork);
    if (request.cachePolicy() != QCurl::QCNetworkCachePolicy::OnlyNetwork) {
        return 8;
    }
    return 0;
}
