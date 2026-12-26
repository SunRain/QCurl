/**
 * @file
 * @brief 实现离线请求捕获与按接收阶段计时的异步回放。
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkReply.h"
#include "QCNetworkReply_p.h"
#include "QCNetworkTimeoutConfig.h"
#include "private/QCNetworkMockProvider_p.h"
#include "private/QCNetworkReplyBodySource_p.h"
#include "private/QCNetworkReplyConfigurationExecution_p.h"
#include "private/QCNetworkReplyExecution_p.h"
#include "private/QCNetworkReplyMockChaos_p.h"
#include "private/QCNetworkReplyResponse_p.h"
#include "private/QCNetworkReplyRuntime_p.h"

#include <QPointer>
#include <QTimer>

namespace QCurl::Internal {
namespace {

void captureMockRequest(const QCNetworkMockProvider &provider,
                        void *handler,
                        const QCNetworkReplyPrivate *reply)
{
    if (!provider.captureEnabled(handler)) {
        return;
    }

    const auto &normalized = reply->transferState->configuration.plan().normalized;
    const auto &body       = normalized.body;
    QCNetworkCapturedRequestSnapshot captured;
    captured.url    = normalized.request.url();
    captured.method = normalized.method;
    if (normalized.method == HttpMethod::Custom) {
        captured.customMethod = body.customMethod;
    }
    captured.followLocation = normalized.request.followLocation();
    const auto timeouts     = normalized.request.timeoutConfig();
    if (timeouts.connectTimeout().has_value()) {
        captured.connectTimeoutMs = timeouts.connectTimeout()->count();
    }
    if (timeouts.receiveIdleTimeout()) {
        captured.receiveIdleTimeoutMs = timeouts.receiveIdleTimeout()->count();
    }
    if (timeouts.totalTimeout().has_value()) {
        captured.totalTimeoutMs = timeouts.totalTimeout()->count();
    }
    captured.headers = normalized.request.rawHeaders();

    captured.bodySize      = body.hasKnownSize()
                                 ? static_cast<qsizetype>(qMax<qint64>(0, body.sizeBytes))
                                 : body.inlineBytes.size();
    const int previewLimit = provider.captureBodyPreviewLimit(handler);
    captured.bodyPreview   = previewLimit > 0 ? body.inlineBytes.left(previewLimit) : QByteArray();
    provider.recordRequest(handler, captured);
}

[[nodiscard]] bool isTerminal(const QCNetworkReplyPrivate *reply)
{
    return reply->transferState->lifecycle.isTerminal();
}

SignalEmissionResult applyMockPayload(const QPointer<QCNetworkReply> &reply,
                                      QCNetworkReplyPrivate *replyPrivate,
                                      const QCNetworkMockData &mockData)
{
    resetReplyForReplay(replyPrivate);
    auto &response = replyPrivate->transferState->response;
    response.applyReplayHeaders(mockData.statusCode, mockData.headers, mockData.rawHeaderData);
    if (!mockData.headers.isEmpty()
        || (mockData.rawHeaderData && !mockData.rawHeaderData->isEmpty())
        || !mockData.response.isEmpty()) {
        replyPrivate->transferState->receiveIdle.receivedBytes();
    }
    if (!mockData.response.isEmpty()) {
        if (!response.appendBody(mockData.response)) {
            replyPrivate->transferState->lifecycle
                .recordResponseLimit(response.targetResponseConfirmed() ? response.status() : 0,
                                     QStringLiteral(
                                         "Unread body of the rejected response exceeds the 1 MiB "
                                         "limit; bounded retention is incomplete"));
            return SignalEmissionResult::Alive;
        }
        replyPrivate->transferState->lifecycle.observeReplayedBody(mockData.response.size());
        if (emitReplySignal(reply, [](QCNetworkReply *observer) { Q_EMIT observer->readyRead(); })
            == SignalEmissionResult::Destroyed) {
            return SignalEmissionResult::Destroyed;
        }
    }
    return SignalEmissionResult::Alive;
}

void replayMockResponse(const QPointer<QCNetworkReply> &reply,
                        QCNetworkReplyPrivate *replyPrivate,
                        HttpMethod method,
                        const QUrl &url)
{
    if (!reply || isTerminal(replyPrivate)) {
        return;
    }

    auto *manager        = qobject_cast<QCNetworkAccessManager *>(reply->parent());
    const auto *provider = networkMockProvider();
    void *handler        = provider && manager ? provider->handlerForManager(manager) : nullptr;
    if (!handler) {
        replyPrivate->setError(NetworkError::InvalidRequest, QStringLiteral("MockHandler: not set"));
        Q_UNUSED(replyPrivate->setState(ReplyState::Error));
        return;
    }

    QCNetworkMockData mockData;
    if (!provider->consumeMock(handler, method, url, mockData)) {
        replyPrivate
            ->setError(NetworkError::InvalidRequest,
                       QStringLiteral("MockHandler: no mock matched for %1").arg(url.toString()));
        Q_UNUSED(replyPrivate->setState(ReplyState::Error));
        return;
    }
    if (startMockChaosReplay(reply, replyPrivate, mockData, method, url)) {
        return;
    }

    if (applyMockPayload(reply, replyPrivate, mockData) == SignalEmissionResult::Destroyed) {
        return;
    }
    QCNetworkReplyExecution::finishMock(replyPrivate, mockData);
}

} // namespace

void QCNetworkReplyExecution::finishMock(QCNetworkReplyPrivate *replyPrivate,
                                         const QCNetworkMockData &mockData)
{
    auto &lifecycle = replyPrivate->transferState->lifecycle;
    if (lifecycle.isTerminal()) {
        return;
    }
    replyPrivate->transferState->receiveIdle.stop();
    const bool expired = replyPrivate->transferState->receiveIdle.expired();
    const auto info = lifecycle.classifyMockResult(mockData.isError || expired,
                                                   expired ? NetworkError::ConnectionTimeout
                                                           : mockData.error,
                                                   mockData.statusCode,
                                                   replyPrivate->transferState->bodySource.failure(),
                                                   expired);
    if (info.error == NetworkError::NoError) {
        Q_UNUSED(replyPrivate->setState(ReplyState::Finished));
        return;
    }
    const auto retry = advanceReplyRetryIfNeeded(replyPrivate, info.error);
    if (retry.emissionResult == SignalEmissionResult::Destroyed || isTerminal(replyPrivate)) {
        return;
    }
    if (retry.delay.has_value()) {
        scheduleAsyncReplyRetry(QPointer<QCNetworkReply>(replyPrivate->qObject()),
                                replyPrivate,
                                retry.delay.value());
        return;
    }
    lifecycle.recordError(info.error, info.message, info.receiveIdleTimeout);
    Q_UNUSED(replyPrivate->setState(ReplyState::Error));
}

bool QCNetworkReplyExecution::dispatchMock(QCNetworkReply *reply, QCNetworkAccessManager *manager)
{
    const auto *provider = networkMockProvider();
    void *handler        = provider && manager ? provider->handlerForManager(manager) : nullptr;
    if (!handler) {
        return false;
    }

    auto *d                = reply->d_func();
    const auto &normalized = d->transferState->configuration.plan().normalized;
    captureMockRequest(*provider, handler, d);
    if (!provider->hasMock(handler, normalized.method, normalized.request.url())) {
        return false;
    }

    Q_UNUSED(
        publishReplyCurlConfigurationResult(d,
                                            d->transferState->configuration.mockConflictWarnings()));
    if (d->setState(ReplyState::Running) == SignalEmissionResult::Destroyed
        || d->transferState->lifecycle.isTerminal()) {
        return true;
    }
    // Mock 无真实连接阶段：在 Running 后明确进入已连接、等待首响应的阶段。
    d->transferState->receiveIdle.beginRequest(nullptr);
    QPointer<QCNetworkReply> safeReply(reply);
    const HttpMethod method = normalized.method;
    const QUrl url          = normalized.request.url();
    const auto generation   = d->transferState->receiveIdle.generation();
    QTimer::singleShot(qMax(0, provider->globalDelay(handler)),
                       reply,
                       [safeReply, d, method, url, generation]() {
                           if (safeReply && !d->transferState->receiveIdle.expired()
                               && generation == d->transferState->receiveIdle.generation()) {
                               replayMockResponse(safeReply, d, method, url);
                           }
                       });
    return true;
}

} // namespace QCurl::Internal
