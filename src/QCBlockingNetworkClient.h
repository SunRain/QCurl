/**
 * @file
 * @brief 声明 Blocking Extras 的显式同步请求入口。
 */

#ifndef QCBLOCKINGNETWORKCLIENT_H
#define QCBLOCKINGNETWORKCLIENT_H

#include "QCBlockingCookieStore.h"
#include "QCBlockingNetworkResult.h"
#include "QCNetworkHttpMethod.h"
#include "QCNetworkRequest.h"

#include <QByteArray>
#include <QByteArrayView>
#include <QSharedDataPointer>
#include <QUrl>

#include <optional>

class QIODevice;

namespace QCurl {

class QCBlockingNetworkClientData;
class QCBlockingNetworkClientOptionsData;
class QCBlockingRequestOptionsData;
class QCTransferProgressData;

/**
 * @brief Blocking Extras 同步请求的传输进度快照。
 *
 * 该值类型只描述当前回调时刻的上传和下载字节计数；总字节数未知时沿用 libcurl 上报值。
 */
class QCURL_BLOCKING_EXTRAS_EXPORT QCTransferProgress
{
public:
    QCTransferProgress();
    /**
     * @brief 构造当前回调时刻的传输进度快照。
     * @param bytesReceived 已接收响应体字节数。
     * @param bytesTotal 预期响应体总字节数；未知时保持底层上报值。
     * @param bytesSent 已发送请求体字节数。
     * @param uploadTotal 预期请求体总字节数；未知时保持底层上报值。
     */
    QCTransferProgress(qint64 bytesReceived,
                       qint64 bytesTotal,
                       qint64 bytesSent,
                       qint64 uploadTotal);
    QCTransferProgress(const QCTransferProgress &other);
    /// 转移共享状态；源对象可析构或重新赋值。
    QCTransferProgress(QCTransferProgress &&other) noexcept;
    ~QCTransferProgress();

    QCTransferProgress &operator=(const QCTransferProgress &other);
    /// 转移共享状态并释放原值，支持自移动赋值。
    QCTransferProgress &operator=(QCTransferProgress &&other) noexcept;

    /// 交换共享状态，不分离或分配数据。
    void swap(QCTransferProgress &other) noexcept;

    /// 返回已接收的响应体字节数。
    [[nodiscard]] qint64 bytesReceived() const noexcept;
    /// 返回预期响应体总字节数；底层传输未知时保持 libcurl 上报值。
    [[nodiscard]] qint64 bytesTotal() const noexcept;
    /// 返回已发送的请求体字节数。
    [[nodiscard]] qint64 bytesSent() const noexcept;
    /// 返回预期请求体总字节数；底层传输未知时保持 libcurl 上报值。
    [[nodiscard]] qint64 uploadTotal() const noexcept;

private:
    QSharedDataPointer<QCTransferProgressData> d;
};

/**
 * @brief Blocking Extras 进度回调。
 *
 * 回调在执行阻塞请求的调用线程内同步触发，不会转发到其他事件线程。
 * 回调期间不要重入同一个 `QCBlockingNetworkClient` 实例或依赖当前请求阻塞住的事件循环。
 * `userData` 是调用者传给 `setProgressCallback()` 的原始指针；QCurl 不拥有、不释放，
 * 调用者必须保证它在请求结束前持续有效。回调不应抛出异常；返回 `false` 会中止当前阻塞请求，
 * 结果错误为 `NetworkError::OperationCancelled`。
 */
using QCBlockingProgressCallback = bool (*)(const QCTransferProgress &progress, void *userData);

/**
 * @brief Blocking Extras 单次请求的显式选项快照。
 *
 * @note Cookie 目标范围：调用方须在 setCookieSnapshot() 前按预期目标筛选域、路径、Secure、
 * 有效期及 host-only 来源主机。该入口只将非空名称 cookie 展开为 name=value，不按 URL
 * 筛选，也不在重定向时重新筛选。一份快照只用于一个预期目标；无法确认所有重定向目标
 * 仍满足作用域时，应关闭自动重定向，为后续显式请求重新筛选快照。
 */
class QCURL_BLOCKING_EXTRAS_EXPORT QCBlockingRequestOptions
{
public:
    /// 构造默认请求选项；首次修改前不分配共享数据。
    QCBlockingRequestOptions();
    QCBlockingRequestOptions(const QCBlockingRequestOptions &other);
    /// 转移共享状态；源对象恢复默认选项，可继续使用。
    QCBlockingRequestOptions(QCBlockingRequestOptions &&other) noexcept;
    ~QCBlockingRequestOptions();

    QCBlockingRequestOptions &operator=(const QCBlockingRequestOptions &other);
    /// 转移共享状态并释放原值，支持自移动赋值。
    QCBlockingRequestOptions &operator=(QCBlockingRequestOptions &&other) noexcept;

    /// 交换共享状态，不分离或分配数据。
    void swap(QCBlockingRequestOptions &other) noexcept;

    /// 返回内存响应体上限；默认 16 MiB，负值 setter 会转换为无上限。
    [[nodiscard]] qint64 maxInMemoryBodyBytes() const noexcept;
    /// 设置内存响应体上限；`0` 只允许空响应体，负值表示无上限。
    void setMaxInMemoryBodyBytes(qint64 bytes);

    /// 返回当前进度回调；空指针表示不启用阻塞进度回调。
    [[nodiscard]] QCBlockingProgressCallback progressCallback() const noexcept;
    /// 返回传给进度回调的用户指针；QCurl 不解引用、不拥有。
    [[nodiscard]] void *progressCallbackUserData() const noexcept;
    /// 设置阻塞请求进度回调；传入空指针会清除回调和用户指针。
    void setProgressCallback(QCBlockingProgressCallback callback, void *userData = nullptr);
    /// 返回调用方为预期目标筛选的 cookie 快照；快照不绑定或验证 URL。
    [[nodiscard]] QCCookieSnapshot cookieSnapshot() const;
    /// 设置用于 GET 和设备下载等入口的目标专用快照；空快照不添加 Cookie，显式 raw Cookie 另行生效。
    void setCookieSnapshot(const QCCookieSnapshot &cookies);

private:
    QSharedDataPointer<QCBlockingRequestOptionsData> d;
};

/**
 * @brief Blocking Extras 的同步请求客户端。
 *
 * 该客户端属于显式启用的 Blocking Extras surface，不属于默认 Core。
 * 它返回值结果，不返回 `QCNetworkReply *`，也不暴露 live manager。
 *
 * @note 错误生命周期：每次同步请求返回独立的 `QCBlockingNetworkResult`，它是该调用的
 * 唯一权威状态；client 不保存可查询的 last-error。
 *
 * @anchor qcurl_blocking_device_borrow
 * @note QObject 借用合同：上传设备 `body` 和下载设备 `output` 均为非 owning 借用，
 * 必须非空并具有调用线程的线程亲和性。上传设备须预先打开且可读，下载设备须预先打开且可写。
 * 调用方须保证设备存活并保持相应打开状态至同步调用返回；QCurl 不接管设备所有权，
 * 不自动打开、关闭或迁移设备线程。返回后客户端不再保存或访问设备指针。
 */
class QCURL_BLOCKING_EXTRAS_EXPORT QCBlockingNetworkClient
{
public:
    using RequestOptions = QCBlockingRequestOptions;

    enum class ApplicationThreadPolicy {
        Reject,
        AllowForCliOrTests,
    };

    /**
     * @brief Blocking 客户端的隐式共享配置值。
     */
    class QCURL_BLOCKING_EXTRAS_EXPORT Options
    {
    public:
        Options();
        Options(const Options &other);
        /// 转移共享状态；源对象可析构或重新赋值。
        Options(Options &&other) noexcept;
        ~Options();

        Options &operator=(const Options &other);
        /// 转移共享状态并释放原值，支持自移动赋值。
        Options &operator=(Options &&other) noexcept;

        /// 交换共享状态，不分离或分配数据。
        void swap(Options &other) noexcept;

        [[nodiscard]] ApplicationThreadPolicy applicationThreadPolicy() const noexcept;
        void setApplicationThreadPolicy(ApplicationThreadPolicy policy);

    private:
        QSharedDataPointer<QCBlockingNetworkClientOptionsData> d;
    };

    QCBlockingNetworkClient();
    explicit QCBlockingNetworkClient(Options options);
    QCBlockingNetworkClient(const QCBlockingNetworkClient &other);
    /// 转移共享状态；源对象可析构或重新赋值。
    QCBlockingNetworkClient(QCBlockingNetworkClient &&other) noexcept;
    ~QCBlockingNetworkClient();

    QCBlockingNetworkClient &operator=(const QCBlockingNetworkClient &other);
    /// 转移共享状态并释放原值，支持自移动赋值。
    QCBlockingNetworkClient &operator=(QCBlockingNetworkClient &&other) noexcept;

    /// 交换共享状态，不分离或分配数据。
    void swap(QCBlockingNetworkClient &other) noexcept;

    [[nodiscard]] Options options() const;
    void setOptions(const Options &options);

    [[nodiscard]] QCBlockingNetworkResult get(const QCNetworkRequest &request,
                                              const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项执行 GET。
    [[nodiscard]] QCBlockingNetworkResult get(const QCNetworkRequest &request) const;
    [[nodiscard]] QCBlockingNetworkResult head(const QCNetworkRequest &request,
                                               const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项执行 HEAD。
    [[nodiscard]] QCBlockingNetworkResult head(const QCNetworkRequest &request) const;
    [[nodiscard]] QCBlockingNetworkResult deleteResource(
        const QCNetworkRequest &request, const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项执行 DELETE。
    [[nodiscard]] QCBlockingNetworkResult deleteResource(const QCNetworkRequest &request) const;
    [[nodiscard]] QCBlockingNetworkResult post(const QCNetworkRequest &request,
                                               const QByteArray &body,
                                               const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项发送内联 POST 请求体。
    [[nodiscard]] QCBlockingNetworkResult post(const QCNetworkRequest &request,
                                               const QByteArray &body) const;
    [[nodiscard]] QCBlockingNetworkResult put(const QCNetworkRequest &request,
                                              const QByteArray &body,
                                              const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项发送内联 PUT 请求体。
    [[nodiscard]] QCBlockingNetworkResult put(const QCNetworkRequest &request,
                                              const QByteArray &body) const;
    [[nodiscard]] QCBlockingNetworkResult patch(const QCNetworkRequest &request,
                                                const QByteArray &body,
                                                const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项发送内联 PATCH 请求体。
    [[nodiscard]] QCBlockingNetworkResult patch(const QCNetworkRequest &request,
                                                const QByteArray &body) const;
    /// 以借用设备发送 POST；设备前置条件与期限见 @ref qcurl_blocking_device_borrow "设备借用合同"。
    [[nodiscard]] QCBlockingNetworkResult post(const QCNetworkRequest &request,
                                               QIODevice *body,
                                               std::optional<qint64> sizeBytes,
                                               const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项上传设备；省略长度时从可定位设备推导。
    /// 设备前置条件与期限见 @ref qcurl_blocking_device_borrow "设备借用合同"。
    [[nodiscard]] QCBlockingNetworkResult post(const QCNetworkRequest &request,
                                               QIODevice *body,
                                               std::optional<qint64> sizeBytes = std::nullopt) const;
    /// 以借用设备发送 PUT；设备前置条件与期限见 @ref qcurl_blocking_device_borrow "设备借用合同"。
    [[nodiscard]] QCBlockingNetworkResult put(const QCNetworkRequest &request,
                                              QIODevice *body,
                                              std::optional<qint64> sizeBytes,
                                              const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项上传设备；省略长度时从可定位设备推导。
    /// 设备前置条件与期限见 @ref qcurl_blocking_device_borrow "设备借用合同"。
    [[nodiscard]] QCBlockingNetworkResult put(const QCNetworkRequest &request,
                                              QIODevice *body,
                                              std::optional<qint64> sizeBytes = std::nullopt) const;
    /// 发送无请求体的自定义方法；合法 HTTP token 保持原始大小写，非法 token 返回 InvalidRequest。
    [[nodiscard]] QCBlockingNetworkResult sendCustomRequest(
        const QCNetworkRequest &request,
        QByteArrayView method,
        const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项发送无请求体的自定义方法。
    [[nodiscard]] QCBlockingNetworkResult sendCustomRequest(const QCNetworkRequest &request,
                                                            QByteArrayView method) const;
    /// 发送带内联请求体的自定义方法；方法校验和原样发送规则与无请求体重载相同。
    [[nodiscard]] QCBlockingNetworkResult sendCustomRequest(
        const QCNetworkRequest &request,
        QByteArrayView method,
        const QByteArray &body,
        const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项发送带内联请求体的自定义方法。
    [[nodiscard]] QCBlockingNetworkResult sendCustomRequest(const QCNetworkRequest &request,
                                                            QByteArrayView method,
                                                            const QByteArray &body) const;
    /**
     * @brief 同步下载并将响应体写入调用方提供的设备。
     * @param request 本次下载的请求配置。
     * @param output 非空、具有调用线程亲和性且预先打开可写的借用设备。
     * @param requestOptions 本次同步请求的显式选项。
     * @return 本次同步下载结果；设备校验或写入失败以 NetworkError::OutputDeviceError 报告。
     * @note 保活、所有权及返回后的访问期限见 @ref qcurl_blocking_device_borrow "设备借用合同"。
     */
    [[nodiscard]] QCBlockingNetworkResult downloadToDevice(
        const QCNetworkRequest &request,
        QIODevice *output,
        const QCBlockingRequestOptions &requestOptions) const;
    /// 使用默认请求选项下载；设备前置条件与期限见 @ref qcurl_blocking_device_borrow "设备借用合同"。
    [[nodiscard]] QCBlockingNetworkResult downloadToDevice(const QCNetworkRequest &request,
                                                           QIODevice *output) const;

private:
    [[nodiscard]] Q_DECL_HIDDEN QCBlockingNetworkResult perform(
        const QCNetworkRequest &request,
        HttpMethod method,
        const QByteArray &body,
        const QCBlockingRequestOptions &requestOptions) const;
    [[nodiscard]] Q_DECL_HIDDEN QCBlockingNetworkResult perform(
        const QCNetworkRequest &request,
        HttpMethod method,
        QIODevice *body,
        std::optional<qint64> sizeBytes,
        const QCBlockingRequestOptions &requestOptions) const;
    [[nodiscard]] Q_DECL_HIDDEN QCBlockingNetworkResult performCustom(
        const QCNetworkRequest &request,
        QByteArrayView method,
        const QByteArray &body,
        const QCBlockingRequestOptions &requestOptions) const;
    [[nodiscard]] Q_DECL_HIDDEN bool applicationThreadRejected() const;

    QSharedDataPointer<QCBlockingNetworkClientData> d;
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCTransferProgress)
Q_DECLARE_SHARED_NS_EXT(QCurl, QCBlockingRequestOptions)
Q_DECLARE_SHARED_NS_EXT(QCurl, QCBlockingNetworkClient::Options)
Q_DECLARE_SHARED_NS_EXT(QCurl, QCBlockingNetworkClient)

#endif // QCBLOCKINGNETWORKCLIENT_H
