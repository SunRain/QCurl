#include "QCWebSocketReconnectPolicy.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

#include <QSharedData>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace QCurl {

namespace {

constexpr int kNoRetries            = 0;
constexpr int kStandardMaxRetries   = 3;
constexpr int kAggressiveMaxRetries = 10;
constexpr std::chrono::milliseconds kDefaultInitialDelay{1000};
constexpr std::chrono::milliseconds kAggressiveInitialDelay{500};
constexpr double kDefaultBackoffMultiplier    = 2.0;
constexpr double kAggressiveBackoffMultiplier = 1.5;
constexpr std::chrono::milliseconds kDefaultMaxDelay{30000};
constexpr std::chrono::milliseconds kAggressiveMaxDelay{60000};
constexpr std::chrono::milliseconds kMaxTimerDelay{std::numeric_limits<int>::max()};

} // namespace

/// WebSocket 重连策略的共享负载；不保存 socket 运行时状态。
class QCWebSocketReconnectPolicyData : public QSharedData
{
public:
    int maxRetries                         = kNoRetries;
    std::chrono::milliseconds initialDelay = kDefaultInitialDelay;
    double backoffMultiplier               = kDefaultBackoffMultiplier;
    std::chrono::milliseconds maxDelay     = kDefaultMaxDelay;
    QCWebSocketReconnectPolicy::CloseCodeSet retriableCloseCodes{
        QCWebSocket::CloseCode::GoingAway,
        QCWebSocket::CloseCode::AbnormalClosure,
        QCWebSocket::CloseCode::InternalError,
    };
};

QCWebSocketReconnectPolicy::QCWebSocketReconnectPolicy()
    : d(new QCWebSocketReconnectPolicyData)
{}

QCWebSocketReconnectPolicy::QCWebSocketReconnectPolicy(
    const QCWebSocketReconnectPolicy &other) = default;

QCWebSocketReconnectPolicy::QCWebSocketReconnectPolicy(QCWebSocketReconnectPolicy &&other) noexcept
{
    d.swap(other.d);
}

QCWebSocketReconnectPolicy::~QCWebSocketReconnectPolicy() = default;

QCWebSocketReconnectPolicy &QCWebSocketReconnectPolicy::operator=(
    const QCWebSocketReconnectPolicy &other) = default;

QCWebSocketReconnectPolicy &QCWebSocketReconnectPolicy::operator=(
    QCWebSocketReconnectPolicy &&other) noexcept
{
    QCWebSocketReconnectPolicy moved(std::move(other));
    swap(moved);
    return *this;
}

void QCWebSocketReconnectPolicy::swap(QCWebSocketReconnectPolicy &other) noexcept
{
    d.swap(other.d);
}

int QCWebSocketReconnectPolicy::maxRetries() const noexcept
{
    return d->maxRetries;
}

QCWebSocketReconnectPolicy::UpdateResult QCWebSocketReconnectPolicy::setMaxRetries(int maxRetries)
{
    if (maxRetries < 0) {
        return UpdateResult::InvalidArgument;
    }
    d->maxRetries = maxRetries;
    return UpdateResult::Applied;
}

std::chrono::milliseconds QCWebSocketReconnectPolicy::initialDelay() const noexcept
{
    return d->initialDelay;
}

QCWebSocketReconnectPolicy::UpdateResult QCWebSocketReconnectPolicy::setInitialDelay(
    std::chrono::milliseconds delay)
{
    if (delay.count() < 0 || delay > kMaxTimerDelay) {
        return UpdateResult::InvalidArgument;
    }
    d->initialDelay = delay;
    return UpdateResult::Applied;
}

double QCWebSocketReconnectPolicy::backoffMultiplier() const noexcept
{
    return d->backoffMultiplier;
}

QCWebSocketReconnectPolicy::UpdateResult QCWebSocketReconnectPolicy::setBackoffMultiplier(
    double multiplier)
{
    if (!std::isfinite(multiplier) || multiplier < 0) {
        return UpdateResult::InvalidArgument;
    }
    d->backoffMultiplier = multiplier;
    return UpdateResult::Applied;
}

std::chrono::milliseconds QCWebSocketReconnectPolicy::maxDelay() const noexcept
{
    return d->maxDelay;
}

QCWebSocketReconnectPolicy::UpdateResult QCWebSocketReconnectPolicy::setMaxDelay(
    std::chrono::milliseconds delay)
{
    if (delay.count() < 0 || delay > kMaxTimerDelay) {
        return UpdateResult::InvalidArgument;
    }
    d->maxDelay = delay;
    return UpdateResult::Applied;
}

QCWebSocketReconnectPolicy::CloseCodeSet QCWebSocketReconnectPolicy::retriableCloseCodes() const
{
    return d->retriableCloseCodes;
}

void QCWebSocketReconnectPolicy::setRetriableCloseCodes(const CloseCodeSet &closeCodes)
{
    d->retriableCloseCodes = closeCodes;
}

bool QCWebSocketReconnectPolicy::shouldRetry(QCWebSocket::CloseCode closeCode,
                                             int attemptCount) const
{
    if (attemptCount <= 0 || attemptCount > d->maxRetries) {
        return false;
    }

    return d->retriableCloseCodes.contains(closeCode);
}

std::chrono::milliseconds QCWebSocketReconnectPolicy::delayForAttempt(int attemptCount) const
{
    if (attemptCount <= 0 || d->initialDelay.count() == 0 || d->maxDelay.count() == 0) {
        return std::chrono::milliseconds::zero();
    }
    if (attemptCount == 1) {
        return std::min(d->initialDelay, d->maxDelay);
    }
    const double delay = d->initialDelay.count() * std::pow(d->backoffMultiplier, attemptCount - 1);
    const double bounded = std::min(delay, static_cast<double>(d->maxDelay.count()));
    return std::chrono::milliseconds(static_cast<int>(bounded));
}

QCWebSocketReconnectPolicy QCWebSocketReconnectPolicy::noReconnect()
{
    return {};
}

QCWebSocketReconnectPolicy QCWebSocketReconnectPolicy::standardReconnect()
{
    QCWebSocketReconnectPolicy policy;
    policy.d->maxRetries = kStandardMaxRetries;
    return policy;
}

QCWebSocketReconnectPolicy QCWebSocketReconnectPolicy::aggressiveReconnect()
{
    QCWebSocketReconnectPolicy policy;
    policy.d->maxRetries        = kAggressiveMaxRetries;
    policy.d->initialDelay      = kAggressiveInitialDelay;
    policy.d->backoffMultiplier = kAggressiveBackoffMultiplier;
    policy.d->maxDelay          = kAggressiveMaxDelay;
    return policy;
}

} // namespace QCurl

#endif // QCURL_WEBSOCKET_SUPPORT
