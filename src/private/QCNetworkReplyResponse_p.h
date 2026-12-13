/**
 * @file
 * @brief 声明响应头、消费缓冲和有界缓存候选的行为接口。
 */

#ifndef QCNETWORKREPLYRESPONSE_P_H
#define QCNETWORKREPLYRESPONSE_P_H

#include "QCNetworkReply.h"
#include "qbytedata_p.h"

#include <QByteArrayView>
#include <QDateTime>
#include <QElapsedTimer>
#include <QMap>

#include <chrono>
#include <ctime>
#include <optional>

namespace QCurl::Internal {

/** @brief 最终响应头到达时刻及从本次请求发送前起算的单调延迟。 */
struct ReplyResponseTiming
{
    QDateTime responseTime;
    qint64 responseDelayMs = 0;
};

/**
 * @brief 统一持有当前 attempt 的响应和已交付事实。
 *
 * 消费缓冲与缓存候选相互独立；原生 completion 的权威状态不被 CONNECT 头重解析覆盖。
 */
class Q_DECL_HIDDEN QCReplyResponse
{
public:
    /// 累计响应头最多保留 1 MiB；超限返回 false，保持已接收数据不变。
    [[nodiscard]] bool appendHeaders(QByteArrayView bytes);
    /// 仅缓存网络请求收集交换时序，CONNECT 头早于 beginExchange。
    void collectExchangeTiming(bool enabled);
    void beginExchange();
    [[nodiscard]] bool needsExchangeTiming() const { return m_collectTiming; }
    [[nodiscard]] std::optional<ReplyResponseTiming> exchangeTiming() const { return m_timing; }
    void parseHeaders();
    void appendBody(QByteArrayView bytes);
    /// 消费现有数据并记录非空交付，不触碰独立的缓存候选。
    [[nodiscard]] QByteArray takeAvailableBody();
    /// 负上限禁用收集；达到容量后仍可继续接收，超限立即释放候选。
    void beginCacheCollection(qint64 limit);
    void releaseCacheCandidate();
    void resetForAttempt();
    /// 提交 completion 或回放的权威 status，后续头解析不得覆盖，包括 status=0。
    void commitStatus(int status);
    void applyReplayHeaders(int status,
                            const QMap<QByteArray, QByteArray> &headers,
                            const std::optional<QByteArray> &rawHeaders);
    void applyResponseHeaders(int status, const QByteArray &headers);
    /// 按回放检查点追加或替换消费数据；候选内容替换，但不重新开启收集资格。
    void applyCachedBody(const QByteArray &body, bool replace);

    [[nodiscard]] int status() const noexcept { return m_status; }
    [[nodiscard]] QByteArray rawHeaderData() const { return m_headerData; }
    [[nodiscard]] QList<RawHeaderPair> rawHeaders() const { return m_finalHeaders; }
    [[nodiscard]] QByteArray rawHeader(const QByteArray &name) const;
    [[nodiscard]] bool hasRawHeader(const QByteArray &name) const;
    [[nodiscard]] QMap<QByteArray, QByteArray> parsedResponseHeaders() const;
    [[nodiscard]] qint64 bytesAvailable() const noexcept { return m_bodyBuffer.byteAmount(); }
    [[nodiscard]] bool bodyDelivered() const noexcept { return m_bodyDelivered; }
    [[nodiscard]] bool cacheCandidateComplete() const noexcept { return m_cacheLimit >= 0; }
    [[nodiscard]] QByteArray cacheCandidate() const { return m_cacheBody; }
    [[nodiscard]] qint64 retainedCacheBodyBytes() const noexcept { return m_cacheBody.size(); }
    [[nodiscard]] bool rangeAlreadyComplete(qint64 existingSize) const;
    /// 以本次查询时钟解释最终块；不存在或无效的 Retry-After 返回 nullopt。
    [[nodiscard]] std::optional<std::chrono::milliseconds> retryAfterDelay(std::time_t now) const;

private:
    void observeHeaderTiming(QByteArrayView bytes);
    bool m_collectTiming    = false;
    bool m_headerBlockOpen  = false;
    int m_headerBlockStatus = 0;
    QElapsedTimer m_exchangeClock;
    std::optional<ReplyResponseTiming> m_timing;
    QCByteDataBuffer m_bodyBuffer;
    QByteArray m_cacheBody;
    qint64 m_cacheLimit = -1;
    QByteArray m_headerData;
    QList<RawHeaderPair> m_finalHeaders;
    QMap<QByteArray, QByteArray> m_finalHeaderMap;
    int m_status               = 0;
    bool m_authoritativeStatus = false;
    bool m_bodyDelivered       = false;
};

} // namespace QCurl::Internal

#endif // QCNETWORKREPLYRESPONSE_P_H
