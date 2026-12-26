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

#include <optional>

namespace QCurl {

class QCCookieDelta;
class QCBlockingNetworkResultData;

namespace Internal {
class QCBlockingCurlAdapter;
}

/**
 * @brief Blocking Extras 使用的非 QObject 同步请求结果。
 *
 * 该类型只表达一次阻塞请求的最终快照：状态码、响应体、响应头和错误。
 * 它不持有 live manager、reply 或事件驱动对象。
 *
 * @note 错误生命周期：结果构造后不再变化。成功时 `error()` 为 `NoError` 且
 * `errorMessage()` 为空；失败时错误枚举是权威分类，文本仅用于诊断，HTTP 状态码可为零。
 * 库自产诊断为固定英文；原生或显式传入的错误文本保留来源，不由此结果类型翻译。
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
    /// 创建失败快照并保留本次已接收的响应正文、普通头及接收量。
    [[nodiscard]] static QCBlockingNetworkResult failure(NetworkError error,
                                                         const QString &errorMessage,
                                                         int statusCode,
                                                         const QByteArray &body,
                                                         const HeaderList &headers,
                                                         qint64 bytesReceived);

    [[nodiscard]] bool isSuccess() const noexcept;
    [[nodiscard]] NetworkError error() const noexcept;
    [[nodiscard]] QString errorMessage() const;
    /**
     * @brief 返回实际 curl_easy_perform 完成结果的诊断快照。
     *
     * 未执行传输的人工 success/failure、执行前校验或本地失败返回 std::nullopt；
     * 有值的 0 表示真实 CURLE_OK，非零表示真实 CURLcode。完整的 HTTP 错误响应
     * 也可能得到 0，整体成功必须以 error() 或 isSuccess() 判断。
     * 复制、移动与交换保留快照；查询只读保存值，不访问 easy handle 或执行网络操作。
     */
    [[nodiscard]] std::optional<int> diagnosticCurlCode() const noexcept;
    [[nodiscard]] int statusCode() const noexcept;
    [[nodiscard]] QByteArray body() const;
    /// 返回最终响应段的 canonical 响应头列表，保留该段的重复 header 和接收顺序。
    [[nodiscard]] HeaderList headers() const;
    /// 返回最终响应段的便捷查找 map，重复 header 按 QHash 语义折叠。
    [[nodiscard]] QHash<QByteArray, QByteArray> rawHeaders() const;
    /// 返回最终响应段 Set-Cookie 生成的 Cookie 变化。
    [[nodiscard]] QCCookieDelta cookieDelta() const;
    /// 返回 libcurl 观测到的网络正文传输字节数，不受响应自动解压影响。
    [[nodiscard]] qint64 bytesReceived() const noexcept;

private:
    friend class Internal::QCBlockingCurlAdapter;

    // 仅由真实阻塞传输完成路径填入，不作为导出接口。
    Q_DECL_HIDDEN void recordDiagnosticCurlCode(int code);
    QSharedDataPointer<QCBlockingNetworkResultData> d;
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCBlockingNetworkResult)

#endif // QCBLOCKINGNETWORKRESULT_H
