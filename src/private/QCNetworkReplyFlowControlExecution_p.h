/**
 * @file
 * @brief 声明流控的 owner-thread、信号与 multi 唤醒适配。
 */

#ifndef QCNETWORKREPLYFLOWCONTROLEXECUTION_P_H
#define QCNETWORKREPLYFLOWCONTROLEXECUTION_P_H

#include "QCNetworkReply.h"
#include "private/QCNetworkReplyFlowControl_p.h"
#include "private/QCNetworkReplySignal_p.h"

#include <curl/curl.h>

namespace QCurl {
class QCNetworkReplyPrivate;
struct QCNetworkReplyTransferState;

namespace Internal {
/// Called by the transfer record's PREREQ callback before the first request body byte.
[[nodiscard]] bool applyReplyPauseBeforeRequest(QCNetworkReplyTransferState *state, CURL *handle);
[[nodiscard]] SignalEmissionResult maybeResumeReplyRecvFromBackpressure(QCNetworkReplyPrivate *reply);
[[nodiscard]] SignalEmissionResult resumeReplySendFromRequestBodySourceIfNeeded(
    QCNetworkReplyPrivate *reply);
void scheduleReplyBackpressureResumeAfterRead(QCNetworkReply *reply,
                                              QCNetworkReplyPrivate *privateReply);
/// 同步清除内部流控原因，通知可独立延迟，不保留原生 handle。
[[nodiscard]] ReplyFlowChange clearReplyFlowControlOnTerminalState(QCNetworkReplyPrivate *reply);
[[nodiscard]] SignalEmissionResult publishReplyTerminalFlowChange(QCNetworkReplyPrivate *reply,
                                                                  const ReplyFlowChange &change);
/// 重试清理内部暂停状态并发布解除信号；每次重入后复查销毁和终态。
[[nodiscard]] SignalEmissionResult resetReplyFlowControlForRetry(QCNetworkReplyPrivate *reply);
void pauseReplyTransport(QCNetworkReply *reply, QCNetworkReplyPrivate *privateReply, PauseMode mode);
void resumeReplyTransport(QCNetworkReply *reply, QCNetworkReplyPrivate *privateReply);
} // namespace Internal
} // namespace QCurl

#endif // QCNETWORKREPLYFLOWCONTROLEXECUTION_P_H
