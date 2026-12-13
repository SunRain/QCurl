/**
 * @file
 * @brief 在原执行检查点借用 manager 配置、注册 trace 并回卷请求体。
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkReply_p.h"
#include "private/QCNetworkReplyConfigurationExecution_p.h"
#include "private/QCNetworkReplyExecution_p.h"

#include <QPointer>

namespace QCurl::Internal {
namespace {

bool configureHttpStateFiles(QCNetworkReplyPrivate *reply,
                             CURL *easy,
                             const QCNetworkAccessManager *manager)
{
    if (!manager) {
        return true;
    }
    const auto config = manager->hstsAltSvcCacheConfig();
    return publishReplyCurlConfigurationResult(reply,
                                               reply->transferState->configuration
                                                   .applyHttpStateFiles(easy,
                                                                        config.hstsFilePath(),
                                                                        config.altSvcFilePath()));
}

bool configureDebugTrace(QCNetworkReplyPrivate *reply, CURL *easy)
{
    if (!easy || !reply->debugTraceEnabled || !reply->logger) {
        return true;
    }
    const CURLcode code = CurlOptions::setVerbose(easy, true);
    if (code != CURLE_OK) {
        reply->setError(NetworkError::InvalidRequest,
                        QStringLiteral("设置 CURLOPT_VERBOSE 失败（%1）")
                            .arg(QString::fromUtf8(curl_easy_strerror(code))));
        return false;
    }
    if (!setRequiredReplyCallbackOption(reply,
                                        easy,
                                        QCURL_CURL_OPTION(CURLOPT_DEBUGFUNCTION),
                                        QCNetworkReplyPrivate::curlDebugCallback)
        || !setRequiredReplyCallbackOption(reply,
                                           easy,
                                           QCURL_CURL_OPTION(CURLOPT_DEBUGDATA),
                                           reply)) {
        return false;
    }
    reply->transferState->debugCallbackConfigured = true;
    return true;
}

bool rewindBodySource(QCNetworkReplyPrivate *reply)
{
    // 外部 seek 可同步销毁 reply；独立持有整个回卷过程仍需访问的请求体状态。
    const auto holder = reply->transferState;
    auto &source      = holder->bodySource;
    source.clearFailure();
    if (reply->retry.attemptCount() <= 0) {
        return true;
    }
    const QPointer<QCNetworkReply> observer(reply->qObject());
    QString error;
    const bool rewound = source.rewindForRetry(&error);
    if (!observer || holder->lifecycle.isTerminal()) {
        return false;
    }
    if (!rewound) {
        reply->setError(NetworkError::InvalidRequest, error);
        Q_UNUSED(reply->setState(ReplyState::Error));
    }
    return rewound;
}

} // namespace

bool QCNetworkReplyExecution::prepareNetwork(QCNetworkReply *reply, QCNetworkAccessManager *manager)
{
    auto *d             = reply->d_func();
    auto &configuration = d->transferState->configuration;
    CURL *easy          = d->curlManager.handle();
    if (manager) {
        configuration.inheritCookieFile(static_cast<int>(manager->cookieFileMode()),
                                        manager->cookieFilePath());
    }
    prepareCacheCollection(reply, manager);
    const bool configured = publishReplyCurlConfigurationResult(d,
                                                                configuration.applyCookieFile(easy))
                            && configureHttpStateFiles(d, easy, manager)
                            && configureDebugTrace(d, easy);
    if (!configured) {
        Q_UNUSED(d->setState(ReplyState::Error));
        return false;
    }
    // 回卷可能销毁 reply，返回后不能再访问私有状态或继续 admission。
    return rewindBodySource(d);
}

} // namespace QCurl::Internal
