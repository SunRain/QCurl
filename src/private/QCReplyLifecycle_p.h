/**
 * @file
 * @brief 集中管理请求生命周期、结果诊断、计时及公开观察事实。
 */

#ifndef QCREPLYLIFECYCLE_P_H
#define QCREPLYLIFECYCLE_P_H

#include "QCNetworkError.h"
#include "QCNetworkReply.h"

#include <QElapsedTimer>
#include <QStringList>

#include <curl/curl.h>
#include <optional>

namespace QCurl::Internal {

/** @brief 当前 attempt 的错误分类结果；NoError 表示允许提交成功终态。 */
struct ReplyAttemptErrorInfo
{
    NetworkError error = NetworkError::NoError;
    QString message;
    bool receiveIdleTimeout = false;
};

/**
 * @brief 不发布 Qt 信号的请求级生命周期。
 *
 * 显式重试重置保留首次 Running 起算的时钟和累积 warning；普通转换不能离开终态。
 */
class Q_DECL_HIDDEN QCReplyLifecycle
{
public:
    /// 前置协作完成后提交状态；重复转换或已到终态时返回 false。
    [[nodiscard]] bool transition(ReplyState state);
    /// 清当前 attempt，不重启请求时钟，也不清除已累积的 warnings。
    void resetForRetry();
    /// 回放初始化只清进度，不改变当前 phase、错误或已取得的原生事实。
    void resetReplayObservations();
    void recordError(NetworkError error, const QString &message, bool receiveIdleTimeout = false);
    /// 预算拒写保留已确认的 HTTP 错误；最终原生失败仍按真实来源裁决。
    void recordResponseLimit(int confirmedStatus, const QString &detail);
    /// 仅真实 CURLMSG_DONE 可以写入；内部 detach 控制码不属于原生结果。
    void observeNativeResult(CURLcode code);
    void clearNativeDiagnostic();
    void acceptCachedResult();
    void cancelSilently();

    /// 保留独立记录的实际原生码，按来源错误、空闲到期与传输/HTTP 结果分类。
    [[nodiscard]] ReplyAttemptErrorInfo classifyNetworkResult(
        CURLcode code,
        int httpStatus,
        const std::optional<ReplyAttemptErrorInfo> &sourceFailure,
        bool sourcePresent,
        bool rangeSatisfied,
        bool receiveIdleExpired = false) const;
    /// 回放不具有原生诊断；显式错误优先于 HTTP status，来源错误优先于两者。
    [[nodiscard]] ReplyAttemptErrorInfo classifyMockResult(
        bool explicitError,
        NetworkError error,
        int httpStatus,
        const std::optional<ReplyAttemptErrorInfo> &sourceFailure,
        bool receiveIdleExpired = false);

    void observeNetworkProgress(qint64 downloadTotal,
                                qint64 downloaded,
                                qint64 uploadTotal,
                                qint64 uploaded);
    void observeTransferBytes(qint64 downloaded);
    void observeBodyChunk(qint64 bytes, bool countAsNetworkBytes = true);
    void beginReplay(qint64 total);
    void observeReplayedBody(qint64 bytes);
    void appendWarnings(const QStringList &warnings);

    [[nodiscard]] ReplyState state() const noexcept { return m_state; }
    [[nodiscard]] bool isTerminal() const noexcept;
    [[nodiscard]] NetworkError error() const noexcept { return m_error; }
    [[nodiscard]] QString errorMessage() const { return m_errorMessage; }
    [[nodiscard]] std::optional<int> diagnosticCurlCode() const noexcept;
    [[nodiscard]] bool isReceiveIdleTimeout() const noexcept
    {
        return isTerminal() && m_receiveIdleTimeout;
    }
    [[nodiscard]] qint64 durationMs() const noexcept { return m_durationMs; }
    [[nodiscard]] qint64 elapsedMs() const noexcept;
    [[nodiscard]] qint64 bytesDownloaded() const noexcept { return m_bytesDownloaded; }
    [[nodiscard]] qint64 bytesUploaded() const noexcept { return m_bytesUploaded; }
    [[nodiscard]] qint64 downloadTotal() const noexcept { return m_downloadTotal; }
    [[nodiscard]] qint64 uploadTotal() const noexcept { return m_uploadTotal; }
    [[nodiscard]] QStringList warnings() const { return m_warnings; }

private:
    ReplyState m_state   = ReplyState::Idle;
    NetworkError m_error = NetworkError::NoError;
    QString m_errorMessage;
    std::optional<int> m_nativeCode;
    bool m_receiveIdleTimeout    = false;
    bool m_responseLimitExceeded = false;
    qint64 m_durationMs          = -1;
    QElapsedTimer m_clock;
    qint64 m_bytesDownloaded  = 0;
    qint64 m_bodyNetworkBytes = 0;
    qint64 m_bytesUploaded    = 0;
    qint64 m_downloadTotal    = -1;
    qint64 m_uploadTotal      = -1;
    QStringList m_warnings;
};

} // namespace QCurl::Internal

#endif // QCREPLYLIFECYCLE_P_H
