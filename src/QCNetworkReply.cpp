#include "QCNetworkReply.h"

#include "QCCurlMultiManager.h"
#include "QCNetworkConnectionPoolManager_p.h"
#include "QCNetworkReply_p.h"
#include "private/QCNetworkReplyExecution_p.h"
#include "private/QCNetworkReplyProperties_p.h"
#include "private/QCNetworkReplyRuntime_p.h"
#include "private/QCRequestPipeline_p.h"

#include <QDebug>
#include <QThread>
#include <QVariant>

namespace QCurl {

// ==================
// QCNetworkReplyPrivate 实现
// ==================

QCNetworkReplyPrivate::QCNetworkReplyPrivate(QCNetworkReply *q,
                                             const QCNetworkRequest &req,
                                             HttpMethod method,
                                             const Internal::RequestBody &requestBodySource)
    : request(req)
    , httpMethod(method)
    , transferState(QSharedPointer<QCNetworkReplyTransferState>::create(
          Internal::compileRequest(Internal::normalizeRequest(req, method, requestBodySource))))
    , logger(transferState->logger)
    , debugTraceEnabled(transferState->debugTraceEnabled)
    , q_ptr(q)
{}

QCNetworkReplyPrivate::~QCNetworkReplyPrivate()
{
    transferState->receiveIdle.stop();
    transferState->trace.stop();
    if (transferToken != 0 && !transferRemovalRequested && q_ptr) {
        if (QThread::currentThread() == q_ptr->thread()) {
            transferRemovalRequested = true;
            QCCurlMultiManager::instance()->removeTransfer(transferToken);
        } else {
            qWarning() << "QCNetworkReplyPrivate: reply was destroyed outside its owning thread; "
                          "it cannot be safely removed from the multi engine "
                          "(use deleteLater() or destroy it in the reply thread)";
        }
    }
    finishPoolRequest();
}

void QCNetworkReplyPrivate::finishPoolRequest()
{
    if (poolRequestActive) {
        poolRequestActive = false;
        Internal::QCNetworkConnectionPoolManagerInternal::recordRequestCompleted(
            transferState->responseConnectionReused.value_or(false));
    }
}

CURL *QCNetworkReplyPrivate::activeCurlHandle() const noexcept
{
    Q_ASSERT(q_ptr && QThread::currentThread() == q_ptr->thread());
    return transferToken != 0 ? transferState->activeEasyHandle : curlManager.handle();
}

// ==================
// QCNetworkReply 公共接口实现
// ==================

QCNetworkLoggerHandle QCNetworkReply::loggerSnapshot() const
{
    Q_D(const QCNetworkReply);
    return d->logger;
}

QCNetworkReply::QCNetworkReply(FactoryKey,
                               const QCNetworkRequest &request,
                               HttpMethod method,
                               const Internal::RequestBody &requestBodySource,
                               QObject *parent)
    : QObject(parent)
    , d_ptr(new QCNetworkReplyPrivate(this, request, method, requestBodySource))
{
    Q_D(QCNetworkReply);

#ifdef QCURL_ENABLE_TEST_HOOKS
    setProperty(Internal::kTestCurlPlanDigestProperty,
                Internal::buildCurlPlanDigestForTest(d->transferState->configuration.plan()));
#endif

    // 配置 curl 选项
    if (!d->configureCurlOptions()) {
        if (d->transferState->lifecycle.error() == NetworkError::NoError) {
            d->setError(NetworkError::InvalidRequest,
                        QStringLiteral("Failed to configure curl options"));
        }
        // 工厂先返回对象；启动队列统一投递配置失败，调用方可以随后连接终态信号。
    }
    Internal::QCNetworkReplyExecution::initializeReceiveIdle(this);
}

#ifdef QCURL_ENABLE_TEST_HOOKS
QCNetworkReply::QCNetworkReply(TestOnlyKey,
                               const QCNetworkRequest &request,
                               HttpMethod method,
                               const Internal::RequestBody &requestBodySource,
                               QObject *parent)
    : QObject(parent)
    , d_ptr(new QCNetworkReplyPrivate(this, request, method, requestBodySource))
{
    Q_D(QCNetworkReply);

    setProperty(Internal::kTestCurlPlanDigestProperty,
                Internal::buildCurlPlanDigestForTest(d->transferState->configuration.plan()));

    // 配置 curl 选项
    if (!d->configureCurlOptions()) {
        if (d->transferState->lifecycle.error() == NetworkError::NoError) {
            d->setError(NetworkError::InvalidRequest,
                        QStringLiteral("Failed to configure curl options"));
        }
        Q_UNUSED(d->setState(ReplyState::Error));
    }
    Internal::QCNetworkReplyExecution::initializeReceiveIdle(this);
}

QCNetworkReply::QCNetworkReply(TestOnlyKey,
                               const QCNetworkRequest &request,
                               HttpMethod method,
                               const QByteArray &requestBody,
                               QObject *parent)
    : QCNetworkReply(TestOnlyKey{},
                     request,
                     method,
                     requestBody.isEmpty() ? Internal::makeEmptyRequestBody()
                                           : Internal::makeInlineRequestBody(requestBody),
                     parent)
{}
#endif

bool QCNetworkReply::event(QEvent *event)
{
    return QObject::event(event);
}

bool QCNetworkReply::isReceiveIdleTimeout() const noexcept
{
    Q_D(const QCNetworkReply);
    Q_ASSERT(QThread::currentThread() == thread());
    return d->transferState->lifecycle.isReceiveIdleTimeout();
}

QCNetworkReply::~QCNetworkReply()
{
    // 错误线程析构属于调用方违约，不能继续读 owner 状态或排队捕获正在销毁的 this。
    if (QThread::currentThread() != thread()) {
        qWarning() << "QCNetworkReply: must be destroyed in its owning thread; use deleteLater().";
        return;
    }
    Q_D(QCNetworkReply);

    // logger 等成员析构可推进嵌套循环；此时 QPointer 尚未失效，先撤销业务通知。
    if (d->pendingStart) {
        *d->pendingStart = false;
    }
    if (d->pendingTerminalNotification) {
        *d->pendingTerminalNotification = false;
    }

    // 如果正在运行，先取消
    if (d->transferState->lifecycle.state() == ReplyState::Running
        || d->transferState->lifecycle.state() == ReplyState::Paused) {
        setProperty(Internal::replyproperties::kDestroying, true);
        cancel();
    }
}

} // namespace QCurl
