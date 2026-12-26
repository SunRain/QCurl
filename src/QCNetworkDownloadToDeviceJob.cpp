#include "QCNetworkDownloadToDeviceJob.h"

#include "QCNetworkAccessManager.h"
#include "QCNetworkAccessManager_p.h"
#include "QCNetworkBody.h"
#include "QCNetworkHttpMethod.h"
#include "QCNetworkMiddleware.h"
#include "QCNetworkReply.h"
#include "QCNetworkReply_p.h"
#include "QCNetworkRequest.h"
#include "private/QCRequestPipeline_p.h"
#include "private/QCThreading_p.h"

#include <QIODevice>
#include <QPointer>
#include <QScopeGuard>
#include <QTimer>

namespace QCurl {

/**
 * @brief 保存下载到设备任务的借用对象和延迟启动状态。
 *
 * manager 与 device 均通过 QPointer 观察；实际启动排入任务对象所属线程的事件循环。
 */
class QCNetworkDownloadToDeviceJobPrivate
{
public:
    QPointer<QCNetworkAccessManager> manager; ///< 仅观察调用方持有的 manager。
    QCNetworkRequest request;
    QPointer<QIODevice> device;  ///< 仅观察调用方持有的目标设备。
    bool startRequested = false; ///< 防止重复排入事件循环。
};

namespace {

bool writeAllToDevice(QIODevice *device, QCNetworkDownloadToDeviceJob *job, const QByteArray &data)
{
    const QPointer<QIODevice> safeDevice(device);
    const QPointer<QCNetworkDownloadToDeviceJob> safeJob(job);
    qint64 totalWritten = 0;
    while (totalWritten < data.size()) {
        if (!safeDevice || !safeJob || safeJob->isFinished()) {
            return false;
        }
        const qint64 written = device->write(data.constData() + totalWritten,
                                             data.size() - totalWritten);
        if (written <= 0) {
            return false;
        }
        totalWritten += written;
    }
    return true;
}

QString invalidDeviceMessage()
{
    return QStringLiteral(
        "QCNetworkDownloadToDeviceJob: the target QIODevice is null or not writable");
}

QString noEventLoopMessage()
{
    return QStringLiteral("QCNetworkDownloadToDeviceJob: the owner thread has no Qt event loop; "
                          "startup cannot be queued");
}

QString deviceDestroyedMessage()
{
    return QStringLiteral(
        "QCNetworkDownloadToDeviceJob: the target QIODevice was destroyed during the transfer");
}

QString redirectNotFollowedMessage(int status)
{
    return QStringLiteral("QCNetworkDownloadToDeviceJob: HTTP %1 redirect was not followed; "
                          "refusing to deliver the response")
        .arg(status);
}

} // namespace

QCNetworkDownloadToDeviceJob::QCNetworkDownloadToDeviceJob(QCNetworkAccessManager *manager,
                                                           const QUrl &url,
                                                           QIODevice *device,
                                                           QObject *parent)
    : QCNetworkDownloadToDeviceJob(manager, QCNetworkRequest(url), device, parent)
{}

QCNetworkDownloadToDeviceJob::QCNetworkDownloadToDeviceJob(QCNetworkAccessManager *manager,
                                                           const QCNetworkRequest &request,
                                                           QIODevice *device,
                                                           QObject *parent)
    : QCNetworkTransferJob(parent)
    , d_ptr(new QCNetworkDownloadToDeviceJobPrivate)
{
    Q_D(QCNetworkDownloadToDeviceJob);
    d->manager = manager;
    d->request = request;
    d->device  = device;
}

QCNetworkDownloadToDeviceJob::~QCNetworkDownloadToDeviceJob() = default;

void QCNetworkDownloadToDeviceJob::start()
{
    Q_D(QCNetworkDownloadToDeviceJob);
    if (d->startRequested || isFinished()) {
        return;
    }

    if (!Internal::hasEventDispatcher(thread())) {
        fail(NetworkError::InvalidRequest, noEventLoopMessage());
        return;
    }

    d->startRequested = true;
    QTimer::singleShot(0, this, &QCNetworkDownloadToDeviceJob::doStart);
}

bool QCNetworkDownloadToDeviceJob::validateStart()
{
    Q_D(QCNetworkDownloadToDeviceJob);
    if (!d->manager) {
        fail(NetworkError::InvalidRequest,
             QStringLiteral("QCNetworkDownloadToDeviceJob: manager is null"));
        return false;
    }

    auto *manager = d->manager.data();
    auto *device  = d->device.data();
    if (thread() != manager->thread()) {
        fail(NetworkError::InvalidRequest,
             QStringLiteral(
                 "QCNetworkDownloadToDeviceJob: job and manager belong to different threads"));
        return false;
    }

    if (!device) {
        fail(NetworkError::InvalidRequest, invalidDeviceMessage());
        return false;
    }

    if (device->thread() != manager->thread()) {
        fail(NetworkError::InvalidRequest,
             QStringLiteral("QCNetworkDownloadToDeviceJob: the target QIODevice and manager belong "
                            "to different threads"));
        return false;
    }

    if (!device->isWritable()) {
        fail(NetworkError::InvalidRequest, invalidDeviceMessage());
        return false;
    }

    return true;
}

void QCNetworkDownloadToDeviceJob::doStart()
{
    Q_D(QCNetworkDownloadToDeviceJob);
    if (isFinished() || !validateStart()) {
        return;
    }
    const QPointer<QCNetworkDownloadToDeviceJob> safeJob(this);
    const QPointer<QCNetworkAccessManager> safeManager(d->manager);
    const auto middlewaresSnapshot = safeManager->d_func()->middlewares;
    const auto preparedRequest = safeManager->d_func()->prepareManagedRequest(d->request,
                                                                              middlewaresSnapshot,
                                                                              this);
    if (!safeJob || isFinished()) {
        return;
    }
    if (!safeManager || !preparedRequest) {
        fail(NetworkError::InvalidRequest,
             QStringLiteral("QCNetworkDownloadToDeviceJob: manager became unavailable while "
                            "preparing the request"));
        return;
    }
    const QPointer<QCNetworkReply> safeReply
        = safeManager->d_func()->createCacheAwareReply(*preparedRequest,
                                                       HttpMethod::Get,
                                                       Internal::makeEmptyRequestBody());
    // 包含创建钩子后的校验早返；嵌套事件循环不能在创建栈内提前取得终态通知。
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
             QStringLiteral("QCNetworkDownloadToDeviceJob: manager became unavailable while "
                            "creating the reply"));
        return;
    }
    if (!d->device || d->device->thread() != thread() || !d->device->isWritable()) {
        fail(NetworkError::InvalidRequest, invalidDeviceMessage());
        return;
    }
    // 中间件可以同步执行并读取正文，先让设备成为第一个消费者。
    attachDownloadReply(safeReply);
    if (safeJob && !isFinished() && safeManager && safeReply) {
        safeManager->d_func()->prepareManagedReply(safeReply, middlewaresSnapshot, this);
    }
    if (safeJob && !isFinished() && safeManager && safeReply) {
        startDownloadReply(safeReply, *preparedRequest);
    }
}

void QCNetworkDownloadToDeviceJob::startDownloadReply(QCNetworkReply *networkReply,
                                                      const QCNetworkRequest &request)
{
    Q_D(QCNetworkDownloadToDeviceJob);
    if (networkReply->isFinished()) {
        return;
    }
    if (!d->device || d->device->thread() != thread() || !d->device->isWritable()) {
        networkReply->abortWithError(NetworkError::InvalidRequest, invalidDeviceMessage());
        return;
    }
    d->manager->d_func()->startPreparedReply(networkReply, request);
}

void QCNetworkDownloadToDeviceJob::attachDownloadReply(QCNetworkReply *networkReply)
{
    Q_D(QCNetworkDownloadToDeviceJob);
    networkReply->d_func()->transferState->response.setDeliveryConstraint(
        Internal::ReplyDeliveryConstraint::RejectRedirectsAndErrors);
    setReply(networkReply);
    QObject::connect(networkReply,
                     &QCNetworkReply::downloadProgress,
                     this,
                     [this](qint64 received, qint64 total) { Q_EMIT progress(received, total); });
    QObject::connect(networkReply,
                     &QCNetworkReply::readyRead,
                     this,
                     &QCNetworkDownloadToDeviceJob::writeAvailableData);

    QObject::connect(networkReply,
                     &QCNetworkReply::finished,
                     this,
                     &QCNetworkDownloadToDeviceJob::handleReplyFinished);

    // 自定义设备的 connectNotify 可能重入，注册后不再使用未受保护的指针。
    const QPointer<QCNetworkReply> safeReply(networkReply);
    const QPointer<QCNetworkDownloadToDeviceJob> safeJob(this);
    QObject::connect(d->device, &QObject::destroyed, networkReply, [safeReply, safeJob]() {
        const QString message = deviceDestroyedMessage();
        if (safeReply && safeReply->isFinished()) {
            return;
        }
        if (safeReply && safeReply->d_func()->managedReplyCreationInProgress) {
            // 创建期只提交 Reply 终态；Job 与中间件等外层 guard 退出后统一收尾。
            safeReply->abortWithError(NetworkError::InvalidRequest, message);
            return;
        }
        // 传输期先提交任务终态，避免 reply 销毁观察器覆盖设备错误。
        if (safeJob) {
            safeJob->fail(NetworkError::InvalidRequest, message);
        }
        if (safeReply) {
            safeReply->abortWithError(NetworkError::InvalidRequest, message);
        }
    });
}

void QCNetworkDownloadToDeviceJob::handleReplyFinished()
{
    if (isFinished()) {
        return;
    }
    const QPointer<QCNetworkReply> safeReply(reply());
    if (safeReply && safeReply->error() == NetworkError::NoError) {
        const auto &response = safeReply->d_func()->transferState->response;
        if (!response.targetResponseConfirmed()) {
            fail(NetworkError::InvalidRequest,
                 QStringLiteral(
                     "QCNetworkDownloadToDeviceJob: cannot confirm the final target response"));
            return;
        }
        if (!response.deliveryAllowed()) {
            fail(NetworkError::RedirectNotFollowed,
                 redirectNotFollowedMessage(safeReply->httpStatusCode()));
            return;
        }
    }
    if (safeReply && safeReply->error() == NetworkError::NoError
        && safeReply->bytesAvailable() > 0) {
        const QPointer<QCNetworkDownloadToDeviceJob> safeJob(this);
        writeAvailableData();
        if (!safeJob || isFinished()) {
            return;
        }
    }
    finishFromReply(safeReply.data());
}

void QCNetworkDownloadToDeviceJob::writeAvailableData()
{
    Q_D(QCNetworkDownloadToDeviceJob);
    const QPointer<QCNetworkDownloadToDeviceJob> safeJob(this);
    const QPointer<QCNetworkReply> safeReply(reply());
    const QPointer<QIODevice> safeDevice(d->device);
    if (isFinished() || !safeReply) {
        return;
    }
    const auto &response = safeReply->d_func()->transferState->response;
    if (!response.targetResponseConfirmed() || !response.deliveryAllowed()) {
        return;
    }
    const auto failWrite = [this, &safeReply](const QString &message) {
        if (safeReply->isFinished()) {
            // 已完成的 reply 不再接受中止，设备错误由 job 自己报告。
            fail(NetworkError::InvalidRequest, message);
        } else {
            safeReply->abortWithError(NetworkError::InvalidRequest, message);
        }
    };
    if (!safeDevice || safeDevice->thread() != thread() || !safeDevice->isWritable()) {
        failWrite(invalidDeviceMessage());
        return;
    }
    const auto data = safeReply->readAll();
    if (!data || data->isEmpty()) {
        return;
    }
    if (!writeAllToDevice(safeDevice.data(), safeJob.data(), *data) && safeJob && !isFinished()
        && safeReply) {
        failWrite(
            QStringLiteral("QCNetworkDownloadToDeviceJob: failed to write to the target device: %1")
                .arg(safeDevice ? safeDevice->errorString() : deviceDestroyedMessage()));
    }
}

} // namespace QCurl
