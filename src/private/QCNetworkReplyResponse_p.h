/**
 * @file
 * @brief 集中判断目标响应归属、保存普通字段与有界原始字节。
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
#include <curl/curl.h>
#include <optional>

namespace QCurl::Internal {

/** @brief 下载消费者允许的交付范围；不改变普通 Reply 的消费规则。 */
enum class ReplyDeliveryConstraint { Unrestricted, RejectRedirects, RejectRedirectsAndErrors };

/** @brief 最终响应头到达时刻及从本次请求发送前起算的单调延迟。 */
struct ReplyResponseTiming
{
    QDateTime responseTime;
    qint64 responseDelayMs = 0;
};

/** @brief 保存单次 attempt；raw 流只保留一份，字段索引只属于当前普通段。 */
class Q_DECL_HIDDEN QCReplyResponse
{
public:
    /// 每 attempt 的原始头硬限为 8 MiB；整块追加前拒绝超限。
    [[nodiscard]] bool appendHeaders(QByteArrayView bytes, CURL *handle = nullptr);
    void collectExchangeTiming(bool enabled);
    /// 原生 PREREQ 确认目标请求即将发出；CONNECT/TLS 此时已经完成。
    void beginExchange(bool followRedirects = false);
    /// 跟随事实在外部通知前失效中间段，查询本身只读已保存的快照。
    void observeNativeFollow(CURL *handle);
    /// 原生 debug 与 header 逐条配对；只记尚未交付的记录数，不保存诊断载荷。
    void observeNativeHeader();
    void confirmBodyResponse();
    /// 仅真实 DONE 确认缺末空行的成功段，实际跟随后无新段时失效旧建议。
    void completeNativeHeaders(CURL *handle, CURLcode result);
    [[nodiscard]] bool needsExchangeTiming() const { return m_collectTiming; }
    [[nodiscard]] std::optional<ReplyResponseTiming> exchangeTiming() const { return m_timing; }
    void parseHeaders();
    [[nodiscard]] bool appendBody(QByteArrayView bytes);
    [[nodiscard]] QByteArray takeAvailableBody();
    void beginCacheCollection(qint64 limit);
    void releaseCacheCandidate();
    void resetForAttempt();
    void commitStatus(int status);
    void applyReplayHeaders(int status,
                            const QMap<QByteArray, QByteArray> &headers,
                            const std::optional<QByteArray> &rawHeaders);
    void applyResponseHeaders(int status,
                              const QByteArray &headers,
                              bool preserveNetworkRetryAfter = false);
    [[nodiscard]] bool applyCachedBody(const QByteArray &body, bool replace);
    void setDeliveryConstraint(ReplyDeliveryConstraint constraint);
    [[nodiscard]] bool targetResponseConfirmed() const noexcept { return m_targetConfirmed; }
    [[nodiscard]] bool deliveryAllowed() const noexcept;
    [[nodiscard]] bool requiresBoundedRetention() const noexcept;
    [[nodiscard]] int status() const noexcept { return m_status; }
    [[nodiscard]] QByteArray rawHeaderData() const { return m_headerData; }
    [[nodiscard]] QList<RawHeaderPair> rawHeaders() const { return m_finalHeaders; }
    [[nodiscard]] QByteArray rawHeader(const QByteArray &name) const;
    [[nodiscard]] bool hasRawHeader(const QByteArray &name) const;
    [[nodiscard]] qint64 ordinaryHeaderBytes() const noexcept { return m_ordinaryHeaderBytes; }
    [[nodiscard]] qint64 cumulativeOrdinaryHeaderBytes() const noexcept
    {
        return m_cumulativeOrdinaryHeaderBytes;
    }
    [[nodiscard]] qint64 bytesAvailable() const noexcept { return m_bodyBuffer.byteAmount(); }
    [[nodiscard]] bool bodyDelivered() const noexcept { return m_bodyDelivered; }
    [[nodiscard]] bool cacheCandidateComplete() const noexcept { return m_cacheLimit >= 0; }
    [[nodiscard]] QByteArray cacheCandidate() const { return m_cacheBody; }
    [[nodiscard]] qint64 retainedCacheBodyBytes() const noexcept { return m_cacheBody.size(); }
    [[nodiscard]] bool rangeAlreadyComplete(qint64 existingSize) const;
    [[nodiscard]] std::optional<std::chrono::milliseconds> finalResponseRetryAfter() const
    {
        return m_targetConfirmed ? m_retryAfterDelay : std::nullopt;
    }

private:
    void resetHeaderBlock();
    void observeHeaderLine(QByteArrayView line, CURL *handle);
    void beginHeaderBlock(QByteArrayView line, CURL *handle);
    void appendOrdinaryField(QByteArrayView line);
    void confirmHeaderBlock(bool finalAttempt = false);
    void observeRetryAfterField(const RawHeaderPair &field, bool continuation);
    bool m_collectTiming      = false;
    bool m_requestPending     = false;
    bool m_headerBlockOpen    = false;
    bool m_ordinaryBlock      = false;
    bool m_targetConfirmed    = false;
    bool m_retryAfterSeen     = false;
    bool m_followRedirects    = false;
    bool m_nativeHeaderBlock  = false;
    long m_blockRedirectCount = 0;
    std::optional<std::time_t> m_retryAfterReceivedAt;
    std::optional<std::chrono::milliseconds> m_retryAfterDelay;
    QElapsedTimer m_exchangeClock;
    std::optional<ReplyResponseTiming> m_timing;
    QCByteDataBuffer m_bodyBuffer;
    QByteArray m_cacheBody;
    qint64 m_cacheLimit = -1;
    QByteArray m_headerData;
    qsizetype m_pendingNativeHeaders       = 0;
    qsizetype m_nextHeaderOffset           = 0;
    qint64 m_ordinaryHeaderBytes           = 0;
    qint64 m_cumulativeOrdinaryHeaderBytes = 0;
    QList<RawHeaderPair> m_finalHeaders;
    QMap<QByteArray, QByteArray> m_finalHeaderMap;
    int m_status                                 = 0;
    bool m_authoritativeStatus                   = false;
    bool m_bodyDelivered                         = false;
    ReplyDeliveryConstraint m_deliveryConstraint = ReplyDeliveryConstraint::Unrestricted;
};

} // namespace QCurl::Internal

#endif // QCNETWORKREPLYRESPONSE_P_H
