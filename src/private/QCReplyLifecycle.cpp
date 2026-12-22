/**
 * @file
 * @brief 实现请求 phase、跨重试计时与进度事实。
 */

#include "private/QCReplyLifecycle_p.h"

#include <limits>

namespace QCurl::Internal {

bool QCReplyLifecycle::isTerminal() const noexcept
{
    return m_state == ReplyState::Finished || m_state == ReplyState::Error
           || m_state == ReplyState::Cancelled;
}

bool QCReplyLifecycle::transition(ReplyState state)
{
    if (m_state == state || isTerminal()) {
        return false;
    }
    m_state = state;
    if (state == ReplyState::Running && !m_clock.isValid()) {
        m_clock.start();
    }
    if (isTerminal() && m_clock.isValid() && m_durationMs < 0) {
        m_durationMs = m_clock.elapsed();
    }
    return true;
}

void QCReplyLifecycle::resetForRetry()
{
    if (isTerminal()) {
        return;
    }
    m_state = ReplyState::Idle;
    m_error = NetworkError::NoError;
    m_errorMessage.clear();
    m_receiveIdleTimeout    = false;
    m_responseLimitExceeded = false;
    clearNativeDiagnostic();
    resetReplayObservations();
}

void QCReplyLifecycle::resetReplayObservations()
{
    if (isTerminal()) {
        return;
    }
    m_bytesDownloaded  = 0;
    m_bodyNetworkBytes = 0;
    m_bytesUploaded    = 0;
    m_downloadTotal    = -1;
    m_uploadTotal      = -1;
}

void QCReplyLifecycle::recordError(NetworkError error,
                                   const QString &message,
                                   bool receiveIdleTimeout)
{
    if (!isTerminal()) {
        m_error                 = error;
        m_errorMessage          = message;
        m_receiveIdleTimeout    = error == NetworkError::ConnectionTimeout && receiveIdleTimeout;
        m_responseLimitExceeded = false;
    }
}

void QCReplyLifecycle::recordResponseLimit(int confirmedStatus, const QString &detail)
{
    if (isTerminal() || m_error != NetworkError::NoError) {
        return;
    }
    const bool httpError = confirmedStatus >= 400;
    recordError(httpError ? fromHttpCode(confirmedStatus) : NetworkError::BodyTooLarge,
                httpError ? QStringLiteral("HTTP error %1；%2").arg(confirmedStatus).arg(detail)
                          : detail);
    m_responseLimitExceeded = true;
}

void QCReplyLifecycle::observeNativeResult(CURLcode code)
{
    if (!isTerminal()) {
        m_nativeCode = static_cast<int>(code);
    }
}

void QCReplyLifecycle::clearNativeDiagnostic()
{
    if (!isTerminal()) {
        m_nativeCode.reset();
    }
}

void QCReplyLifecycle::acceptCachedResult()
{
    recordError(NetworkError::NoError, {});
}

void QCReplyLifecycle::cancelSilently()
{
    recordError(NetworkError::OperationCancelled,
                QCurl::errorString(NetworkError::OperationCancelled));
    static_cast<void>(transition(ReplyState::Cancelled));
}

std::optional<int> QCReplyLifecycle::diagnosticCurlCode() const noexcept
{
    return isTerminal() ? m_nativeCode : std::nullopt;
}

qint64 QCReplyLifecycle::elapsedMs() const noexcept
{
    return m_durationMs >= 0 ? m_durationMs : (m_clock.isValid() ? m_clock.elapsed() : 0);
}

void QCReplyLifecycle::observeNetworkProgress(qint64 downloadTotal,
                                              qint64 downloaded,
                                              qint64 uploadTotal,
                                              qint64 uploaded)
{
    if (!isTerminal()) {
        m_downloadTotal   = downloadTotal;
        m_bytesDownloaded = qMax(downloaded, m_bodyNetworkBytes);
        m_uploadTotal     = uploadTotal;
        m_bytesUploaded   = uploaded;
    }
}

void QCReplyLifecycle::observeTransferBytes(qint64 downloaded)
{
    if (!isTerminal() && downloaded >= 0) {
        m_bytesDownloaded = qMax(m_bytesDownloaded, downloaded);
    }
}

void QCReplyLifecycle::observeBodyChunk(qint64 bytes, bool countAsNetworkBytes)
{
    if (!isTerminal() && countAsNetworkBytes && bytes > 0) {
        if (bytes > std::numeric_limits<qint64>::max() - m_bodyNetworkBytes) {
            m_bodyNetworkBytes = std::numeric_limits<qint64>::max();
        } else {
            m_bodyNetworkBytes += bytes;
        }
        m_bytesDownloaded = qMax(m_bytesDownloaded, m_bodyNetworkBytes);
    }
}

void QCReplyLifecycle::beginReplay(qint64 total)
{
    if (!isTerminal()) {
        m_downloadTotal    = total;
        m_bytesDownloaded  = 0;
        m_bodyNetworkBytes = 0;
    }
}

void QCReplyLifecycle::observeReplayedBody(qint64 bytes)
{
    if (!isTerminal()) {
        m_bytesDownloaded = bytes;
    }
}

void QCReplyLifecycle::appendWarnings(const QStringList &warnings)
{
    m_warnings.append(warnings);
}

} // namespace QCurl::Internal
