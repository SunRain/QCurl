/**
 * @file
 * @brief 实现 QCNetworkReply 的取消、中止与传输暂停控制。
 */

#include "QCCurlMultiManager.h"
#include "QCNetworkError.h"
#include "QCNetworkReply.h"
#include "QCNetworkReply_p.h"
#include "private/QCNetworkReplyExecution_p.h"
#include "private/QCNetworkReplyFlowControlExecution_p.h"
#include "private/QCNetworkReplyProperties_p.h"

#include <QMetaObject>
#include <QPointer>
#include <QThread>

namespace QCurl {

void QCNetworkReply::cancel()
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(this, [this]() { cancel(); }, Qt::QueuedConnection);
        return;
    }

    Q_D(QCNetworkReply);
    d->cancel();
}

void Internal::QCNetworkReplyExecution::cancelForTokenDestruction(QCNetworkReply *reply,
                                                                  QObject *token)
{
    reply->d_func()->cancel(token);
}

void QCNetworkReplyPrivate::cancel(QObject *notificationBarrier)
{
    Q_Q(QCNetworkReply);
    const QPointer<QCNetworkReply> observer(q);

    // 如果已经取消或已完成，不需要再操作
    if (transferState->lifecycle.isTerminal()) {
        return;
    }

    transferState->response.observeNativeFollow(transferState->activeEasyHandle);
    if (transferToken != 0) {
        // 回调内取消由 manager 延迟 detach；token 保留到 completion 完成所有权回收。
        transferRemovalRequested = true;
        QCCurlMultiManager::instance()->removeTransfer(transferToken);
        if (!observer) {
            return;
        }
    }
    // 取消属于可观测错误语义：外部应能稳定区分“用户取消”与“空 body / 尚无数据”等情况
    setError(NetworkError::OperationCancelled, QCurl::errorString(NetworkError::OperationCancelled));

    if (q->property(Internal::replyproperties::kDestroying).toBool()) {
        transferState->lifecycle.cancelSilently();
        return;
    }

    // Idle（重试延迟）也可取消；析构入口只延迟通知，不延迟终态提交。
    Q_UNUSED(setState(ReplyState::Cancelled, notificationBarrier));
}

void QCNetworkReply::abortWithError(NetworkError error)
{
    abortWithError(error, QString());
}

void QCNetworkReply::abortWithError(NetworkError error, const QString &message)
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this,
            [this, error, message]() { abortWithError(error, message); },
            Qt::QueuedConnection);
        return;
    }

    Q_D(QCNetworkReply);
    const QPointer<QCNetworkReply> observer(this);

    if (d->transferState->lifecycle.isTerminal()) {
        return;
    }

    d->transferState->response.observeNativeFollow(d->transferState->activeEasyHandle);
    if (d->transferToken != 0) {
        d->transferRemovalRequested = true;
        QCCurlMultiManager::instance()->removeTransfer(d->transferToken);
        if (!observer) {
            return;
        }
    }

    const QString resolvedMessage = message.isEmpty() ? QCurl::errorString(error) : message;
    d->setError(error, resolvedMessage);
    Q_UNUSED(d->setState(ReplyState::Error));
}

void QCNetworkReply::pauseTransport(PauseMode mode)
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this, [this, mode]() { pauseTransport(mode); }, Qt::QueuedConnection);
        return;
    }

    Q_D(QCNetworkReply);
    Internal::pauseReplyTransport(this, d, mode);
}

void QCNetworkReply::resumeTransport()
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(this, [this]() { resumeTransport(); }, Qt::QueuedConnection);
        return;
    }

    Q_D(QCNetworkReply);
    Internal::resumeReplyTransport(this, d);
}

} // namespace QCurl
