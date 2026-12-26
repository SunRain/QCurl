#include "QCNetworkResumableDownloadJob.h"

#include "QCNetworkAccessManager.h"
#include "QCNetworkAccessManager_p.h"
#include "QCNetworkHttpHeaders.h"
#include "QCNetworkHttpMethod.h"
#include "QCNetworkReply.h"
#include "QCNetworkReply_p.h"
#include "QCNetworkRequest.h"
#include "private/QCNetworkReplyProperties_p.h"
#include "private/QCNetworkResumableDownloadWriter_p.h"
#include "private/QCRequestPipeline_p.h"
#include "private/QCThreading_p.h"

#include <QFile>
#include <QMetaObject>
#include <QPointer>
#include <QScopeGuard>
#include <QTimer>
#include <QVariant>

#include <memory>

namespace QCurl {
namespace {

QString noEventLoopMessage()
{
    return QStringLiteral("QCNetworkResumableDownloadJob: the owner thread has no Qt event loop; "
                          "startup cannot be queued");
}

QString redirectNotFollowedMessage(int status)
{
    return QStringLiteral("QCNetworkResumableDownloadJob: HTTP %1 redirect was not followed; "
                          "refusing to deliver the response")
        .arg(status);
}

} // namespace

/**
 * @brief 保存断点续传任务的目标、策略和延迟启动状态。
 *
 * manager 仅被观察；启动与 reply 信号处理均依赖任务对象所属线程的事件循环。
 */
class QCNetworkResumableDownloadJobPrivate
{
public:
    QPointer<QCNetworkAccessManager> manager; ///< 仅观察调用方持有的 manager。
    QCNetworkRequest request;
    QString savePath;
    bool overwrite      = false;
    bool startRequested = false; ///< 防止重复排入事件循环。
    qint64 existingSize = 0;     ///< 发起 Range 请求前记录的本地文件长度。
    std::unique_ptr<Internal::ResumableDownloadWriter> writer;
};

QCNetworkResumableDownloadJob::QCNetworkResumableDownloadJob(QCNetworkAccessManager *manager,
                                                             const QUrl &url,
                                                             const QString &savePath,
                                                             bool overwrite,
                                                             QObject *parent)
    : QCNetworkResumableDownloadJob(manager, QCNetworkRequest(url), savePath, overwrite, parent)
{}

QCNetworkResumableDownloadJob::QCNetworkResumableDownloadJob(QCNetworkAccessManager *manager,
                                                             const QCNetworkRequest &request,
                                                             const QString &savePath,
                                                             bool overwrite,
                                                             QObject *parent)
    : QCNetworkTransferJob(parent)
    , d_ptr(new QCNetworkResumableDownloadJobPrivate)
{
    Q_D(QCNetworkResumableDownloadJob);
    d->manager   = manager;
    d->request   = request;
    d->savePath  = savePath;
    d->overwrite = overwrite;
}

void QCNetworkResumableDownloadJob::start()
{
    Q_D(QCNetworkResumableDownloadJob);
    if (d->startRequested || isFinished()) {
        return;
    }

    if (!Internal::hasEventDispatcher(thread())) {
        fail(NetworkError::InvalidRequest, noEventLoopMessage());
        return;
    }

    d->startRequested = true;
    QTimer::singleShot(0, this, &QCNetworkResumableDownloadJob::doStart);
}

bool QCNetworkResumableDownloadJob::validateStart()
{
    Q_D(QCNetworkResumableDownloadJob);
    if (!d->manager) {
        fail(NetworkError::InvalidRequest,
             QStringLiteral("QCNetworkResumableDownloadJob: manager is null"));
        return false;
    }

    auto *manager = d->manager.data();
    if (thread() != manager->thread()) {
        fail(NetworkError::InvalidRequest,
             QStringLiteral(
                 "QCNetworkResumableDownloadJob: job and manager belong to different threads"));
        return false;
    }

    return true;
}

QCNetworkRequest QCNetworkResumableDownloadJob::prepareDownloadRequest(bool *hadExistingFile)
{
    Q_D(QCNetworkResumableDownloadJob);
    QFile file(d->savePath);
    *hadExistingFile = file.exists();
    d->existingSize  = 0;
    if (!d->overwrite && *hadExistingFile) {
        d->existingSize = file.size();
    }

    QCNetworkRequest downloadRequest(d->request);
    if (d->existingSize > 0) {
        downloadRequest.setRawHeader(QCurl::httpheaders::kRange.toByteArray(),
                                     QStringLiteral("bytes=%1-").arg(d->existingSize).toUtf8());
    }

    return downloadRequest;
}

void QCNetworkResumableDownloadJob::doStart()
{
    Q_D(QCNetworkResumableDownloadJob);
    if (isFinished() || !validateStart()) {
        return;
    }
    bool hadExistingFile       = false;
    const auto downloadRequest = prepareDownloadRequest(&hadExistingFile);
    auto *manager              = d->manager.data();
    const QPointer<QCNetworkResumableDownloadJob> safeJob(this);
    const QPointer<QCNetworkAccessManager> safeManager(manager);
    const auto middlewaresSnapshot = manager->d_func()->middlewares;
    const auto preparedRequest     = manager->d_func()->prepareManagedRequest(downloadRequest,
                                                                              middlewaresSnapshot,
                                                                              this);
    if (!safeJob || isFinished()) {
        return;
    }
    if (!safeManager || !preparedRequest) {
        fail(NetworkError::InvalidRequest,
             QStringLiteral("QCNetworkResumableDownloadJob: manager became unavailable while "
                            "preparing the request"));
        return;
    }
    const QPointer<QCNetworkReply> safeReply
        = safeManager->d_func()->createCacheAwareReply(*preparedRequest,
                                                       HttpMethod::Get,
                                                       Internal::makeEmptyRequestBody());
    // 覆盖所有创建早返，等 writer、中间件和调度钩子全部退出后才允许发布终态。
    const auto finishCreation = qScopeGuard([safeReply, safeJob]() {
        if (safeReply) {
            safeReply->d_func()->finishManagedReplyCreation();
            if (!safeJob || safeJob->reply() != safeReply) {
                safeReply->deleteLater();
            }
        }
    });
    if (!safeJob || isFinished()) {
        return;
    }
    if (!safeManager || !safeReply) {
        fail(NetworkError::OperationCancelled,
             QStringLiteral("QCNetworkResumableDownloadJob: manager became unavailable while "
                            "creating the reply"));
        return;
    }

    // 在中间件有机会执行请求前接好写入、回滚和终态处理。
    attachDownloadReply(safeReply, hadExistingFile);
    if (safeJob && !isFinished() && safeManager && safeReply) {
        safeManager->d_func()->prepareManagedReply(safeReply, middlewaresSnapshot, this);
    }
    if (safeJob && !isFinished() && safeManager && safeReply) {
        safeManager->d_func()->startPreparedReply(safeReply, *preparedRequest);
    }
}

void QCNetworkResumableDownloadJob::attachDownloadReply(QCNetworkReply *networkReply,
                                                        bool hadExistingFile)
{
    Q_D(QCNetworkResumableDownloadJob);
    networkReply->d_func()->transferState->response.setDeliveryConstraint(
        Internal::ReplyDeliveryConstraint::RejectRedirects);
    d->writer = std::make_unique<Internal::ResumableDownloadWriter>(d->savePath,
                                                                    d->existingSize,
                                                                    hadExistingFile);
    networkReply->d_func()->restoreResponseBeforeRetry = [this]() -> std::optional<QString> {
        Q_D(QCNetworkResumableDownloadJob);
        return d->writer
                   ? d->writer->restoreBeforeRetry()
                   : std::optional<QString>(QStringLiteral("Download writer has been released"));
    };
    QObject::connect(networkReply, &QObject::destroyed, this, [this]() {
        Q_D(QCNetworkResumableDownloadJob);
        d->writer.reset();
    });
    setReply(networkReply);

    QObject::connect(networkReply,
                     &QCNetworkReply::downloadProgress,
                     this,
                     [this](qint64 received, qint64 total) { Q_EMIT progress(received, total); });
    QObject::connect(networkReply, &QCNetworkReply::readyRead, this, [this, networkReply]() {
        Q_D(QCNetworkResumableDownloadJob);
        const auto &response = networkReply->d_func()->transferState->response;
        if (!d->writer || isFinished() || !response.targetResponseConfirmed()
            || !response.deliveryAllowed()) {
            return;
        }
        if (const auto error = d->writer->writeChunk(networkReply); error.has_value()) {
            networkReply->abortWithError(NetworkError::InvalidRequest, error.value());
        }
    });
    QObject::connect(networkReply, &QCNetworkReply::finished, this, [this, networkReply]() {
        handleReplyFinished(networkReply);
    });
    // 属性变更可以同步触发事件；此时写入与终态处理都已就绪。
    networkReply->setProperty(Internal::replyproperties::kResumableExistingSize,
                              QVariant::fromValue(d->existingSize));
}

QCNetworkResumableDownloadJob::~QCNetworkResumableDownloadJob()
{
    Q_D(QCNetworkResumableDownloadJob);
    Q_ASSERT(QThread::currentThread() == thread());
    if (auto *networkReply = reply()) {
        networkReply->d_func()->restoreResponseBeforeRetry = nullptr;
        QObject::disconnect(networkReply, nullptr, this, nullptr);
    }
    d->writer.reset();
}

void QCNetworkResumableDownloadJob::handleReplyFinished(QCNetworkReply *networkReply)
{
    Q_D(QCNetworkResumableDownloadJob);
    if (isFinished()) {
        d->writer.reset();
        return;
    }

    if (networkReply->error() == NetworkError::NoError) {
        const auto &response = networkReply->d_func()->transferState->response;
        if (!response.targetResponseConfirmed()) {
            d->writer.reset();
            fail(NetworkError::InvalidRequest,
                 QStringLiteral(
                     "QCNetworkResumableDownloadJob: cannot confirm the final target response"));
            return;
        }
        if (!response.deliveryAllowed()) {
            d->writer.reset();
            fail(NetworkError::RedirectNotFollowed,
                 redirectNotFollowedMessage(networkReply->httpStatusCode()));
            return;
        }
    }

    std::optional<QString> commitError;
    if (d->writer) {
        commitError = d->writer->commitIfNeeded(networkReply);
    }
    d->writer.reset();
    if (commitError.has_value()) {
        fail(NetworkError::InvalidRequest, commitError.value());
        return;
    }
    finishFromReply(networkReply);
}

QString QCNetworkResumableDownloadJob::savePath() const
{
    Q_D(const QCNetworkResumableDownloadJob);
    return d->savePath;
}

qint64 QCNetworkResumableDownloadJob::existingSize() const noexcept
{
    Q_D(const QCNetworkResumableDownloadJob);
    return d->existingSize;
}

} // namespace QCurl
