/**
 * @file
 * @brief 编排 QCNetworkReply 终态发布与原生回调适配。
 */

#include "QCCurlMultiManager.h"
#include "QCNetworkDiagnosticsHttp_p.h"
#include "QCNetworkLogger.h"
#include "QCNetworkReply_p.h"
#include "private/QCNetworkReplyBodySource_p.h"
#include "private/QCNetworkReplyCallbacks_p.h"
#include "private/QCNetworkReplyConfigurationExecution_p.h"
#include "private/QCNetworkReplyExecution_p.h"
#include "private/QCNetworkReplyFlowControlExecution_p.h"
#include "private/QCNetworkReplyProperties_p.h"
#include "private/QCNetworkReplyResponse_p.h"
#include "private/QCNetworkReplyRuntime_p.h"

#include <QMetaObject>
#include <QPointer>

#include <utility>

namespace QCurl {

namespace {

[[nodiscard]] QString httpProbeFinalUrl(CURL *handle)
{
    char *effectiveUrl = nullptr;
    if (!handle || curl_easy_getinfo(handle, CURLINFO_EFFECTIVE_URL, &effectiveUrl) != CURLE_OK
        || !effectiveUrl || !*effectiveUrl) {
        return {};
    }

    // 地址由 easy handle 借出，跨库只交付去掉敏感字段的自有值。
    const auto url = QUrl::fromEncoded(QByteArray(effectiveUrl), QUrl::StrictMode);
    return url.isValid() && !url.isRelative() ? Internal::redactDiagnosticUrl(url) : QString{};
}

[[nodiscard]] QPointer<QCNetworkReply> callbackObserver(QCNetworkReplyPrivate *reply)
{
    return reply ? QPointer<QCNetworkReply>(reply->qObject()) : QPointer<QCNetworkReply>();
}

Internal::SignalEmissionResult completeFinishedReply(QCNetworkReplyPrivate *reply,
                                                     const QPointer<QCNetworkReply> &observer)
{
    // 缓存后端的 insert() 是外部虚调用，可同步销毁 reply；清理只经独立持有的 transfer state。
    const auto holder = reply->transferState;
    Internal::QCNetworkReplyExecution::storeCacheResponse(reply->qObject());
    holder->response.releaseCacheCandidate();
    return Internal::emitReplySignal(observer, [](QCNetworkReply *q) { Q_EMIT q->finished(); });
}

Internal::SignalEmissionResult emitTerminalSignals(QCNetworkReplyPrivate *reply,
                                                   const QPointer<QCNetworkReply> &observer,
                                                   ReplyState newState)
{
    if (newState == ReplyState::Finished) {
        return completeFinishedReply(reply, observer);
    } else if (newState == ReplyState::Error) {
        const NetworkError errorCode = reply->transferState->lifecycle.error();
        if (Internal::emitReplySignal(observer,
                                      [errorCode](QCNetworkReply *q) {
                                          Q_EMIT q->errorOccurred(errorCode);
                                      })
            == Internal::SignalEmissionResult::Destroyed) {
            return Internal::SignalEmissionResult::Destroyed;
        }
        return Internal::emitReplySignal(observer, [](QCNetworkReply *q) { Q_EMIT q->finished(); });
    } else if (newState == ReplyState::Cancelled) {
        if (Internal::emitReplySignal(observer, [](QCNetworkReply *q) { Q_EMIT q->cancelled(); })
            == Internal::SignalEmissionResult::Destroyed) {
            return Internal::SignalEmissionResult::Destroyed;
        }
        return Internal::emitReplySignal(observer, [](QCNetworkReply *q) { Q_EMIT q->finished(); });
    }
    return Internal::SignalEmissionResult::Alive;
}

} // namespace

Internal::SignalEmissionResult QCNetworkReplyPrivate::setState(ReplyState newState,
                                                               QObject *notificationBarrier)
{
    Q_Q(QCNetworkReply);
    const auto holder = transferState;
    auto &lifecycle   = holder->lifecycle;
    if (lifecycle.state() == newState || lifecycle.isTerminal()) {
        return Internal::SignalEmissionResult::Alive;
    }

    if (newState == ReplyState::Finished) {
        if (Internal::QCNetworkReplyExecution::restoreRevalidatedCacheResponse(q)
            == Internal::SignalEmissionResult::Destroyed) {
            return Internal::SignalEmissionResult::Destroyed;
        }
    }
    // 304 恢复会发布 readyRead；同步取消已经完成请求时不能再次提交 Finished。
    if (!lifecycle.transition(newState)) {
        return Internal::SignalEmissionResult::Alive;
    }
    if (lifecycle.isTerminal() && terminalCommitObserver) {
        const auto observer = terminalCommitObserver;
        observer();
    }
    Internal::ReplyFlowChange terminalFlowChange;
    if (lifecycle.isTerminal()) {
        holder->receiveIdle.stop();
        holder->trace.stop();
        holder->transportDomain.reset();
        finishPoolRequest();
        if (newState != ReplyState::Finished) {
            holder->response.releaseCacheCandidate();
        }
        terminalFlowChange = Internal::clearReplyFlowControlOnTerminalState(this);
    }
    if (newState == ReplyState::Finished || newState == ReplyState::Error) {
        holder->response.parseHeaders();
    }
    if (lifecycle.isTerminal() && managedReplyCreationInProgress) {
        creationTerminalNotificationPending = true;
        creationTerminalState               = newState;
        creationTerminalFlowChange          = terminalFlowChange;
        return Internal::SignalEmissionResult::Alive;
    }
    if (notificationBarrier) {
        queueStateNotification(notificationBarrier, newState, terminalFlowChange);
        return Internal::SignalEmissionResult::Alive;
    }
    return publishState(newState, terminalFlowChange);
}

void QCNetworkReplyPrivate::queueStateNotification(QObject *barrier,
                                                   ReplyState state,
                                                   const Internal::ReplyFlowChange &flowChange)
{
    // 成员析构早于 QPointer 失效；独立通知票据必须先撤销，分发前也先消费。
    pendingTerminalNotification = QSharedPointer<bool>::create(true);
    const QPointer<QCNetworkReply> observer(qObject());
    const auto pending = pendingTerminalNotification;
    const auto publish = [this, observer, pending, state, flowChange]() {
        if (observer && std::exchange(*pending, false)) {
            Q_UNUSED(publishState(state, flowChange));
        }
    };
    if (barrier) {
        // 不在 token 派生析构栈内分发；只在屏障销毁后排队，闭包不访问 token。
        QObject::connect(barrier, &QObject::destroyed, qObject(), publish, Qt::QueuedConnection);
    } else {
        // 创建期取消要等最后一个可重入创建/调度钩子退出，不能被其嵌套循环提前处理。
        QMetaObject::invokeMethod(qObject(), publish, Qt::QueuedConnection);
    }
}

void QCNetworkReplyPrivate::finishManagedReplyCreation()
{
    if (!managedReplyCreationInProgress) {
        return;
    }
    managedReplyCreationInProgress = false;
    if (!creationTerminalNotificationPending) {
        return;
    }

    creationTerminalNotificationPending = false;
    queueStateNotification(nullptr, creationTerminalState, creationTerminalFlowChange);
}

Internal::SignalEmissionResult QCNetworkReplyPrivate::publishState(
    ReplyState newState, const Internal::ReplyFlowChange &terminalFlowChange)
{
    const QPointer<QCNetworkReply> observer(qObject());
    if (Internal::publishReplyTerminalFlowChange(this, terminalFlowChange)
        == Internal::SignalEmissionResult::Destroyed) {
        return Internal::SignalEmissionResult::Destroyed;
    }
    if (Internal::emitReplySignal(observer,
                                  [newState](QCNetworkReply *reply) {
                                      Q_EMIT reply->stateChanged(newState);
                                  })
        == Internal::SignalEmissionResult::Destroyed) {
        return Internal::SignalEmissionResult::Destroyed;
    }

    return emitTerminalSignals(this, observer, newState);
}

void QCNetworkReplyPrivate::setError(NetworkError error, const QString &message)
{
    transferState->lifecycle.recordError(error, message);
}

// ==================
// Curl 静态回调函数实现
// ==================

size_t QCNetworkReplyPrivate::curlWriteCallback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    auto *reply = static_cast<QCNetworkReplyPrivate *>(userdata);
    return Internal::writeReplyCurlCallback(ptr,
                                            size,
                                            nmemb,
                                            reply ? reply->transferState.data() : nullptr,
                                            callbackObserver(reply),
                                            reply ? reply->activeCurlHandle() : nullptr);
}

size_t QCNetworkReplyPrivate::curlHeaderCallback(char *ptr,
                                                 size_t size,
                                                 size_t nmemb,
                                                 void *userdata)
{
    auto *reply = static_cast<QCNetworkReplyPrivate *>(userdata);
    return Internal::headerReplyCurlCallback(ptr,
                                             size,
                                             nmemb,
                                             reply ? reply->transferState.data() : nullptr);
}

size_t QCNetworkReplyPrivate::curlReadCallback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    Internal::ReplyCurlCallbackScope callbackScope;
    auto *reply = static_cast<QCNetworkReplyPrivate *>(userdata);

    return Internal::readReplyBodySourceCallback(ptr,
                                                 size,
                                                 nmemb,
                                                 reply ? reply->transferState.data() : nullptr,
                                                 callbackObserver(reply));
}

int QCNetworkReplyPrivate::curlSeekCallback(void *userdata, curl_off_t offset, int origin)
{
    auto *reply = static_cast<QCNetworkReplyPrivate *>(userdata);
    return Internal::seekReplyBodySourceCallback(reply ? reply->transferState.data() : nullptr,
                                                 offset,
                                                 origin);
}

int QCNetworkReplyPrivate::curlProgressCallback(
    void *userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    auto *reply = static_cast<QCNetworkReplyPrivate *>(userdata);
    return Internal::progressReplyCurlCallback(reply ? reply->transferState.data() : nullptr,
                                               callbackObserver(reply),
                                               dltotal,
                                               dlnow,
                                               ultotal,
                                               ulnow);
}

int QCNetworkReplyPrivate::curlDebugCallback(
    CURL *handle, curl_infotype type, char *data, size_t size, void *userptr)
{
    Internal::ReplyCurlCallbackScope callbackScope;
    auto *d = static_cast<QCNetworkReplyPrivate *>(userptr);
    if (!d || !d->q_ptr) {
        return 0;
    }

    if (d->transferState->lifecycle.isTerminal()) {
        return 0;
    }

    if (handle == d->curlManager.handle()) {
        d->transferState->response.observeNativeFollow(handle);
        if (type == CURLINFO_HEADER_IN) {
            d->transferState->response.observeNativeHeader();
        }
#ifdef QCURL_ENABLE_TEST_HOOKS
        Internal::observeReplyTraceForTest(d->q_ptr,
                                           handle,
                                           d->curlManager.handle(),
                                           type,
                                           QByteArrayView(data, static_cast<qsizetype>(size)));
#endif
    }
    if (!d->debugTraceEnabled) {
        return 0;
    }

    const auto logger = d->logger;
    if (!logger) {
        return 0;
    }

    const auto callback
        = Internal::inspectTraceCallback(handle,
                                         d->curlManager.handle(),
                                         QByteArrayView(data, static_cast<qsizetype>(size)));
    const QString message = d->transferState->trace.consume(type, callback);
    if (message.isEmpty()) {
        return 0;
    }

    static_cast<void>(logger->log(NetworkLogLevel::Debug, QStringLiteral("Trace"), message));
    return 0;
}

void QCNetworkReplyPrivate::onCurlMultiFinished(CURLcode curlCode, long httpStatusCode)
{
    Q_Q(QCNetworkReply);

    const auto holder = transferState;
    auto &lifecycle   = holder->lifecycle;
    if (transferRemovalRequested || lifecycle.isTerminal()) {
        return;
    }

    curl_off_t downloaded = -1;
    if (curlManager.handle()
        && curl_easy_getinfo(curlManager.handle(), CURLINFO_SIZE_DOWNLOAD_T, &downloaded)
               == CURLE_OK) {
        lifecycle.observeTransferBytes(static_cast<qint64>(downloaded));
    }

    holder->observeConnectionReuse(curlManager.handle());

    auto &response = holder->response;
    response.commitStatus(static_cast<int>(httpStatusCode));
    response.parseHeaders();
    bool ok                   = false;
    const qint64 existingSize = q->property(Internal::replyproperties::kResumableExistingSize)
                                    .toLongLong(&ok);
    const auto info = lifecycle.classifyNetworkResult(curlCode,
                                                      response.status(),
                                                      holder->bodySource.failure(),
                                                      holder->bodySource.device() != nullptr,
                                                      ok
                                                          && response.rangeAlreadyComplete(
                                                              existingSize),
                                                      holder->receiveIdle.expired());
    finishAttempt(info);
}

void QCNetworkReplyPrivate::finishAttempt(const Internal::ReplyAttemptErrorInfo &info)
{
    Q_Q(QCNetworkReply);
    const auto holder = transferState;
    auto &lifecycle   = holder->lifecycle;
    if (transferRemovalRequested || lifecycle.isTerminal()) {
        return;
    }
    if (info.error != NetworkError::NoError) {
        const auto retry = Internal::advanceReplyRetryIfNeeded(this, info.error);
        if (retry.emissionResult == Internal::SignalEmissionResult::Destroyed
            || lifecycle.isTerminal()) {
            return;
        }
        if (retry.delay.has_value()) {
            Internal::scheduleAsyncReplyRetry(QPointer<QCNetworkReply>(q),
                                              this,
                                              retry.delay.value());
            return;
        }
        if (Internal::QCNetworkReplyExecution::tryPreferNetworkCacheFallback(q)) {
            return;
        }

        lifecycle.recordError(info.error, info.message, info.receiveIdleTimeout);
    }

    // 只发布最终尝试。动态属性通知可能同步取消或销毁 reply。
    if (q->property(Internal::kHttpProbeFinalUrl).isValid()) {
        const QPointer<QCNetworkReply> observer(q);
        q->setProperty(Internal::kHttpProbeFinalUrl, httpProbeFinalUrl(curlManager.handle()));
        if (!observer || lifecycle.isTerminal()) {
            return;
        }
    }
    Q_UNUSED(
        setState(info.error == NetworkError::NoError ? ReplyState::Finished : ReplyState::Error));
}

} // namespace QCurl
