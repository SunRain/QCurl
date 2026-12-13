/**
 * @file
 * @brief 声明 Blocking Extras 的同步请求值结果。
 */

#ifndef QCBLOCKINGNETWORKRESULT_H
#define QCBLOCKINGNETWORKRESULT_H

#include "QCGlobal.h"
#include "QCNetworkError.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QPair>
#include <QSharedDataPointer>
#include <QString>

namespace QCurl {

class QCCookieDelta;
class QCBlockingNetworkResultData;

/**
 * @brief Blocking Extras 使用的非 QObject 同步请求结果。
 *
 * 该类型只表达一次阻塞请求的最终快照：状态码、响应体、响应头和错误。
 * 它不持有 live manager、reply 或事件驱动对象。
 *
 * @note 错误生命周期：结果构造后不再变化。成功时 `error()` 为 `NoError` 且
 * `errorMessage()` 为空；失败时错误枚举是权威分类，文本仅用于诊断，HTTP 状态码可为零。
 */
class QCURL_BLOCKING_EXTRAS_EXPORT QCBlockingNetworkResult
{
public:
    using HeaderList = QList<QPair<QByteArray, QByteArray>>;

    QCBlockingNetworkResult();
    QCBlockingNetworkResult(const QCBlockingNetworkResult &other);
    /// 转移共享状态；源对象可析构或重新赋值。
    QCBlockingNetworkResult(QCBlockingNetworkResult &&other) noexcept;
    ~QCBlockingNetworkResult();

    QCBlockingNetworkResult &operator=(const QCBlockingNetworkResult &other);
    /// 转移共享状态并释放原值，支持自移动赋值。
    QCBlockingNetworkResult &operator=(QCBlockingNetworkResult &&other) noexcept;

    /// 交换共享状态，不分离或分配数据。
    void swap(QCBlockingNetworkResult &other) noexcept;

    [[nodiscard]] static QCBlockingNetworkResult success(int statusCode,
                                                         const QByteArray &body,
                                                         const HeaderList &headers);
    /// 创建没有响应头和 Cookie 变化的成功快照，接收字节数由 body 长度确定。
    [[nodiscard]] static QCBlockingNetworkResult success(int statusCode, const QByteArray &body);
    [[nodiscard]] static QCBlockingNetworkResult success(int statusCode,
                                                         const QByteArray &body,
                                                         const HeaderList &headers,
                                                         const QCCookieDelta &cookieDelta);
    [[nodiscard]] static QCBlockingNetworkResult success(int statusCode,
                                                         const QByteArray &body,
                                                         const HeaderList &headers,
                                                         const QCCookieDelta &cookieDelta,
                                                         qint64 bytesReceived);
    [[nodiscard]] static QCBlockingNetworkResult failure(NetworkError error,
                                                         const QString &errorMessage,
                                                         int statusCode = 0);

    [[nodiscard]] bool isSuccess() const noexcept;
    [[nodiscard]] NetworkError error() const noexcept;
    [[nodiscard]] QString errorMessage() const;
    /**
     * @brief 返回最终阻塞传输实际取得的 libcurl 返回码。
     *
     * 设备错误或回调取消采用更具体的高层分类时，仍保留实际传输返回码。
     * 0 既可能表示 CURLE_OK，也可能表示没有执行传输；必须结合 error() 和
     * statusCode() 判断结果，完整收到的 HTTP 错误响应也可能返回 0。
     */
    [[nodiscard]] int diagnosticCurlCode() const noexcept;
    /// 设置诊断用的实际传输返回码，不改变高层错误分类或 HTTP 状态。
    void setDiagnosticCurlCode(int code);
    [[nodiscard]] int statusCode() const noexcept;
    [[nodiscard]] QByteArray body() const;
    /// 返回最终响应段的 canonical 响应头列表，保留该段的重复 header 和接收顺序。
    [[nodiscard]] HeaderList headers() const;
    /// 返回最终响应段的便捷查找 map，重复 header 按 QHash 语义折叠。
    [[nodiscard]] QHash<QByteArray, QByteArray> rawHeaders() const;
    /// 返回最终响应段 Set-Cookie 生成的 Cookie 变化。
    [[nodiscard]] QCCookieDelta cookieDelta() const;
    [[nodiscard]] qint64 bytesReceived() const noexcept;

private:
    QSharedDataPointer<QCBlockingNetworkResultData> d;
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCBlockingNetworkResult)

#endif // QCBLOCKINGNETWORKRESULT_H
