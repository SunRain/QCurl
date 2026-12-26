#include "QCWebSocketPool.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

#include "QCWebSocket.h"
#include "private/QCWebSocketPoolPrivate_p.h"

#include <QDebug>
#include <QMetaObject>
#include <QPointer>
#include <QPromise>
#include <QThread>
#include <QTimer>

namespace QCurl {

namespace {

template<typename Result>
QFuture<Result> finishedFuture(const Result &result)
{
    QPromise<Result> promise;
    promise.start();
    promise.addResult(result);
    promise.finish();
    return promise.future();
}

} // namespace

QCWebSocketPool::QCWebSocketPool(const QCWebSocketPoolConfig &config, QObject *parent)
    : QObject(parent)
    , d_ptr(new QCWebSocketPoolPrivate)
{
    const auto validation = QCWebSocketPoolPrivate::validateConfig(config);
    d_ptr->config         = validation.valid ? config : QCWebSocketPoolConfig();
    d_ptr->cleanupTimer   = new QTimer(this);
    connect(d_ptr->cleanupTimer, &QTimer::timeout, this, &QCWebSocketPool::onCleanupTimer);
    d_ptr->cleanupTimer->start(60000);

    if (d_ptr->config.enableKeepAlive()) {
        d_ptr->keepAliveTimer = new QTimer(this);
        connect(d_ptr->keepAliveTimer, &QTimer::timeout, this, &QCWebSocketPool::onKeepAliveTimer);
        const auto interval = QCWebSocketPoolPrivate::keepAliveIntervalMilliseconds(
            d_ptr->config.keepAliveInterval());
        if (interval.has_value()) {
            d_ptr->keepAliveTimer->start(interval.value());
        }
    }
    if (!validation.valid) {
        qWarning().noquote() << QStringLiteral(
                                    "QCWebSocketPool: %1; using the complete default configuration")
                                    .arg(validation.error);
    }
}

QCWebSocketPool::QCWebSocketPool(QObject *parent)
    : QCWebSocketPool(QCWebSocketPoolConfig(), parent)
{}

QCWebSocketPool::~QCWebSocketPool()
{
    d_ptr->lifecycleState = QCWebSocketPoolPrivate::LifecycleState::Destroying;
    auto operations       = std::move(d_ptr->preWarmOperations);
    for (const auto &operation : operations) {
        operation->finished = true;
    }
    d_ptr->clearConnections(this, QUrl(), QCWebSocketAcquireResult::Status::PoolDestroyed);
    for (const auto &operation : operations) {
        auto promise = std::move(operation->promise);
        promise->addResult(
            QCWebSocketPreWarmResult::failure(QCWebSocketPreWarmResult::Status::PoolDestroyed,
                                              operation->requested,
                                              operation->warmed,
                                              QStringLiteral("pool destroyed")));
        promise->finish();
    }
}

QFuture<QCWebSocketAcquireResult> QCWebSocketPool::acquire(const QUrl &url)
{
    // lifecycleState 仅由所属线程读写，跨线程拒绝不能先读取该状态。
    if (QThread::currentThread() != thread()) {
        return finishedFuture(QCWebSocketAcquireResult::failure(
            QCWebSocketAcquireResult::Status::WrongThread,
            QStringLiteral("QCWebSocketPool::acquire requires the owner thread")));
    }
    if (d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return finishedFuture(
            QCWebSocketAcquireResult::failure(QCWebSocketAcquireResult::Status::PoolDestroyed,
                                              QStringLiteral("pool is destroying")));
    }

    if (auto pool = d_ptr->pools.find(url); pool != d_ptr->pools.end()) {
        for (auto &conn : *pool) {
            if (!conn.socket || conn.inUse
                || conn.socket->state() != QCWebSocket::State::Connected) {
                continue;
            }
            const auto leaseId = d_ptr->issueLease(conn.identity);
            if (!leaseId.has_value()) {
                return finishedFuture(QCWebSocketAcquireResult::failure(
                    QCWebSocketAcquireResult::Status::ConnectionFailed,
                    QStringLiteral("WebSocket lease id space exhausted")));
            }
            conn.resetKeepAlive();
            ++conn.idleGeneration;
            conn.inUse   = true;
            conn.leaseId = leaseId.value();
            conn.lastUsedTimer.start();
            conn.reuseCount++;
            d_ptr->hitCounts[url]++;
            const auto future = finishedFuture(QCWebSocketAcquireResult::success(leaseId.value()));
            Q_EMIT connectionReused(url);
            return future;
        }
    }

    if (!canCreateConnection(url)) {
        const auto future = finishedFuture(
            QCWebSocketAcquireResult::failure(QCWebSocketAcquireResult::Status::PoolLimitReached,
                                              QStringLiteral("connection pool limit reached")));
        Q_EMIT poolLimitReached(url);
        return future;
    }

    return createPendingAcquire(url);
}

QFuture<QCWebSocketAcquireResult> QCWebSocketPool::createPendingAcquire(const QUrl &url)
{
    auto promise = std::make_shared<QPromise<QCWebSocketAcquireResult>>();
    promise->start();
    const auto future = promise->future();
    auto *socket      = createNewConnection(url);
    if (!socket) {
        promise->addResult(
            QCWebSocketAcquireResult::failure(QCWebSocketAcquireResult::Status::ConnectionFailed,
                                              QStringLiteral("unable to create WebSocket")));
        promise->finish();
        return future;
    }
    const auto leaseId = d_ptr->issueLease(socket);
    if (!leaseId.has_value()) {
        socket->deleteLater();
        promise->addResult(
            QCWebSocketAcquireResult::failure(QCWebSocketAcquireResult::Status::ConnectionFailed,
                                              QStringLiteral(
                                                  "WebSocket lease id space exhausted")));
        promise->finish();
        return future;
    }

    QCWebSocketPoolPrivate::PooledConnection conn;
    conn.socket   = socket;
    conn.identity = socket;
    conn.lastUsedTimer.start();
    conn.createdTimer   = conn.lastUsedTimer;
    conn.inUse          = true;
    conn.leaseId        = leaseId.value();
    conn.acquirePromise = promise;
    d_ptr->pools[url].append(conn);
    d_ptr->socketToUrl.insert(socket, url);
    d_ptr->missCounts[url]++;
    static_cast<void>(socket->open());
    return future;
}

bool QCWebSocketPool::contains(const QUrl &url) const
{
    if (QThread::currentThread() != thread()
        || d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return false;
    }
    const auto it = d_ptr->pools.constFind(url);
    if (it == d_ptr->pools.cend()) {
        return false;
    }
    for (const auto &conn : it.value()) {
        if (conn.socket) {
            return true;
        }
    }
    return false;
}

QFuture<QCWebSocketPreWarmResult> QCWebSocketPool::preWarm(const QUrl &url, int count)
{
    if (QThread::currentThread() != thread()) {
        return finishedFuture(QCWebSocketPreWarmResult::failure(
            QCWebSocketPreWarmResult::Status::WrongThread,
            count,
            0,
            QStringLiteral("QCWebSocketPool::preWarm requires the owner thread")));
    }
    if (d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return finishedFuture(
            QCWebSocketPreWarmResult::failure(QCWebSocketPreWarmResult::Status::PoolDestroyed,
                                              count,
                                              0,
                                              QStringLiteral("pool is destroying")));
    }
    const auto validation = QCWebSocketPoolPrivate::validatePreWarmCount(count);
    if (!validation.valid) {
        return finishedFuture(
            QCWebSocketPreWarmResult::failure(QCWebSocketPreWarmResult::Status::InvalidArgument,
                                              count,
                                              0,
                                              validation.error));
    }
    if (count == 0) {
        return finishedFuture(QCWebSocketPreWarmResult::success(count, 0));
    }
    return startPreWarm(url, count);
}

QFuture<QCWebSocketPreWarmResult> QCWebSocketPool::startPreWarm(const QUrl &url, int count)
{
    auto operation     = std::make_shared<QCWebSocketPoolPrivate::PreWarmOperation>();
    operation->promise = std::make_shared<QPromise<QCWebSocketPreWarmResult>>();
    operation->promise->start();
    operation->requested = count;
    d_ptr->preWarmOperations.append(operation);

    operation->pending = count;
    const auto future  = operation->promise->future();
    const QPointer<QCWebSocketPool> safePool(this);
    for (int i = 0; i < count; ++i) {
        auto acquired = acquire(url);
        if (!safePool) {
            return future;
        }
        acquired.then(this, [this, operation](QCWebSocketAcquireResult result) {
            /**
             * @brief 在当前信号回调结束后结算预热归还结果。
             *
             * connectionCreated() 允许同步重入清理连接池；延后一轮事件循环后，
             * release() 能够观察到最新索引并将失败转换为 ConnectionFailed。
             */
            QMetaObject::invokeMethod(
                this,
                [this, operation, result]() mutable {
                    if (result.isSuccess()) {
                        if (release(result.leaseId()) != LeaseResult::Success) {
                            result = QCWebSocketAcquireResult::failure(
                                QCWebSocketAcquireResult::Status::ConnectionFailed,
                                QStringLiteral(
                                    "preWarm failed to return the connection to the pool"));
                        }
                    }
                    d_ptr->completePreWarmAcquire(operation, result);
                },
                Qt::QueuedConnection);
        });
    }
    return future;
}

QCWebSocketPoolConfig QCWebSocketPool::config() const
{
    if (QThread::currentThread() != thread()
        || d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return {};
    }
    return d_ptr->config;
}

} // namespace QCurl

#endif // QCURL_WEBSOCKET_SUPPORT
