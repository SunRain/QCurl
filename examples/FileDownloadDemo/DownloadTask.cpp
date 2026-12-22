#include "DownloadTask.h"

#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"

#include <QDir>
#include <QFileInfo>

#include <chrono>
#include <utility>

using namespace QCurl;

DownloadTask::DownloadTask(const QUrl &url, const QString &savePath, QObject *parent)
    : QObject(parent)
    , m_url(url)
    , m_savePath(savePath)
    , m_manager(this)
{}

double DownloadTask::progress() const
{
    return m_bytesTotal > 0 ? 100.0 * m_bytesReceived / m_bytesTotal : 0.0;
}

void DownloadTask::start()
{
    if (m_state == State::Downloading) {
        return;
    }
    const QFileInfo target(m_savePath);
    if (!target.absoluteDir().mkpath(QStringLiteral("."))) {
        fail(QStringLiteral("无法创建目录：%1").arg(target.absolutePath()));
        return;
    }
    m_errorString.clear();
    m_bytesReceived     = target.size();
    m_bytesTotal        = 0;
    m_lastBytesReceived = m_bytesReceived;
    m_downloadSpeed     = 0;
    m_speedTimer.start();

    QCNetworkRequest request(m_url);
    request.setTimeout(std::chrono::seconds(30));
    auto *job = new QCNetworkResumableDownloadJob(&m_manager, request, m_savePath, false, this);
    m_job     = job;
    connect(job, &QCNetworkTransferJob::progress, this, &DownloadTask::onDownloadProgress);
    connect(job, &QCNetworkTransferJob::finished, this, [this, job] { onFinished(job); });
    job->start();
    if (m_job == job) {
        setState(State::Downloading);
    }
}

void DownloadTask::pause()
{
    if (m_state == State::Downloading) {
        stop(State::Paused);
    }
}

void DownloadTask::resume()
{
    if (m_state == State::Paused) {
        start();
    }
}

void DownloadTask::cancel()
{
    if (m_state == State::Downloading || m_state == State::Paused || m_state == State::Idle) {
        stop(State::Cancelled);
    }
}

void DownloadTask::stop(State state)
{
    // 先撤下当前尝试。cancel() 可同步进入 onFinished，文件关闭后才允许恢复。
    if (auto *job = std::exchange(m_job, nullptr)) {
        if (auto *reply = job->reply()) {
            reply->cancel();
        } else {
            // 尚未执行排队的启动回调，直接销毁以撤销它。
            delete job;
        }
    }
    m_bytesReceived = QFileInfo(m_savePath).size();
    setState(state);
}

void DownloadTask::setState(State newState)
{
    if (m_state != newState) {
        m_state = newState;
        Q_EMIT stateChanged(m_state);
    }
}

void DownloadTask::onDownloadProgress(qint64 received, qint64 total)
{
    if (!m_job || !m_job->reply()) {
        return;
    }
    const auto offset = m_job->reply()->httpStatusCode() == 206 ? m_job->existingSize() : 0;
    m_bytesReceived   = offset + received;
    m_bytesTotal      = total > 0 ? offset + total : 0;
    updateDownloadSpeed();
    Q_EMIT progressChanged(m_bytesReceived, m_bytesTotal, progress());
}

void DownloadTask::onFinished(QCNetworkResumableDownloadJob *job)
{
    if (auto *reply = job->reply()) {
        reply->deleteLater();
    }
    job->deleteLater();
    if (m_job != job) {
        return;
    }
    m_job           = nullptr;
    m_bytesReceived = QFileInfo(m_savePath).size();
    if (job->error() != NetworkError::NoError) {
        fail(job->errorString());
        return;
    }
    m_bytesTotal = m_bytesReceived;
    setState(State::Completed);
    Q_EMIT finished();
}

void DownloadTask::fail(const QString &message)
{
    m_errorString = message;
    setState(State::Failed);
    Q_EMIT error(message);
}

void DownloadTask::updateDownloadSpeed()
{
    qint64 elapsed = m_speedTimer.elapsed();
    if (elapsed >= 1000) { // 每秒更新一次速度
        qint64 bytesDownloaded = m_bytesReceived - m_lastBytesReceived;
        double seconds         = elapsed / 1000.0;
        m_downloadSpeed        = bytesDownloaded / seconds;

        Q_EMIT speedChanged(m_downloadSpeed);

        m_lastBytesReceived = m_bytesReceived;
        m_speedTimer.restart();
    }
}
