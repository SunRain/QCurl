/**
 * @file
 * @brief 在缓存检查点应用响应并安全排队发布，不解释缓存策略。
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkCachePolicy.h"
#include "QCNetworkReply.h"
#include "QCNetworkReply_p.h"
#include "private/QCNetworkCacheIntegration_p.h"
#include "private/QCNetworkReplyCache_p.h"
#include "private/QCNetworkReplyExecution_p.h"
#include "private/QCNetworkReplyRuntime_p.h"

#include <QPointer>
#include <QTimer>

namespace QCurl {
namespace {

bool managerUsesCookies(const QCNetworkAccessManager *manager)
{
    return manager
           && (manager->shareHandleConfig().shareCookies() || !manager->cookieFilePath().isEmpty());
}

void scheduleOnlyCacheMiss(QCNetworkReply *reply)
{
    const QPointer<QCNetworkReply> observer(reply);
    QTimer::singleShot(0, reply, [observer]() {
        if (observer) {
            observer->abortWithError(NetworkError::InvalidRequest,
                                     QStringLiteral("Cache miss with OnlyCache policy"));
        }
    });
}

Internal::SignalEmissionResult rejectOversizedCacheReplay(QCNetworkReplyPrivate *reply)
{
    const auto &response = reply->transferState->response;
    reply->transferState->lifecycle
        .recordResponseLimit(response.targetResponseConfirmed() ? response.status() : 0,
                             QStringLiteral("Unread cached response body exceeds the 1 MiB limit; "
                                            "bounded retention is incomplete"));
    // 本地拒绝回放不构造原生完成码，也不清除已经取得的网络诊断。
    return reply->setState(ReplyState::Error);
}

} // namespace

void Internal::QCNetworkReplyExecution::prepareCacheCollection(QCNetworkReply *reply,
                                                               QCNetworkAccessManager *manager)
{
    auto *d          = reply->d_func();
    const auto limit = d->cache.collectionLimit(d->request,
                                                d->httpMethod,
                                                managerUsesCookies(manager),
                                                manager ? manager->cache() : nullptr);
    d->transferState->response.beginCacheCollection(limit);
    const bool collectTiming = manager && manager->cache()
                               && (d->httpMethod == HttpMethod::Get
                                   || d->httpMethod == HttpMethod::Head)
                               && d->request.cachePolicy() != QCNetworkCachePolicy::OnlyNetwork
                               && !requestForbidsCacheStorage(d->request);
    d->transferState->response.collectExchangeTiming(collectTiming || d->cache.isRevalidating());
}

bool Internal::QCNetworkReplyExecution::completeFromCache(QCNetworkReply *reply,
                                                          QCNetworkAccessManager *manager)
{
    const QPointer<QCNetworkReply> observer(reply);
    auto *d             = reply->d_func();
    const auto decision = d->cache.lookupForExecution(d->request, manager && manager->cache());
    if (decision.readMode
        && reply->loadFromCache(*decision.readMode == QCNetworkCacheReadMode::AllowStale)) {
        return true;
    }
    if (!observer || d->transferState->lifecycle.isTerminal()) {
        return true;
    }
    if (decision.requireHit) {
        d->setError(NetworkError::InvalidRequest,
                    QStringLiteral("Cache miss with OnlyCache policy"));
        scheduleOnlyCacheMiss(reply);
        return true;
    }
    return false;
}

bool Internal::QCNetworkReplyExecution::tryPreferNetworkCacheFallback(QCNetworkReply *reply)
{
    if (!reply) {
        return false;
    }
    auto *d              = reply->d_func();
    const auto &response = d->transferState->response;
    const ReplyCacheNetworkFacts facts{!response.rawHeaderData().isEmpty(),
                                       d->transferState->lifecycle.bytesDownloaded(),
                                       response.bytesAvailable(),
                                       response.retainedCacheBodyBytes()};
    if (!d->cache.allowFallback(facts)) {
        return false;
    }
    return reply->loadFromCache(true);
}

Internal::SignalEmissionResult Internal::QCNetworkReplyExecution::restoreRevalidatedCacheResponse(
    QCNetworkReply *reply)
{
    auto *d           = reply->d_func();
    const auto holder = d->transferState;
    const auto replay = d->cache.revalidate(d->httpMethod,
                                            holder->response.status(),
                                            holder->response.rawHeaders(),
                                            holder->response.exchangeTiming());
    if (!replay) {
        return SignalEmissionResult::Alive;
    }
    holder->response.applyResponseHeaders(replay->status, replay->rawHeaders, true);
    if (replay->body) {
        if (!holder->response.applyCachedBody(*replay->body, true)) {
            return rejectOversizedCacheReplay(d);
        }
        if (!replay->body->isEmpty()) {
            return emitReplySignal(QPointer<QCNetworkReply>(reply),
                                   [](QCNetworkReply *observer) { Q_EMIT observer->readyRead(); });
        }
    }
    return SignalEmissionResult::Alive;
}

void Internal::QCNetworkReplyExecution::storeCacheResponse(QCNetworkReply *reply)
{
    auto *d           = reply->d_func();
    auto *manager     = qobject_cast<QCNetworkAccessManager *>(reply->parent());
    const auto holder = d->transferState;
    // 后端虚调用可同步销毁任一参与对象，状态和输入独立持有，存储逐次检查弱观察。
    const auto request     = d->request;
    const auto method      = d->httpMethod;
    QCNetworkCache *cache  = manager ? manager->cache() : nullptr;
    const bool usesCookies = managerUsesCookies(manager);
    const auto &response   = holder->response;
    if (!response.needsExchangeTiming() && !response.exchangeTiming()) {
        return; // 纯缓存回放没有新的交换事实，不重复写回。
    }
    const ReplyCacheStoreFacts facts{holder->lifecycle.error(),
                                     response.status(),
                                     response.rawHeaders(),
                                     response.cacheCandidateComplete(),
                                     response.cacheCandidate(),
                                     response.exchangeTiming()};
    const auto context = d->cache;
    context.store(request, method, usesCookies, {cache, reply, manager}, facts);
}

bool QCNetworkReply::loadFromCache(bool ignoreExpiry)
{
    Q_D(QCNetworkReply);
    const QPointer<QCNetworkReply> observer(this);
    auto *manager      = qobject_cast<QCNetworkAccessManager *>(parent());
    const auto context = d->cache;
    const auto request = d->request;
    const auto replay  = context.lookup(request,
                                        d->httpMethod,
                                        managerUsesCookies(manager),
                                        manager ? manager->cache() : nullptr,
                                        ignoreExpiry ? QCNetworkCacheReadMode::AllowStale
                                                     : QCNetworkCacheReadMode::FreshOnly);
    if (!observer || d->transferState->lifecycle.isTerminal()) {
        return true;
    }
    if (!replay) {
        return false;
    }
    Internal::resetReplyForReplay(d);
    d->transferState->lifecycle.acceptCachedResult();
    d->transferState->response.applyResponseHeaders(replay->status, replay->rawHeaders);
    // 合成头的物化时刻不是新的缓存交换；回放不得再次写回或刷新实体年龄。
    d->transferState->response.collectExchangeTiming(false);

    // 首次执行可能发生在中间件回调内，不能让它在写入端收到通知前取走正文。
    QTimer::singleShot(0, this, [observer, body = *replay->body]() {
        if (!observer) {
            return;
        }
        auto *d = observer->d_func();
        if (d->transferState->lifecycle.isTerminal()) {
            return;
        }
        if (!d->transferState->response.applyCachedBody(body, false)) {
            Q_UNUSED(rejectOversizedCacheReplay(d));
            return;
        }
        if (!body.isEmpty() && Internal::emitReplySignal(observer, [](QCNetworkReply *reply) {
                                   Q_EMIT reply->readyRead();
                               }) == Internal::SignalEmissionResult::Destroyed) {
            return;
        }
        Q_UNUSED(d->setState(ReplyState::Finished));
    });
    return true;
}

} // namespace QCurl
