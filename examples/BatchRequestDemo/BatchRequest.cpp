#include "BatchRequest.h"

#include <QDebug>

#include <chrono>
#include <utility>

BatchRequest::BatchRequest(QObject *parent)
    : QObject(parent)
    , m_manager(new QCurl::QCNetworkAccessManager(this))
    , m_maxConcurrent(5)
    , m_maxRetries(3)
    , m_timeout(30)
    , m_paused(false)
    , m_requestCounter(0)
{}

BatchRequest::~BatchRequest()
{
    cancel();
}

void BatchRequest::setMaxConcurrent(int max)
{
    if (max > 0 && max <= 20) {
        m_maxConcurrent = max;
    }
}

void BatchRequest::setMaxRetries(int retries)
{
    if (retries >= 0 && retries <= 10) {
        m_maxRetries = retries;
    }
}

void BatchRequest::setTimeout(int seconds)
{
    if (seconds > 0 && seconds <= 300) {
        m_timeout = seconds;
    }
}

QString BatchRequest::addRequest(const QUrl &url,
                                 RequestMethod method,
                                 Priority priority,
                                 const QByteArray &postData)
{
    QString id = generateRequestId();

    RequestInfo info;
    info.id         = id;
    info.url        = url;
    info.method     = method;
    info.priority   = priority;
    info.postData   = postData;
    info.retryCount = 0;
    info.maxRetries = m_maxRetries;
    info.completed  = false;
    info.success    = false;

    m_requests.append(info);

    // 插入到待处理队列，按优先级排序
    int insertPos = 0;
    for (int i = 0; i < m_pendingRequests.size(); ++i) {
        const RequestInfo &existing = getRequestInfo(m_pendingRequests[i]);
        if (static_cast<int>(priority) < static_cast<int>(existing.priority)) {
            insertPos = i;
            break;
        }
        insertPos = i + 1;
    }
    m_pendingRequests.insert(insertPos, id);

    return id;
}

void BatchRequest::start()
{
    if (m_pendingRequests.isEmpty() && m_runningRequests.isEmpty()) {
        qDebug() << "[BatchRequest] 没有待处理的请求";
        return;
    }

    m_active = true;
    m_paused = false;
    Q_EMIT started();

    processQueue();
}

void BatchRequest::pause()
{
    m_paused = true;
    Q_EMIT paused();
}

void BatchRequest::resume()
{
    if (!m_paused) {
        return;
    }

    m_paused = false;
    Q_EMIT resumed();

    processQueue();
}

void BatchRequest::cancel()
{
    // cancel() 会同步发出 finished，先撤下全部尝试，避免取消又触发重试。
    m_active = false;
    m_paused = false;
    m_pendingRequests.clear();
    const auto running = std::exchange(m_runningRequests, {});
    for (auto *reply : running) {
        reply->cancel();
        reply->deleteLater();
    }

    Q_EMIT cancelled();
}

void BatchRequest::clear()
{
    cancel();
    m_requests.clear();
    m_requestCounter = 0;
}

int BatchRequest::completedCount() const
{
    int count = 0;
    for (const RequestInfo &info : m_requests) {
        if (info.completed) {
            ++count;
        }
    }
    return count;
}

int BatchRequest::successCount() const
{
    int count = 0;
    for (const RequestInfo &info : m_requests) {
        if (info.completed && info.success) {
            ++count;
        }
    }
    return count;
}

int BatchRequest::failedCount() const
{
    int count = 0;
    for (const RequestInfo &info : m_requests) {
        if (info.completed && !info.success) {
            ++count;
        }
    }
    return count;
}

BatchRequest::RequestInfo BatchRequest::getRequestInfo(const QString &id) const
{
    for (const RequestInfo &info : m_requests) {
        if (info.id == id) {
            return info;
        }
    }
    return RequestInfo();
}

void BatchRequest::processQueue()
{
    while (m_active && !m_paused && m_runningRequests.size() < m_maxConcurrent
           && !m_pendingRequests.isEmpty()) {
        startRequest(m_pendingRequests.takeFirst());
    }

    if (m_active && m_runningRequests.isEmpty() && m_pendingRequests.isEmpty()) {
        m_active = false;
        Q_EMIT allCompleted();
    }
}

BatchRequest::RequestInfo *BatchRequest::findRequest(const QString &id)
{
    for (auto &info : m_requests) {
        if (info.id == id) {
            return &info;
        }
    }
    return nullptr;
}

void BatchRequest::startRequest(const QString &id)
{
    const auto *info = findRequest(id);
    Q_ASSERT(info);
    QCurl::QCNetworkRequest request(info->url);
    request.setTimeout(std::chrono::seconds(m_timeout));

    QCurl::QCNetworkReply *reply = nullptr;
    switch (info->method) {
        case RequestMethod::GET:
            reply = m_manager->get(request);
            break;
        case RequestMethod::POST:
            reply = m_manager->post(request, info->postData);
            break;
        case RequestMethod::HEAD:
            reply = m_manager->head(request);
            break;
    }

    if (!reply) {
        finishAttempt(id, nullptr);
        return;
    }
    m_runningRequests.insert(id, reply);
    connect(reply, &QCurl::QCNetworkReply::finished, this, [this, id, reply] {
        if (m_runningRequests.value(id) != reply) {
            return;
        }
        m_runningRequests.remove(id);
        reply->deleteLater();
        finishAttempt(id, reply);
        processQueue();
    });
    Q_EMIT requestStarted(id);
}

void BatchRequest::finishAttempt(const QString &id, QCurl::QCNetworkReply *reply)
{
    auto *info = findRequest(id);
    Q_ASSERT(info);
    const bool success = reply && reply->error() == QCurl::NetworkError::NoError;
    if (success) {
        info->responseData = reply->readAll().value_or(QByteArray());
        info->errorString.clear();
    } else {
        const QString message = reply ? reply->errorString() : QStringLiteral("创建请求失败");
        info->errorString     = message;
        if (info->retryCount < info->maxRetries) {
            ++info->retryCount;
            m_pendingRequests.prepend(id);
            Q_EMIT error(id, message);
            return;
        }
    }

    info->completed = true;
    info->success   = success;
    if (!success) {
        const auto message = info->errorString;
        Q_EMIT error(id, message);
    }
    Q_EMIT requestCompleted(id, success);
    const int completed = completedCount();
    const int total     = totalCount();
    if (total > 0) {
        Q_EMIT requestProgress(completed, total, completed * 100.0 / total);
    }
}

QString BatchRequest::generateRequestId()
{
    return QStringLiteral("req_%1").arg(++m_requestCounter);
}
