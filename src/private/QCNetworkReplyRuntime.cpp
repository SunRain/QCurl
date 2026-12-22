/**
 * @file
 * @brief 编排重试输出恢复、信号、等待与 capability 发布。
 */

#include "QCNetworkReply_p.h"
#include "private/QCNetworkReplyFlowControlExecution_p.h"
#include "private/QCNetworkReplyResponse_p.h"
#include "private/QCNetworkReplyRuntime_p.h"
#include "private/QCReplyRetry_p.h"

#include <QDebug>
#include <QTimer>

#include <limits>

namespace QCurl::Internal {
namespace {

ReplyRetryAttemptFacts retryAttemptFacts(QCNetworkReplyPrivate *reply, NetworkError error)
{
    const auto holder = reply->transferState;
    ReplyRetryAttemptFacts facts;
    facts.error            = error;
    facts.bodyReplayable   = holder->bodySource.replayable();
    facts.bodyDelivered    = holder->response.bodyDelivered();
    facts.outputRestorable = bool(reply->restoreResponseBeforeRetry);
    facts.elapsed          = std::chrono::milliseconds(holder->lifecycle.elapsedMs());
    if (error == NetworkError::HttpTooManyRequests
        || error == NetworkError::HttpServiceUnavailable) {
        holder->response.parseHeaders();
        facts.retryAfter = holder->response.finalResponseRetryAfter();
    }
    return facts;
}

} // namespace

void appendReplyCapabilityWarning(QCNetworkReplyPrivate *reply, const QString &message)
{
    if (!reply) {
        return;
    }

    reply->transferState->lifecycle.appendWarnings({message});
    // 同时写入 capabilityWarnings 与日志，便于测试断言和现场排障复用同一事实源。
    qWarning() << "QCNetworkReply capability warning:" << message;
}

ReplyRetryAdvanceResult advanceReplyRetryIfNeeded(QCNetworkReplyPrivate *d, NetworkError error)
{
    if (!d) {
        return {};
    }
    const auto holder   = d->transferState;
    const auto proposal = d->retry.evaluate(d->request.retryPolicy(),
                                            d->httpMethod,
                                            d->request,
                                            retryAttemptFacts(d, error));
    if (!proposal) {
        return {};
    }
    const QPointer<QCNetworkReply> observer(d->qObject());
    const auto restoreOutput = d->restoreResponseBeforeRetry;
    const auto outputError   = restoreOutput ? restoreOutput() : std::nullopt;
    if (!observer) {
        return {SignalEmissionResult::Destroyed, std::nullopt};
    }
    if (holder->lifecycle.isTerminal()) {
        return {};
    }
    if (outputError) {
        d->setError(NetworkError::OutputDeviceError, *outputError);
        return {d->setState(ReplyState::Error), std::nullopt};
    }
    d->retry.commit(*proposal);
    // 清除旧 attempt 必须早于可能同步重入的流控恢复通知。
    resetReplyForRetry(d, false);
    if (resetReplyFlowControlForRetry(d) == SignalEmissionResult::Destroyed) {
        return {SignalEmissionResult::Destroyed, std::nullopt};
    }
    if (holder->lifecycle.isTerminal()) {
        return {};
    }
    holder->receiveIdle.reset();
    const int attemptCount = d->retry.attemptCount();
    if (emitReplySignal(observer,
                        [attemptCount, error](QCNetworkReply *reply) {
                            Q_EMIT reply->retryAttempt(attemptCount, error);
                        })
        == SignalEmissionResult::Destroyed) {
        return {SignalEmissionResult::Destroyed, std::nullopt};
    }
    return {SignalEmissionResult::Alive,
            holder->lifecycle.isTerminal() ? std::nullopt : std::optional(proposal->delay)};
}

void resetReplyForRetry(QCNetworkReplyPrivate *d, bool setIdleState)
{
    if (!d) {
        return;
    }

    const auto holder = d->transferState;
    if (holder->lifecycle.isTerminal()) {
        return;
    }
    // 重试才清除原生事实；回放使用独立入口，不重新开始 native attempt。
    holder->trace.stop();
    if (setIdleState) {
        holder->receiveIdle.reset();
        holder->lifecycle.resetForRetry();
        d->executionStarted = false;
    } else {
        holder->lifecycle.resetReplayObservations();
    }
    holder->lifecycle.clearNativeDiagnostic();
    holder->nativeRetryAfter.reset();
    holder->response.resetForAttempt();
}

void resetReplyForReplay(QCNetworkReplyPrivate *d)
{
    if (!d || d->transferState->lifecycle.isTerminal()) {
        return;
    }
    const auto holder = d->transferState;
    holder->trace.stop();
    holder->lifecycle.resetReplayObservations();
    holder->response.resetForAttempt();
}

void scheduleAsyncReplyRetry(QPointer<QCNetworkReply> safeReply,
                             QCNetworkReplyPrivate *d,
                             std::chrono::milliseconds delay)
{
    if (!safeReply || !d) {
        return;
    }

    // Qt 的 chrono 重载转换为纳秒；按 int 毫秒分段，避免极大合法退避溢出后立即重试。
    const auto chunk = std::min(delay, std::chrono::milliseconds(std::numeric_limits<int>::max()));
    QTimer::singleShot(static_cast<int>(chunk.count()),
                       Qt::PreciseTimer,
                       safeReply.data(),
                       [safeReply, d, remaining = delay - chunk]() {
                           if (!safeReply) {
                               return;
                           }

                           if (d->transferState->lifecycle.isTerminal()) {
                               return;
                           }
                           if (remaining.count() > 0) {
                               scheduleAsyncReplyRetry(safeReply, d, remaining);
                               return;
                           }

                           resetReplyForRetry(d, true);
                           safeReply->execute();
                       });
}

} // namespace QCurl::Internal
