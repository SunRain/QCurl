#ifndef QCNETWORKDIAGNOSTICSOPERATION_P_H
#define QCNETWORKDIAGNOSTICSOPERATION_P_H

#include "QCNetworkDiagnostics.h"

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QPromise>
#include <QTimer>

#include <functional>

class QHostInfo;
class QProcess;

namespace QCurl {

class QCNetworkCancelToken;

namespace Internal {

class DiagnosticsOperation final : public QObject
{
    Q_OBJECT

public:
    /** 创建恰好一次完成状态；令牌取消或析构、所属线程结束及应用退出均取消操作。 */
    DiagnosticsOperation(QString operationName,
                         QString target,
                         int timeoutMs,
                         QCNetworkCancelToken *cancelToken);
    /** 未完成析构时停止底层资源，并交付带时间戳的 OwnerDestroyed 结果。 */
    ~DiagnosticsOperation() override;

    /** 返回与当前操作共享状态的 Future。 */
    [[nodiscard]] QFuture<DiagResult> future() const;
    /** 返回操作启动后的经过时间。 */
    [[nodiscard]] qint64 elapsedMs() const;
    /** 返回操作是否已经完成或正在停止。 */
    [[nodiscard]] bool isFinished() const noexcept;

    /** 设置至多执行一次的资源取消回调；允许重入或同步销毁操作。 */
    void setCancelHandler(std::function<void()> handler);
    /** 设置 deadline 停止回调；允许重入或同步销毁，未设置时消费取消回调。 */
    void setTimeoutHandler(std::function<void()> handler);
    /** 以一个结构化结果完成操作。 */
    void finish(DiagResult result);
    /** 构造失败结果并完成操作。 */
    void fail(const QString &summary, const QString &errorString);
    /** 终止底层资源，并以结构化取消结果完成操作。 */
    void cancel();

private:
    Q_DISABLE_COPY_MOVE(DiagnosticsOperation)

    void timeout();

    QString m_operationName;
    QString m_target;
    QPromise<DiagResult> m_promise;
    QElapsedTimer m_elapsed;
    QTimer m_deadline;
    QFutureWatcher<DiagResult> m_cancelWatcher;
    std::function<void()> m_cancelHandler;
    std::function<void()> m_timeoutHandler;
    bool m_finished = false;
    bool m_stopping = false;
};

/** 创建已完成的 Diagnostics Future。 */
[[nodiscard]] QFuture<DiagResult> finishedDiagnosticsFuture(DiagResult result);
/** 返回含目标信息的已完成调度失败结果，不启动底层诊断资源。 */
[[nodiscard]] QFuture<DiagResult> dispatchFailure(const QString &operation, const QString &target);
/** 将公共 chrono timeout 饱和转换为 Qt timer 使用的毫秒值。 */
[[nodiscard]] int diagnosticsTimeoutMs(const QCNetworkDiagnosticsOptions &options);

[[nodiscard]] Q_DECL_HIDDEN DiagResult dnsLookupResult(const QString &target,
                                                       const QHostInfo &info,
                                                       bool reverse);

/** 将子步骤结果转换为综合诊断 details。 */
[[nodiscard]] QVariantMap diagResultToVariantMap(const DiagResult &result);

#ifdef QCURL_ENABLE_TEST_HOOKS
/** 返回真实诊断进程对象的存活数量，用于验证关闭后的最终释放。 */
[[nodiscard]] int activeDiagnosticsProcessesForTest() noexcept;
/** 仅用于隔离进程测试：在收割线程接管后暂停，验证 owner 取消不等待收割。 */
void setDiagnosticsProcessReaperHookForTest(void (*hook)()) noexcept;
/** 仅用于隔离进程测试：在 start 返回后、投递事件前观察并取消 Starting 进程。 */
void setDiagnosticsProcessStartHookForTest(void (*hook)(QProcess *)) noexcept;
#endif

} // namespace Internal
} // namespace QCurl

#endif // QCNETWORKDIAGNOSTICSOPERATION_P_H
