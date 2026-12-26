#include "QCNetworkAccessManager.h"

#include "QCNetworkAccessManager_p.h"
#include "QCNetworkMiddleware.h"
#include "QCNetworkReply.h"
#include "QCNetworkReply_p.h"
#include "QCNetworkRequest.h"
#include "private/QCNetworkReplyCache_p.h"
#include "private/QCNetworkReplyProperties_p.h"
#include "private/QCNetworkRequestScheduler_p.h"
#include "private/QCThreading_p.h"

#include <QPointer>
#include <QScopeGuard>
#include <QVariant>

namespace QCurl {

namespace {

constexpr const char kMiddlewareResponseInvokedProperty[] = "_qcurl_middleware_response_invoked";

void queueReplyFailure(QCNetworkReply *reply, NetworkError error, const QString &message)
{
    QMetaObject::invokeMethod(
        reply,
        [reply, error, message]() { reply->abortWithError(error, message); },
        Qt::QueuedConnection);
}

void runReplyCreatedMiddlewares(QCNetworkReply *reply,
                                QCNetworkAccessManager *manager,
                                const QCNetworkAccessManagerPrivate::MiddlewareSnapshot &middlewares,
                                QObject *context)
{
    const QPointer<QCNetworkReply> safeReply(reply);
    const QPointer<QCNetworkAccessManager> safeManager(manager);
    const QPointer<QObject> safeContext(context);
    for (const auto &entry : middlewares) {
        if (!safeReply || !safeManager || !safeContext) {
            return;
        }
        if (auto *middleware = entry->middleware) {
            middleware->onReplyCreated(reply);
        }
    }
}

void runResponseMiddlewaresOnce(QCNetworkReply *reply,
                                QCNetworkAccessManager *manager,
                                const QCNetworkAccessManagerPrivate::MiddlewareSnapshot &middlewares,
                                QObject *context)
{
    if (!reply || !manager || middlewares.isEmpty()) {
        return;
    }
    if (reply->property(Internal::replyproperties::kDestroying).toBool()) {
        return;
    }

    if (reply->property(kMiddlewareResponseInvokedProperty).toBool()) {
        return;
    }
    const QPointer<QCNetworkReply> safeReply(reply);
    const QPointer<QCNetworkAccessManager> safeManager(manager);
    const QPointer<QObject> safeContext(context);
    // 属性变化会同步派发事件；先建立观察，再标记本次通知已发出。
    reply->setProperty(kMiddlewareResponseInvokedProperty, true);
    for (const auto &entry : middlewares) {
        if (!safeReply || !safeManager || !safeContext) {
            return;
        }
        if (auto *middleware = entry->middleware) {
            middleware->onResponseReceived(reply);
        }
    }
}

void wireResponseMiddlewares(QCNetworkAccessManager *manager,
                             QCNetworkReply *reply,
                             const QCNetworkAccessManagerPrivate::MiddlewareSnapshot &middlewares,
                             QObject *context)
{
    if (!manager || !reply || middlewares.isEmpty()) {
        return;
    }

    QPointer<QCNetworkReply> safeReply(reply);
    QPointer<QCNetworkAccessManager> safeManager(manager);
    const QPointer<QObject> safeContext(context);
    QObject::connect(reply,
                     &QCNetworkReply::finished,
                     manager,
                     [safeReply, safeManager, safeContext, middlewares]() {
                         if (!safeManager || !safeReply || !safeContext) {
                             return;
                         }
                         runResponseMiddlewaresOnce(safeReply.data(),
                                                    safeManager.data(),
                                                    middlewares,
                                                    safeContext.data());
                     });

    // 创建期已提交的终态仍由最外层创建入口延迟发布，不能在接线时提前通知中间件。
}

} // namespace

std::optional<QCNetworkRequest> QCNetworkAccessManagerPrivate::prepareManagedRequest(
    const QCNetworkRequest &request, const MiddlewareSnapshot &middlewares, QObject *context) const
{
    const QPointer<const QCNetworkAccessManager> safeManager(q_func());
    const QPointer<QObject> safeContext(context);
    QCNetworkRequest modifiedRequest = request;
    for (const auto &entry : middlewares) {
        if (!safeManager || !safeContext) {
            return std::nullopt;
        }
        if (auto *middleware = entry->middleware) {
            middleware->onRequestPreSend(modifiedRequest);
        }
    }
    if (!safeManager || !safeContext) {
        return std::nullopt;
    }
    return modifiedRequest;
}

QCNetworkAccessManager::QCNetworkAccessManager(QObject *parent)
    : QObject(parent)
    , d_ptr(new QCNetworkAccessManagerPrivate(this))
{
    Q_D(QCNetworkAccessManager);
    d->scheduler = new QCNetworkRequestScheduler(this);
    d->connectSchedulerSignals();
}

QCNetworkAccessManager::~QCNetworkAccessManager()
{
    Q_D(QCNetworkAccessManager);
    *d->cookieCommandsEnabled = false;
    QObject::disconnect(d->scheduler, nullptr, this, nullptr);
    clearMiddlewares();
}

QCNetworkReply *QCNetworkAccessManagerPrivate::createReply(
    const QCNetworkRequest &request,
    HttpMethod method,
    const Internal::RequestBody &requestBodySource,
    QObject *parent)
{
    auto *reply = new QCNetworkReply(QCNetworkReply::FactoryKey{},
                                     request,
                                     method,
                                     requestBodySource,
                                     parent);
    if (QThread::currentThread() == q_func()->thread()) {
        applyReplyDefaults(reply);
    }
    return reply;
}

QCNetworkReply *QCNetworkAccessManagerPrivate::createManagedReply(
    const QCNetworkRequest &request,
    HttpMethod method,
    const Internal::RequestBody &requestBodySource,
    const MiddlewareSnapshot &middlewares)
{
    const QPointer<const QCNetworkAccessManager> safeManager(q_func());
    const QPointer<QCNetworkReply> safeReply = createPreparedManagedReply(request,
                                                                          method,
                                                                          requestBodySource,
                                                                          middlewares,
                                                                          q_func());
    const auto finishCreation                = qScopeGuard([safeReply]() {
        if (safeReply) {
            safeReply->d_func()->finishManagedReplyCreation();
        }
    });
    if (!safeManager || !safeReply) {
        return nullptr;
    }
    startPreparedReply(safeReply, request);
    return safeManager ? safeReply.data() : nullptr;
}

QCNetworkReply *QCNetworkAccessManagerPrivate::createPreparedManagedReply(
    const QCNetworkRequest &request,
    HttpMethod method,
    const Internal::RequestBody &requestBodySource,
    const MiddlewareSnapshot &middlewares,
    QObject *context)
{
    const QPointer<const QCNetworkAccessManager> safeManager(q_func());
    const QPointer<QObject> safeContext(context);
    auto *reply = createCacheAwareReply(request, method, requestBodySource);
    if (!safeManager || !reply) {
        return nullptr;
    }
    const QPointer<QCNetworkReply> safeReply(reply);
    if (safeContext) {
        prepareManagedReply(reply, middlewares, context);
    }
    if (!safeManager || !safeContext) {
        if (safeReply) {
            safeReply->d_func()->finishManagedReplyCreation();
            safeReply->deleteLater();
        }
        return nullptr;
    }
    return safeReply.data();
}

QCNetworkReply *QCNetworkAccessManagerPrivate::createCacheAwareReply(
    const QCNetworkRequest &request,
    HttpMethod method,
    const Internal::RequestBody &requestBodySource)
{
    const QPointer<const QCNetworkAccessManager> observer(q_func());
    const auto requestSnapshot    = request;
    const auto sourceSnapshot     = requestBodySource;
    const bool managerUsesCookies = shareHandleConfig.shareCookies() || !cookieFilePath.isEmpty();
    auto prepared                 = Internal::QCReplyCache::prepareRequest(requestSnapshot,
                                                                           method,
                                                                           managerUsesCookies,
                                                                           cache.data());
    if (!observer) {
        return nullptr;
    }
    auto *reply = createReply(prepared.request, method, sourceSnapshot, q_func());
    if (reply) {
        // 统一保护 manager 与下载 Job 的直接创建路径，直到创建和启动钩子全部退出。
        reply->d_func()->managedReplyCreationInProgress = true;
        // 在将 reply 交给任何中间件之前，固定本次请求的首次启动方式。
        reply->d_func()->awaitingScheduler = schedulerEnabled;
        reply->d_func()->cache             = std::move(prepared.cache);
    }
    return reply;
}

QCNetworkReply *QCNetworkAccessManagerPrivate::createNoEventLoopErrorReply(
    const QCNetworkRequest &request,
    HttpMethod method,
    const Internal::RequestBody &requestBodySource,
    QObject *parent,
    const char *apiName)
{
    auto *reply = createReply(request, method, requestBodySource, parent);
    if (!reply) {
        return nullptr;
    }

    reply->abortWithError(
        NetworkError::InvalidRequest,
        QStringLiteral(
            "%1: the owner thread has no Qt event loop; asynchronous requests cannot run")
            .arg(QString::fromUtf8(apiName)));
    return reply;
}

QCNetworkReply *QCNetworkAccessManagerPrivate::createInvalidRequestReply(
    const QCNetworkRequest &request, HttpMethod method, const QString &message)
{
    const bool ownerThread = QThread::currentThread() == q_func()->thread();
    auto *reply            = createReply(request,
                                         method,
                                         Internal::makeEmptyRequestBody(),
                                         ownerThread ? q_func() : nullptr);
    if (!reply) {
        return nullptr;
    }

    if (ownerThread && Internal::hasEventDispatcher(q_func()->thread())) {
        queueReplyFailure(reply, NetworkError::InvalidRequest, message);
    } else {
        reply->abortWithError(NetworkError::InvalidRequest, message);
    }
    return reply;
}

void QCNetworkAccessManagerPrivate::applyReplyDefaults(QCNetworkReply *reply) const
{
    if (!reply) {
        return;
    }

    auto *replyPrivate              = reply->d_func();
    replyPrivate->logger            = logger;
    replyPrivate->debugTraceEnabled = debugTraceEnabled;

    replyPrivate->transferState->configuration.inheritCookieFile(cookieModeFlag, cookieFilePath);
}

void QCNetworkAccessManagerPrivate::prepareManagedReply(QCNetworkReply *reply,
                                                        const MiddlewareSnapshot &middlewares,
                                                        QObject *context) const
{
    Q_Q(const QCNetworkAccessManager);
    const QPointer<QCNetworkAccessManager> safeManager(const_cast<QCNetworkAccessManager *>(q));
    const QPointer<QCNetworkReply> safeReply(reply);
    const QPointer<QObject> safeContext(context);
    wireResponseMiddlewares(safeManager.data(), reply, middlewares, context);
    if (safeManager && safeReply && safeContext) {
        runReplyCreatedMiddlewares(reply, safeManager.data(), middlewares, context);
    }
}

void QCNetworkAccessManagerPrivate::startPreparedReply(QCNetworkReply *reply,
                                                       const QCNetworkRequest &request) const
{
    const QPointer<QCNetworkReply> safeReply(reply);
    if (!reply || reply->isFinished() || reply->d_func()->executionStarted) {
        return;
    }

    const QPointer<const QCNetworkAccessManager> safeManager(q_func());
    if (reply->d_func()->awaitingScheduler) {
        // lane/priority 会在 scheduler 入队时快照，后续信号与 lane 级取消都以该快照为准。
        if (!request.lane().isValid()) {
            queueReplyFailure(reply,
                              NetworkError::InvalidRequest,
                              QStringLiteral("QCNetworkAccessManager: scheduler lane is invalid"));
            return;
        }
        if (!scheduler->policy().isLaneRegistered(request.lane())) {
            queueReplyFailure(reply,
                              NetworkError::InvalidRequest,
                              QStringLiteral(
                                  "QCNetworkAccessManager: scheduler lane is not registered: %1")
                                  .arg(request.lane().name()));
            return;
        }

        const SchedulerCommandResult result = scheduler->scheduleReply(reply,
                                                                       request.lane(),
                                                                       request.priority());
        if (!safeManager || !safeReply) {
            return;
        }
        if (result != SchedulerCommandResult::Applied) {
            queueReplyFailure(reply,
                              NetworkError::InvalidRequest,
                              QStringLiteral(
                                  "QCNetworkAccessManager: scheduler rejected request command (%1)")
                                  .arg(static_cast<int>(result)));
        }
        return;
    }

    auto &pending = reply->d_func()->pendingStart;
    pending       = QSharedPointer<bool>::create(true);
    QMetaObject::invokeMethod(
        reply,
        [reply, pending] {
            if (*pending) {
                reply->d_func()->pendingStart.clear();
                reply->execute();
            }
        },
        Qt::QueuedConnection);
}

} // namespace QCurl
