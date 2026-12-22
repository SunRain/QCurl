#include "DownloadManager.h"

#include <QDebug>

#include <utility>

DownloadManager::DownloadManager(QObject *parent)
    : QObject(parent)
    , m_maxConcurrentDownloads(3) // 默认最多3个并发下载
{}

DownloadManager::~DownloadManager()
{
    clearAll();
}

void DownloadManager::setMaxConcurrentDownloads(int max)
{
    if (max < 1) {
        qWarning() << "Max concurrent downloads must be at least 1, setting to 1";
        max = 1;
    }
    m_maxConcurrentDownloads = max;
    processQueue();
}

DownloadTask *DownloadManager::addDownload(const QUrl &url, const QString &savePath)
{
    auto *task = new DownloadTask(url, savePath, this);

    // 连接信号
    connect(task, &DownloadTask::stateChanged, this, &DownloadManager::onTaskStateChanged);
    connect(task, &DownloadTask::finished, this, &DownloadManager::onTaskFinished);
    connect(task, &DownloadTask::error, this, &DownloadManager::onTaskError);

    m_allTasks.append(task);
    m_queuedTasks.enqueue(task);
    Q_EMIT taskAdded(task);
    Q_EMIT queueChanged();
    processQueue();

    return task;
}

void DownloadManager::removeTask(DownloadTask *task)
{
    if (!task) {
        return;
    }

    // 从所有列表中移除
    m_allTasks.removeOne(task);
    m_runningTasks.removeOne(task);
    m_queuedTasks.removeOne(task);

    Q_EMIT taskRemoved(task);

    // 删除任务
    task->cancel();
    task->deleteLater();

    // 处理队列
    processQueue();
}

void DownloadManager::clearCompleted()
{
    QList<DownloadTask *> toRemove;

    for (DownloadTask *task : m_allTasks) {
        if (task->state() == DownloadTask::State::Completed
            || task->state() == DownloadTask::State::Cancelled) {
            toRemove.append(task);
        }
    }

    for (DownloadTask *task : toRemove) {
        removeTask(task);
    }
}

void DownloadManager::clearAll()
{
    cancelAll();
    for (auto *task : std::as_const(m_allTasks)) {
        task->deleteLater();
    }
    m_allTasks.clear();
    Q_EMIT queueChanged();
}

void DownloadManager::pauseAll()
{
    // pause() 会同步从运行队列移除任务，批量操作遍历快照。
    m_paused           = true;
    const auto running = m_runningTasks;
    for (auto *task : running) {
        task->pause();
    }
}

void DownloadManager::resumeAll()
{
    m_paused = false;
    for (auto *task : std::as_const(m_allTasks)) {
        if (task->state() == DownloadTask::State::Paused && !m_queuedTasks.contains(task)) {
            m_queuedTasks.enqueue(task);
        }
    }
    processQueue();
    Q_EMIT queueChanged();
}

void DownloadManager::cancelAll()
{
    m_queuedTasks.clear();
    m_paused = false;
    for (auto *task : std::as_const(m_allTasks)) {
        task->cancel();
    }
    Q_EMIT queueChanged();
}

int DownloadManager::completedCount() const
{
    int count = 0;
    for (const DownloadTask *task : m_allTasks) {
        if (task->state() == DownloadTask::State::Completed) {
            ++count;
        }
    }
    return count;
}

int DownloadManager::failedCount() const
{
    int count = 0;
    for (const DownloadTask *task : m_allTasks) {
        if (task->state() == DownloadTask::State::Failed) {
            ++count;
        }
    }
    return count;
}

void DownloadManager::onTaskStateChanged(DownloadTask::State newState)
{
    auto *task = qobject_cast<DownloadTask *>(sender());
    if (!task) {
        return;
    }

    if (newState == DownloadTask::State::Downloading) {
        // 任务开始下载
        if (!m_runningTasks.contains(task)) {
            m_runningTasks.append(task);
            m_queuedTasks.removeOne(task);
            Q_EMIT taskStarted(task);
            Q_EMIT queueChanged();
        }
    } else {
        m_runningTasks.removeOne(task);
        m_queuedTasks.removeOne(task);
        Q_EMIT queueChanged();

        // 处理队列中的下一个任务
        processQueue();
    }
}

void DownloadManager::onTaskFinished()
{
    auto *task = qobject_cast<DownloadTask *>(sender());
    if (task) {
        Q_EMIT taskCompleted(task);
    }
}

void DownloadManager::onTaskError(const QString &errorString)
{
    auto *task = qobject_cast<DownloadTask *>(sender());
    if (task) {
        qWarning() << "Task failed:" << task->url() << "-" << errorString;
        Q_EMIT taskFailed(task);
    }
}

void DownloadManager::processQueue()
{
    // 从队列中启动任务,直到达到并发限制
    while (!m_paused && m_runningTasks.size() < m_maxConcurrentDownloads
           && !m_queuedTasks.isEmpty()) {
        m_queuedTasks.dequeue()->start();
    }
}
