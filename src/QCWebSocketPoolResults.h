/**
 * @file
 * @brief 声明 WebSocket 连接池异步结果值类型。
 */

#ifndef QCWEBSOCKETPOOLRESULTS_H
#define QCWEBSOCKETPOOLRESULTS_H

#include "QCGlobal.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

#include <QSharedDataPointer>
#include <QString>
#include <QtGlobal>

namespace QCurl {

class QCWebSocketAcquireResultData;
class QCWebSocketPreWarmResultData;

/**
 * @brief 单次 acquire() 的纯值异步完成结果。
 *
 * 成功结果只保存不透明 lease id，不保存、判空或解引用任何 QObject 指针。
 * 该值可在任意线程复制、读取和销毁；连接对象只能由连接池在 owner thread
 * 通过 lease id 解析。由原签发池的 resolveLease() 和 release() 检查 lease 的归属和有效性。
 *
 * @note 错误生命周期：结果构造后不再变化。成功时 `error()` 为空；失败时 `status()`
 * 是权威分类，错误文本只用于诊断。preWarm 结果遵循相同合同。
 * 库自产诊断使用固定英文；failure() 显式传入的文本和底层连接错误不做语言改写。
 */
class QCURL_OTHER_EXTRAS_EXPORT QCWebSocketAcquireResult
{
public:
    using LeaseId = quint64;

    enum class Status {
        Success,
        WrongThread,
        PoolLimitReached,
        ConnectionFailed,
        PoolDestroyed,
        Cancelled,
    };

    QCWebSocketAcquireResult();
    QCWebSocketAcquireResult(const QCWebSocketAcquireResult &other);
    /// 移动完成结果；源对象可析构或重新赋值。
    QCWebSocketAcquireResult(QCWebSocketAcquireResult &&other) noexcept;
    ~QCWebSocketAcquireResult();
    QCWebSocketAcquireResult &operator=(const QCWebSocketAcquireResult &other);
    /// 移动赋值完成结果；源对象可析构或重新赋值。
    QCWebSocketAcquireResult &operator=(QCWebSocketAcquireResult &&other) noexcept;

    /// 交换完成结果，不分离或分配数据。
    void swap(QCWebSocketAcquireResult &other) noexcept;

    /**
     * @brief 创建成功结果。
     * @param leaseId 要保存的 lease id。
     * @pre leaseId 必须是原连接池签发的非零 id。
     * @return 只包含纯值 lease id 的成功结果。
     */
    static QCWebSocketAcquireResult success(LeaseId leaseId);
    /**
     * @brief 创建失败结果，lease id 为 0。
     * @param status acquire 的失败状态。
     * @param error 仅用于诊断的错误文本。
     * @pre status 必须是 Status::Success 以外的状态。
     */
    static QCWebSocketAcquireResult failure(Status status, const QString &error);
    /// 创建无诊断文本的失败结果；失败状态和 lease 规则同完整重载。
    static QCWebSocketAcquireResult failure(Status status);
    [[nodiscard]] Status status() const noexcept;
    /**
     * @brief 获取成功 acquire 对应的不透明 lease id。
     * @return 成功结果返回非零 id；失败结果返回 0。
     * @note lease id 只用于提交给原连接池，不能转换为地址或跨连接池使用。
     */
    [[nodiscard]] LeaseId leaseId() const noexcept;
    [[nodiscard]] QString error() const;
    [[nodiscard]] bool isSuccess() const noexcept;

private:
    QSharedDataPointer<QCWebSocketAcquireResultData> d;
};

/// 单次 preWarm() 的异步完成结果。
class QCURL_OTHER_EXTRAS_EXPORT QCWebSocketPreWarmResult
{
public:
    enum class Status {
        Success,
        WrongThread,
        PoolLimitReached,
        ConnectionFailed,
        PoolDestroyed,
        Cancelled,
        /// 输入参数不在连接池合同允许的范围内。
        InvalidArgument,
    };

    QCWebSocketPreWarmResult();
    QCWebSocketPreWarmResult(const QCWebSocketPreWarmResult &other);
    /// 移动预热结果；源对象可析构或重新赋值。
    QCWebSocketPreWarmResult(QCWebSocketPreWarmResult &&other) noexcept;
    ~QCWebSocketPreWarmResult();
    QCWebSocketPreWarmResult &operator=(const QCWebSocketPreWarmResult &other);
    /// 移动赋值预热结果；源对象可析构或重新赋值。
    QCWebSocketPreWarmResult &operator=(QCWebSocketPreWarmResult &&other) noexcept;

    /// 交换预热结果，不分离或分配数据。
    void swap(QCWebSocketPreWarmResult &other) noexcept;

    static QCWebSocketPreWarmResult success(int requested, int warmed);
    /// 创建预热失败结果，保留请求数与已完成数；error 仅用于诊断。
    static QCWebSocketPreWarmResult failure(Status status,
                                            int requested,
                                            int warmed,
                                            const QString &error);
    /// 创建无诊断文本的预热失败结果，保留请求数与已完成数。
    static QCWebSocketPreWarmResult failure(Status status, int requested, int warmed);
    [[nodiscard]] Status status() const noexcept;
    [[nodiscard]] int requestedCount() const noexcept;
    [[nodiscard]] int warmedCount() const noexcept;
    [[nodiscard]] QString error() const;
    [[nodiscard]] bool isSuccess() const noexcept;

private:
    QSharedDataPointer<QCWebSocketPreWarmResultData> d;
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCWebSocketAcquireResult)
Q_DECLARE_SHARED_NS_EXT(QCurl, QCWebSocketPreWarmResult)

#endif // QCURL_WEBSOCKET_SUPPORT
#endif // QCWEBSOCKETPOOLRESULTS_H
