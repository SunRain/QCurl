#include "QCCurlMultiManager.h"
#include "QCNetworkAccessManager.h"
#include "QCNetworkAccessManager_p.h"
#include "private/QCCookiePolicyCode_p.h"

#include <QAbstractEventDispatcher>
#include <QFutureInterface>
#include <QMetaObject>
#include <QMutexLocker>
#include <QThread>

#include <atomic>
#include <memory>
#include <utility>

namespace {

bool hasEventDispatcher(QThread *thread)
{
    return (thread != nullptr) && (QAbstractEventDispatcher::instance(thread) != nullptr);
}

QCurl::QCCookieOperationResult cookieOperationFailure(const QString &error)
{
    return QCurl::QCCookieOperationResult::failure(QCurl::QCCookieAsyncError::BusinessError,
                                                   error,
                                                   QCurl::Internal::cookiepolicy::kMultiUnavailable);
}

QCurl::QCCookieExportResult cookieExportFailure(const QString &error)
{
    return QCurl::QCCookieExportResult::failure(QCurl::QCCookieAsyncError::BusinessError,
                                                error,
                                                QCurl::Internal::cookiepolicy::kMultiUnavailable);
}

QCurl::QCCookieOperationResult operationResult(const QCurl::Internal::CookieCommandResult &command)
{
    if (command.lifecycle.state != QCurl::Internal::ShareCallState::Callable) {
        return cookieOperationFailure(command.lifecycle.message);
    }
    const auto &storeResult = command.store;
    return storeResult.isSuccess()
               ? QCurl::QCCookieOperationResult::success()
               : QCurl::QCCookieOperationResult::failure(QCurl::QCCookieAsyncError::BusinessError,
                                                         storeResult.message,
                                                         storeResult.policyCode);
}

QCurl::QCCookieExportResult exportResult(const QCurl::Internal::CookieCommandResult &command)
{
    if (command.lifecycle.state != QCurl::Internal::ShareCallState::Callable) {
        return cookieExportFailure(command.lifecycle.message);
    }
    const auto &storeResult = command.store;
    return storeResult.isSuccess()
               ? QCurl::QCCookieExportResult::success(storeResult.cookies)
               : QCurl::QCCookieExportResult::failure(QCurl::QCCookieAsyncError::BusinessError,
                                                      storeResult.message,
                                                      storeResult.policyCode);
}

template<typename Result>
void publishCookieResultQt6(QFutureInterface<Result> &interface, Result result)
{
    static_assert(
        QT_VERSION_MAJOR == 6,
        "Review cancellation result publication semantics when the Qt major version changes");
    // Qt 6.10 的公开 QPromise::addResult() 拒绝取消后的结果；此处保留取消标志，
    // 隔离依赖 Qt6 内部结果存储的发布操作，保证完成的 Future 始终有一个结构化结果。
    QMutexLocker locker(&interface.mutex());
    auto &store     = interface.resultStoreBase();
    const int index = store.template emplaceResult<Result>(0, std::move(result));
    if (index != 0) {
        // 唯一终态不变量损坏时不能报告非法索引，或伪装成无结果的成功完成。
        qFatal(
            "CookieCompletionState: result storage rejected the unique terminal result (index=%d)",
            index);
    }
    interface.reportResultsReady(index, index + 1);
}

template<typename Result>
class CookieCompletionState
{
public:
    CookieCompletionState() { m_interface.reportStarted(); }

    [[nodiscard]] QFuture<Result> future() { return m_interface.future(); }
    [[nodiscard]] bool isCanceled() const { return m_interface.isCanceled(); }

    bool complete(Result result)
    {
        bool expected = false;
        if (!m_completed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return false;
        }
        publishCookieResultQt6(m_interface, std::move(result));
        m_interface.reportFinished();
        return true;
    }

private:
    QFutureInterface<Result> m_interface;
    std::atomic_bool m_completed{false};
};

template<typename Result>
QFuture<Result> finishedFuture(Result result)
{
    auto state = std::make_shared<CookieCompletionState<Result>>();
    state->complete(std::move(result));
    return state->future();
}

template<typename Result, typename Command, typename Failure>
QFuture<Result> runCookieCommandAsync(QCurl::QCNetworkAccessManager *manager,
                                      std::weak_ptr<bool> enabled,
                                      Command command,
                                      Failure failure)
{
    if (!manager || !hasEventDispatcher(manager->thread())) {
        return finishedFuture(
            failure(QCurl::QCCookieAsyncError::DispatchFailed,
                    QStringLiteral("QCNetworkAccessManager: the owner thread has no Qt "
                                   "event loop; the asynchronous cookie bridge cannot run")));
    }

    auto completion          = std::make_shared<CookieCompletionState<Result>>();
    const auto future        = completion->future();
    auto destroyedConnection = std::make_shared<QMetaObject::Connection>();
    const auto rejectDestroyed = [completion, failure] {
        completion->complete(
            failure(QCurl::QCCookieAsyncError::ManagerDestroyed,
                    QStringLiteral(
                        "QCNetworkAccessManager was destroyed; the cookie operation did not run")));
    };
    *destroyedConnection = QObject::connect(manager,
                                            &QObject::destroyed,
                                            manager,
                                            rejectDestroyed,
                                            Qt::DirectConnection);
    const bool invoked   = QMetaObject::invokeMethod(
        manager,
        [completion,
         destroyedConnection,
         command = std::move(command),
         failure,
         enabled,
         rejectDestroyed]() mutable {
            // 日志对象析构可推进事件循环，此时 destroyed 信号还没有发出。
            const auto active = enabled.lock();
            if (!active || !*active) {
                rejectDestroyed();
            } else if (completion->isCanceled()) {
                completion->complete(failure(QCurl::QCCookieAsyncError::Cancelled,
                                             QStringLiteral("Cookie operation cancelled")));
            } else {
                completion->complete(command());
            }
            QObject::disconnect(*destroyedConnection);
        },
        Qt::QueuedConnection);
    if (!invoked) {
        completion->complete(
            failure(QCurl::QCCookieAsyncError::DispatchFailed,
                    QStringLiteral("QCNetworkAccessManager: failed to submit the asynchronous "
                                   "cookie bridge to the owner thread")));
        QObject::disconnect(*destroyedConnection);
    }
    return future;
}

} // namespace

namespace QCurl {

QString QCNetworkAccessManager::cookieFilePath() const
{
    Q_D(const QCNetworkAccessManager);
    return d->cookieFilePath;
}

QCNetworkAccessManager::CookieFileModeFlag QCNetworkAccessManager::cookieFileMode() const
{
    Q_D(const QCNetworkAccessManager);
    return d->cookieModeFlag;
}

void QCNetworkAccessManager::setCookieFilePath(const QString &cookieFilePath,
                                               CookieFileModeFlag flag)
{
    Q_D(QCNetworkAccessManager);
    d->cookieFilePath = cookieFilePath;
    d->cookieModeFlag = flag;
}

QCCookieOperationResult QCNetworkAccessManagerPrivate::importCookiesOnOwnerThread(
    const QList<QCCookie> &cookies, const QUrl &originUrl)
{
    auto *multi = QCCurlMultiManager::instance();
    if (!multi) {
        return cookieOperationFailure(QStringLiteral("QCCurlMultiManager is unavailable"));
    }
    return operationResult(multi->importCookiesForManager(q_func(), cookies, originUrl));
}

QCCookieExportResult QCNetworkAccessManagerPrivate::exportCookiesOnOwnerThread(
    const QUrl &filterUrl) const
{
    auto *multi = QCCurlMultiManager::instance();
    if (!multi) {
        return cookieExportFailure(QStringLiteral("QCCurlMultiManager is unavailable"));
    }
    auto *manager = const_cast<QCNetworkAccessManager *>(q_func());
    return exportResult(multi->exportCookiesForManager(manager, filterUrl));
}

QCCookieOperationResult QCNetworkAccessManagerPrivate::clearAllCookiesOnOwnerThread()
{
    auto *multi = QCCurlMultiManager::instance();
    if (!multi) {
        return cookieOperationFailure(QStringLiteral("QCCurlMultiManager is unavailable"));
    }
    return operationResult(multi->clearAllCookiesForManager(q_func()));
}

QFuture<QCCookieOperationResult> QCNetworkAccessManagerPrivate::runCookieOperationAsync(
    QCNetworkAccessManager *manager, std::function<QCCookieOperationResult()> command)
{
    return runCookieCommandAsync<QCCookieOperationResult>(
        manager,
        cookieCommandsEnabled,
        std::move(command),
        [](QCCookieAsyncError code, const QString &message) {
            return QCCookieOperationResult::failure(code, message);
        });
}

QFuture<QCCookieExportResult> QCNetworkAccessManagerPrivate::runCookieExportAsync(
    QCNetworkAccessManager *manager, std::function<QCCookieExportResult()> command)
{
    return runCookieCommandAsync<QCCookieExportResult>(
        manager,
        cookieCommandsEnabled,
        std::move(command),
        [](QCCookieAsyncError code, const QString &message) {
            return QCCookieExportResult::failure(code, message);
        });
}

bool QCNetworkAccessManager::importCookies(const QList<QCCookie> &cookies,
                                           const QUrl &originUrl,
                                           QString *error)
{
    if (QThread::currentThread() != thread()) {
        if (error) {
            *error = QStringLiteral(
                "QCNetworkAccessManager::importCookies: must be called in the owner "
                "thread; use importCookiesAsync() for cross-thread calls");
        }
        return false;
    }

    Q_D(QCNetworkAccessManager);
    const auto result = d->importCookiesOnOwnerThread(cookies, originUrl);
    if (error) {
        *error = result.error();
    }
    return result.isSuccess();
}

std::optional<QList<QCCookie>> QCNetworkAccessManager::exportCookies(const QUrl &filterUrl,
                                                                     QString *error) const
{
    if (QThread::currentThread() != thread()) {
        if (error) {
            *error = QStringLiteral(
                "QCNetworkAccessManager::exportCookies: must be called in the owner "
                "thread; use exportCookiesAsync() for cross-thread calls");
        }
        return std::nullopt;
    }

    Q_D(const QCNetworkAccessManager);
    const auto result = d->exportCookiesOnOwnerThread(filterUrl);
    if (error) {
        *error = result.error();
    }
    if (!result.isSuccess()) {
        return std::nullopt;
    }
    return result.cookies();
}

bool QCNetworkAccessManager::clearAllCookies(QString *error)
{
    if (QThread::currentThread() != thread()) {
        if (error) {
            *error = QStringLiteral(
                "QCNetworkAccessManager::clearAllCookies: must be called in the owner "
                "thread; use clearAllCookiesAsync() for cross-thread calls");
        }
        return false;
    }

    Q_D(QCNetworkAccessManager);
    const auto result = d->clearAllCookiesOnOwnerThread();
    if (error) {
        *error = result.error();
    }
    return result.isSuccess();
}

QFuture<QCCookieOperationResult> QCNetworkAccessManager::importCookiesAsync(
    const QList<QCCookie> &cookies, const QUrl &originUrl)
{
    Q_D(QCNetworkAccessManager);
    return d->runCookieOperationAsync(this, [d, cookies, originUrl]() {
        return d->importCookiesOnOwnerThread(cookies, originUrl);
    });
}

QFuture<QCCookieExportResult> QCNetworkAccessManager::exportCookiesAsync(const QUrl &filterUrl) const
{
    Q_D(const QCNetworkAccessManager);
    auto *manager  = const_cast<QCNetworkAccessManager *>(this);
    auto *mutableD = const_cast<QCNetworkAccessManagerPrivate *>(d);
    return mutableD->runCookieExportAsync(manager, [d, filterUrl]() {
        return d->exportCookiesOnOwnerThread(filterUrl);
    });
}

QFuture<QCCookieOperationResult> QCNetworkAccessManager::clearAllCookiesAsync()
{
    Q_D(QCNetworkAccessManager);
    return d->runCookieOperationAsync(this, [d]() { return d->clearAllCookiesOnOwnerThread(); });
}

void QCNetworkAccessManager::setShareHandleConfig(const ShareHandleConfig &config)
{
    Q_D(QCNetworkAccessManager);
    if (QThread::currentThread() != thread()) {
        qWarning() << "QCNetworkAccessManager::setShareHandleConfig: owner thread required";
        return;
    }
    d->shareHandleConfig = config;
    QCCurlMultiManager::instance()->synchronizeShareConfig(this);
}

QCNetworkAccessManager::ShareHandleConfig QCNetworkAccessManager::shareHandleConfig() const noexcept
{
    Q_D(const QCNetworkAccessManager);
    return d->shareHandleConfig;
}

void QCNetworkAccessManager::setHstsAltSvcCacheConfig(const HstsAltSvcCacheConfig &config)
{
    Q_D(QCNetworkAccessManager);
    d->hstsAltSvcCacheConfig = config;
}

QCNetworkAccessManager::HstsAltSvcCacheConfig QCNetworkAccessManager::hstsAltSvcCacheConfig()
    const noexcept
{
    Q_D(const QCNetworkAccessManager);
    return d->hstsAltSvcCacheConfig;
}

} // namespace QCurl
