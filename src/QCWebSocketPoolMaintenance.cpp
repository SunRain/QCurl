#include "QCWebSocketPool.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

#include "QCWebSocket.h"
#include "QCWebSocketReconnectPolicy.h"
#include "private/QCWebSocketPoolPrivate_p.h"

#include <QPointer>
#include <QRandomGenerator>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <chrono>

namespace QCurl {

namespace {

constexpr std::chrono::seconds kConnectionTimeout{5};

QByteArray keepAliveNonce()
{
    return QByteArray::number(QRandomGenerator::global()->generate64(), 16).rightJustified(16, '0');
}

struct KeepAliveTask
{
    QUrl url;
    QPointer<QCWebSocket> socket;
    quint64 idleGeneration;
    QByteArray nonce;
    QDeadlineTimer deadline;
};

struct KeepAliveTasks
{
    QList<KeepAliveTask> pings;
    QList<KeepAliveTask> expired;
};

// 返回的记录只可在下一次外部调用前使用；ping/close/信号返回后必须重新查找。
[[nodiscard]] QCWebSocketPoolPrivate::PooledConnection *currentKeepAliveConnection(
    QCWebSocketPoolPrivate *d, const KeepAliveTask &task)
{
    const auto pool = d->pools.find(task.url);
    if (!task.socket || pool == d->pools.end()
        || task.socket->state() != QCWebSocket::State::Connected) {
        return nullptr;
    }
    for (auto &conn : *pool) {
        if (conn.socket == task.socket && conn.identity == task.socket.data() && !conn.inUse
            && conn.idleGeneration == task.idleGeneration && conn.keepAliveNonce == task.nonce
            && conn.keepAliveDeadline == task.deadline) {
            return &conn;
        }
    }
    return nullptr;
}

// 收集阶段只复制身份与空闲状态，不登记尚未发送的 Ping。
[[nodiscard]] KeepAliveTasks collectKeepAliveTasks(const QCWebSocketPoolPrivate *d)
{
    KeepAliveTasks tasks;
    for (auto pool = d->pools.cbegin(); pool != d->pools.cend(); ++pool) {
        for (const auto &conn : pool.value()) {
            if (!conn.socket || conn.inUse
                || conn.socket->state() != QCWebSocket::State::Connected) {
                continue;
            }
            const KeepAliveTask task{pool.key(),
                                     conn.socket,
                                     conn.idleGeneration,
                                     conn.keepAliveNonce,
                                     conn.keepAliveDeadline};
            if (conn.keepAliveNonce.isEmpty()) {
                tasks.pings.append(task);
            } else if (conn.keepAliveDeadline.hasExpired()) {
                tasks.expired.append(task);
            }
        }
    }
    return tasks;
}

void sendKeepAlivePing(QCWebSocketPool *owner, QCWebSocketPoolPrivate *d, KeepAliveTask task)
{
    const QPointer<QCWebSocketPool> safePool(owner);
    const auto interval = d->config.keepAliveInterval();
    {
        auto *conn = currentKeepAliveConnection(d, task);
        if (!conn) {
            return;
        }
        task.nonce    = keepAliveNonce();
        task.deadline = QDeadlineTimer(std::chrono::seconds(interval), Qt::PreciseTimer);
        // 同步 Pong/错误回调必须看见完整等待状态。
        conn->keepAliveNonce    = task.nonce;
        conn->keepAliveDeadline = task.deadline;
    }
    const bool accepted = task.socket->ping(task.nonce).isAccepted();
    if (!safePool) {
        return;
    }
    if (auto *conn = currentKeepAliveConnection(d, task)) {
        if (accepted) {
            // 已接受（包括排队）的 Ping 从接受时开始等待，不继承收集任务的时间。
            conn->keepAliveDeadline = QDeadlineTimer(std::chrono::seconds(interval),
                                                     Qt::PreciseTimer);
        } else {
            conn->resetKeepAlive();
        }
    }
}

[[nodiscard]] bool idleTimeExpired(const QCWebSocketPoolPrivate::PooledConnection &connection,
                                   int maxIdleSeconds)
{
    // 保留整秒超过上限才淘汰的边界，但不再依赖可跳变的墙钟。
    if (!connection.lastUsedTimer.isValid()) {
        return false;
    }
    const auto elapsedSeconds = std::chrono::duration_cast<std::chrono::seconds>(
                                    connection.lastUsedTimer.durationElapsed())
                                    .count();
    return elapsedSeconds > maxIdleSeconds;
}

} // namespace
QCWebSocket *QCWebSocketPool::createNewConnection(const QUrl &url)
{
    if (d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return nullptr;
    }
    QCWebSocketOptions options;
    if (d_ptr->config.autoReconnect()) {
        options.setReconnectPolicy(QCWebSocketReconnectPolicy::standardReconnect());
    }
    options.setSslConfig(d_ptr->config.sslConfig());

    auto *socket = new QCWebSocket(url, options, this);
    connect(socket, &QCWebSocket::connected, this, &QCWebSocketPool::onSocketConnected);
    connect(socket, &QCWebSocket::disconnected, this, &QCWebSocketPool::onSocketDisconnected);
    connect(socket, &QCWebSocket::errorOccurred, this, &QCWebSocketPool::onSocketError);
    connect(socket, &QCWebSocket::pongReceived, this, &QCWebSocketPool::onSocketPong);
    connect(socket, &QObject::destroyed, this, &QCWebSocketPool::onSocketDestroyed);
    const QPointer<QCWebSocket> safeSocket(socket);
    QTimer::singleShot(kConnectionTimeout, this, [this, safeSocket]() {
        if (safeSocket) {
            failPendingAcquire(safeSocket.data(),
                               QCWebSocketAcquireResult::Status::ConnectionFailed,
                               QStringLiteral("WebSocket connection timed out"));
        }
    });
    return socket;
}

void QCWebSocketPool::cleanupIdleConnections()
{
    if (d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return;
    }
    struct Candidate
    {
        QUrl url;
        QPointer<QCWebSocket> socket;
        quint64 idleGeneration;
    };
    const auto idle = [](const auto &conn) {
        return conn.socket && !conn.inUse && conn.socket->state() == QCWebSocket::State::Connected;
    };
    QList<Candidate> expired;
    for (auto it = d_ptr->pools.cbegin(); it != d_ptr->pools.cend(); ++it) {
        for (const auto &conn : it.value()) {
            if (idle(conn) && idleTimeExpired(conn, d_ptr->config.maxIdleTime())) {
                expired.append({it.key(), conn.socket, conn.idleGeneration});
            }
        }
    }
    const QPointer<QCWebSocketPool> safePool(this);
    for (const auto &candidate : expired) {
        const auto url            = candidate.url;
        const auto socket         = candidate.socket;
        const auto idleGeneration = candidate.idleGeneration;
        const bool canRemove      = [&]() {
            const auto pool = d_ptr->pools.constFind(url);
            if (!socket || pool == d_ptr->pools.cend()) {
                return false;
            }
            const auto &connections = pool.value();
            if (std::count_if(connections.cbegin(), connections.cend(), idle)
                <= d_ptr->config.minIdleConnections()) {
                return false;
            }
            return std::any_of(connections.cbegin(), connections.cend(), [&](const auto &conn) {
                return conn.socket == socket && idle(conn) && conn.idleGeneration == idleGeneration
                       && idleTimeExpired(conn, d_ptr->config.maxIdleTime());
            });
        }();
        if (!canRemove) {
            continue;
        }
        removeConnection(socket.data());
        static_cast<void>(socket->close());
        if (socket) {
            socket->deleteLater();
        }
        if (!safePool) {
            return;
        }
        Q_EMIT connectionClosed(url);
        if (!safePool) {
            return;
        }
    }
}

void QCWebSocketPool::sendKeepAlive()
{
    if (d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return;
    }
    const QPointer<QCWebSocketPool> safePool(this);
    // ping() 和 close() 都可同步发射信号并移除记录；离开容器遍历后只按弱引用和值逐项处理。
    const auto tasks = collectKeepAliveTasks(d_ptr.data());
    for (const auto &task : tasks.pings) {
        sendKeepAlivePing(this, d_ptr.data(), task);
        if (!safePool) {
            return;
        }
    }
    for (const auto &task : tasks.expired) {
        if (!currentKeepAliveConnection(d_ptr.data(), task) || !task.deadline.hasExpired()) {
            continue;
        }
        const auto socket = task.socket;
        removeConnection(socket.data());
        static_cast<void>(socket->close());
        if (socket) {
            socket->deleteLater();
        }
        if (!safePool) {
            return;
        }
        Q_EMIT connectionClosed(task.url);
        if (!safePool) {
            return;
        }
    }
}

bool QCWebSocketPool::canCreateConnection(const QUrl &url) const
{
    if (d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return false;
    }
    return d_ptr->pools.value(url).size() < d_ptr->config.maxPoolSize()
           && totalConnectionCount() < d_ptr->config.maxTotalConnections();
}

void QCWebSocketPool::onCleanupTimer()
{
    if (d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return;
    }
    cleanupIdleConnections();
}

void QCWebSocketPool::onKeepAliveTimer()
{
    if (d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return;
    }
    sendKeepAlive();
}

void QCWebSocketPool::onSocketPong(const QByteArray &payload)
{
    if (d_ptr->lifecycleState == QCWebSocketPoolPrivate::LifecycleState::Destroying) {
        return;
    }
    auto *socket     = qobject_cast<QCWebSocket *>(sender());
    const auto urlIt = socket ? d_ptr->socketToUrl.constFind(socket) : d_ptr->socketToUrl.cend();
    if (urlIt == d_ptr->socketToUrl.cend()) {
        return;
    }
    auto &pool = d_ptr->pools[*urlIt];
    for (auto &conn : pool) {
        if (conn.socket.data() == socket && !conn.inUse && !conn.keepAliveNonce.isEmpty()
            && conn.keepAliveNonce == payload) {
            conn.resetKeepAlive();
            return;
        }
    }
}

} // namespace QCurl

#endif // QCURL_WEBSOCKET_SUPPORT
