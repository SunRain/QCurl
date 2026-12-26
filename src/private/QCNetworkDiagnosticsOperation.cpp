#include "QCNetworkCancelToken.h"
#include "private/QCNetworkDiagnosticKeys_p.h"
#include "private/QCNetworkDiagnosticsOperation_p.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QPointer>
#include <QThread>

#include <limits>
#include <utility>

namespace QCurl::Internal {

DiagnosticsOperation::DiagnosticsOperation(QString operationName,
                                           QString target,
                                           int timeoutMs,
                                           QCNetworkCancelToken *cancelToken)
    : m_operationName(std::move(operationName))
    , m_target(std::move(target))
{
    m_promise.start();
    m_elapsed.start();

    m_deadline.setSingleShot(true);
    QObject::connect(&m_deadline, &QTimer::timeout, this, [this]() { timeout(); });
    m_deadline.start(timeoutMs);

    QObject::connect(&m_cancelWatcher, &QFutureWatcher<DiagResult>::canceled, this, [this]() {
        cancel();
    });
    m_cancelWatcher.setFuture(m_promise.future());

    // finished 在所属线程发射；此时只处理延迟删除，不能排队等待取消。
    QObject::connect(thread(), &QThread::finished, this, &DiagnosticsOperation::cancel);
    if (auto *application = QCoreApplication::instance()) {
        QObject::connect(application,
                         &QCoreApplication::aboutToQuit,
                         this,
                         &DiagnosticsOperation::cancel);
    }

    if (cancelToken) {
        QObject::connect(cancelToken, &QCNetworkCancelToken::cancelled, this, [this]() {
            cancel();
        });
        QObject::connect(cancelToken, &QObject::destroyed, this, [this]() { cancel(); });
        if (cancelToken->isCancelled()) {
            QTimer::singleShot(0, this, [this]() { cancel(); });
        }
    }
}

DiagnosticsOperation::~DiagnosticsOperation()
{
    if (!m_finished) {
        m_finished = true;
        m_stopping = true;
        m_deadline.stop();
        const auto cancelHandler = std::exchange(m_cancelHandler, {});
        if (cancelHandler) {
            cancelHandler();
        }
        DiagResult result;
        result.setSuccess(false);
        result.setSummary(
            QStringLiteral("%1 owner was destroyed: %2").arg(m_operationName, m_target));
        result.setErrorString(QStringLiteral("OwnerDestroyed"));
        result.setDetail(QCurl::Internal::diagnostickeys::target(), m_target);
        result.setDetail(QStringLiteral("ownerDestroyed"), true);
        result.setDurationMs(m_elapsed.elapsed());
        result.setTimestamp(QDateTime::currentDateTime());
        m_promise.addResult(std::move(result));
        m_promise.finish();
    }
}

QFuture<DiagResult> DiagnosticsOperation::future() const
{
    return m_promise.future();
}

qint64 DiagnosticsOperation::elapsedMs() const
{
    return m_elapsed.elapsed();
}

bool DiagnosticsOperation::isFinished() const noexcept
{
    return m_finished || m_stopping;
}

void DiagnosticsOperation::setCancelHandler(std::function<void()> handler)
{
    m_cancelHandler = std::move(handler);
}

void DiagnosticsOperation::setTimeoutHandler(std::function<void()> handler)
{
    m_timeoutHandler = std::move(handler);
}

void DiagnosticsOperation::finish(DiagResult result)
{
    if (m_finished) {
        return;
    }

    m_finished = true;
    m_stopping = false;
    m_deadline.stop();
    result.setDurationMs(m_elapsed.elapsed());
    if (!result.timestamp().isValid()) {
        result.setTimestamp(QDateTime::currentDateTime());
    }
    m_promise.addResult(std::move(result));
    m_promise.finish();
    deleteLater();
}

void DiagnosticsOperation::fail(const QString &summary, const QString &errorString)
{
    DiagResult result;
    result.setSuccess(false);
    result.setSummary(summary);
    result.setErrorString(errorString);
    result.setDetail(QCurl::Internal::diagnostickeys::target(), m_target);
    finish(std::move(result));
}

void DiagnosticsOperation::cancel()
{
    if (isFinished()) {
        return;
    }
    m_stopping = true;
    const QPointer<DiagnosticsOperation> guard(this);
    // 回调可同步销毁操作；先移出以免析构再次调用或销毁正在执行的函数对象。
    const auto cancelHandler = std::exchange(m_cancelHandler, {});
    if (cancelHandler) {
        cancelHandler();
    }
    if (!guard || m_finished) {
        return;
    }

    DiagResult result;
    result.setSuccess(false);
    result.setSummary(QStringLiteral("%1 cancelled: %2").arg(m_operationName, m_target));
    result.setErrorString(QStringLiteral("Cancelled"));
    result.setDetail(QCurl::Internal::diagnostickeys::target(), m_target);
    result.setDetail(QStringLiteral("cancelled"), true);
    finish(std::move(result));
}

void DiagnosticsOperation::timeout()
{
    if (isFinished()) {
        return;
    }
    m_stopping = true;
    const QPointer<DiagnosticsOperation> guard(this);
    const auto stopHandler = m_timeoutHandler ? std::exchange(m_timeoutHandler, {})
                                              : std::exchange(m_cancelHandler, {});
    if (stopHandler) {
        stopHandler();
    }
    if (!guard || m_finished) {
        return;
    }

    DiagResult result;
    result.setSuccess(false);
    result.setSummary(QStringLiteral("%1 timed out: %2").arg(m_operationName, m_target));
    result.setErrorString(QStringLiteral("Timeout"));
    result.setDetail(QCurl::Internal::diagnostickeys::target(), m_target);
    result.setDetail(QStringLiteral("timedOut"), true);
    finish(std::move(result));
}

QFuture<DiagResult> finishedDiagnosticsFuture(DiagResult result)
{
    QPromise<DiagResult> promise;
    promise.start();
    promise.addResult(std::move(result));
    promise.finish();
    return promise.future();
}

QFuture<DiagResult> dispatchFailure(const QString &operation, const QString &target)
{
    DiagResult result;
    result.setSuccess(false);
    result.setSummary(QStringLiteral("Cannot dispatch %1: %2").arg(operation, target));
    result.setErrorString(QStringLiteral("DispatchFailed"));
    result.setDetail(diagnostickeys::target(), target);
    return finishedDiagnosticsFuture(std::move(result));
}

int diagnosticsTimeoutMs(const QCNetworkDiagnosticsOptions &options)
{
    const auto timeout = options.timeout().count();
    return static_cast<int>(std::min<qint64>(timeout, std::numeric_limits<int>::max()));
}

QVariantMap diagResultToVariantMap(const DiagResult &result)
{
    QVariantMap map = result.details();
    map.insert(QStringLiteral("success"), result.success());
    map.insert(QStringLiteral("summary"), result.summary());
    map.insert(QStringLiteral("durationMs"), result.durationMs());
    if (!result.errorString().isEmpty()) {
        map.insert(QCurl::Internal::diagnostickeys::errorString(), result.errorString());
    }
    return map;
}

} // namespace QCurl::Internal
