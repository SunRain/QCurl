/**
 * @file
 * @brief 声明 multipart/form-data 请求体辅助接口。
 */

#ifndef QCNETWORKMULTIPARTBODY_H
#define QCNETWORKMULTIPARTBODY_H

#include "QCGlobal.h"

#include <QAnyStringView>
#include <QByteArray>
#include <QScopedPointer>
#include <QString>

#include <optional>

class QIODevice;
class QObject;

namespace QCurl {

class QCMultipartFormData;
class QCNetworkMultipartBodyPrivate;

/**
 * @brief 持有已准备好的 multipart/form-data 请求体。
 *
 * 请求体可持有完整内存编码结果，也可持有单文件字段的纯值元数据和借用 source observer。
 * 流式 wrapper 仅在 takeDevice() 的 owner thread 内创建并转移，movable 请求体自身不拥有
 * 具有 thread affinity 的 QObject。
 *
 * @note QObject 借用合同：source device 必须非空，由调用方保活且不转移所有权；
 * source 析构或 affinity 变化会使借用失效。`takeDevice()` 成功后 wrapper 由非空 parent
 * 的 QObject tree 拥有；parent 为空时由调用方在源设备线程负责销毁。
 */
class QCURL_EXPORT QCNetworkMultipartBody final
{
public:
    /// 构造一个有效的空 multipart 请求体。
    QCNetworkMultipartBody();
    QCNetworkMultipartBody(QCNetworkMultipartBody &&other) noexcept;
    ~QCNetworkMultipartBody();

    QCNetworkMultipartBody &operator=(QCNetworkMultipartBody &&other) noexcept;
    Q_DISABLE_COPY(QCNetworkMultipartBody)

    /**
     * @brief 将已有 multipart 表单编码为内存请求体。
     * @param formData 需要序列化的 multipart 表单数据。
     * @return 有效请求体，包含完整编码数据和已知长度。
     */
    [[nodiscard]] static QCNetworkMultipartBody fromFormData(const QCMultipartFormData &formData);

    /**
     * @brief 为单文件字段构造流式 multipart 请求体。
     * @param device 借用的可读源设备。
     * @param fieldName multipart 字段名。
     * @param fileName 写入 Content-Disposition 的文件名。
     * @param mimeType 文件 MIME 类型；为空时使用 `application/octet-stream`。
     * @param sizeBytes 从当前设备位置开始读取的字节数。
     * @param error 可选错误输出；返回空值时写入构造失败原因。
     * @return 构造成功的请求体；源设备不可用时返回空值。
     *
     * 本函数必须在源 `device` 的 owner thread 调用。返回对象只通过 QPointer 借用源设备，
     * 不创建包装设备也不接管源设备所有权。调用方必须保证源设备在 takeDevice() 和请求结束前
     * 保持存活、可读、可 seek，且 thread affinity 不变；提前析构或 affinity 改变会被确定性拒绝。
     */
    [[nodiscard]] static std::optional<QCNetworkMultipartBody> fromSingleFileDevice(
        QIODevice *device,
        QAnyStringView fieldName,
        QAnyStringView fileName,
        QAnyStringView mimeType         = {},
        std::optional<qint64> sizeBytes = std::nullopt,
        QString *error                  = nullptr);

    /// 返回非流式 multipart 请求体的内存载荷。
    [[nodiscard]] QByteArray data() const;

    /// 返回包含 boundary 参数的 multipart Content-Type。
    [[nodiscard]] QByteArray contentType() const;

    /// 返回已知载荷长度；无法确定时返回空值。
    [[nodiscard]] std::optional<qint64> sizeBytes() const noexcept;

    /**
     * @brief 转移生成的流式包装设备所有权。
     * @param parent 可选 QObject parent；非空时必须与源设备处于同一线程。
     * @return 已转移所有权的包装设备；无流式描述或 owner-thread 校验失败时返回 nullptr。
     *
     * 本函数必须在源设备的 owner thread 调用。返回值是 QCurl 生成的 wrapper device，不是调用方
     * 传入的 source device。非空 parent 通过构造函数立即取得 wrapper 所有权；parent 为空时，
     * 调用方负责在源设备线程完成后续 parent 移交或销毁。
     *
     * 前置校验失败可重试。开始构造包装设备后，重入或再次取用均被拒绝；若构造期间源设备
     * 被销毁或迁移到其他线程，本次也返回 nullptr，不保留包装设备。
     */
    [[nodiscard]] QIODevice *takeDevice(QObject *parent = nullptr);

    /**
     * @brief 转移生成的流式包装设备所有权，并返回可诊断错误。
     * @param parent 可选 QObject parent；非空时必须与源设备处于同一线程。
     * @param error 可选错误输出；返回 nullptr 时写入失败原因。
     * @return 已转移所有权的包装设备；source 已失效或 owner-thread 校验失败时返回 nullptr。
     * @see takeDevice(QObject *) 的一次性取用与所有权约定。
     */
    [[nodiscard]] QIODevice *takeDevice(QObject *parent, QString *error);

private:
    explicit QCNetworkMultipartBody(QCNetworkMultipartBodyPrivate *d);

    QScopedPointer<QCNetworkMultipartBodyPrivate> d_ptr;
};

} // namespace QCurl

#endif // QCNETWORKMULTIPARTBODY_H
