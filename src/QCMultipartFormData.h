/**
 * @file QCMultipartFormData.h
 * @brief Multipart/form-data 编码器
 * @author QCurl Project
 * @date 2025-11-07
 *
 * 提供 multipart/form-data 格式的编码支持，用于文件上传场景。
 * 符合 RFC 7578 规范。
 */

#ifndef QCMULTIPARTFORMDATA_H
#define QCMULTIPARTFORMDATA_H

#include "QCGlobal.h"

#include <QByteArray>
#include <QSharedDataPointer>
#include <QString>

namespace QCurl {

class QCMultipartFormDataData;

/**
 * @brief Multipart/form-data 编码器
 *
 * 用于构建 multipart/form-data 格式的 HTTP 请求体，常用于文件上传。
 * 该值类型采用隐式共享。序列化在调用内构造结果，支持不同值副本并发编码。
 *
 * @par 使用示例：
 * 在 manager 所属线程调用；文件添加失败时返回空指针，不发起请求。
 * @code
 * QCNetworkReply *uploadAvatar(QCNetworkAccessManager &manager)
 * {
 *     QCMultipartFormData formData;
 *     formData.addTextField(QStringLiteral("username"), QStringLiteral("alice"));
 *     if (!formData.addFileField(QStringLiteral("avatar"),
 *                                QStringLiteral("/path/to/avatar.jpg"),
 *                                QStringLiteral("image/jpeg"))) {
 *         return nullptr;
 *     }
 *
 *     QCNetworkRequest request{QUrl{QStringLiteral("https://api.example.com/upload")}};
 *     request.setRawHeader(QByteArrayLiteral("Content-Type"), formData.contentType().toUtf8());
 *     return manager.post(request, formData.toByteArray());
 * }
 * @endcode
 *
 */
class QCURL_EXPORT QCMultipartFormData
{
public:
    /**
     * @brief 构造函数
     *
     * 自动生成随机 boundary 字符串
     */
    QCMultipartFormData();
    QCMultipartFormData(const QCMultipartFormData &other);
    /// 转移共享状态；源对象可析构或重新赋值。
    QCMultipartFormData(QCMultipartFormData &&other) noexcept;

    /**
     * @brief 析构函数
     */
    ~QCMultipartFormData();

    QCMultipartFormData &operator=(const QCMultipartFormData &other);
    /// 转移共享状态并释放原值，支持自移动赋值。
    QCMultipartFormData &operator=(QCMultipartFormData &&other) noexcept;

    /// 交换共享状态，不分离或分配数据。
    void swap(QCMultipartFormData &other) noexcept;

    /**
     * @brief 添加文本字段
     *
     * @param name 字段名称
     * @param value 字段值
     *
     * @par 示例：
     * @code
     * formData.addTextField("username", "alice");
     * formData.addTextField("age", "25");
     * @endcode
     */
    void addTextField(const QString &name, const QString &value);

    /**
     * @brief 添加文件字段（从文件路径）
     *
     * @param fieldName 字段名称（如 "file", "avatar", "document"）
     * @param filePath 本地文件路径
     * @param mimeType MIME 类型（如 "image/jpeg", "application/pdf"）
     *                 如果为空，将尝试自动检测
     *
     * @return 完整读取文件并追加字段时返回 true。打开或读取失败返回 false，表单保持原值。
     *
     * @par 示例：
     * @code
     * formData.addFileField("avatar", "/home/user/photo.jpg", "image/jpeg");
     * formData.addFileField("document", "/tmp/report.pdf", "application/pdf");
     * @endcode
     */
    [[nodiscard]] bool addFileField(const QString &fieldName,
                                    const QString &filePath,
                                    const QString &mimeType);
    /// 从路径添加文件并自动检测 MIME；失败时保持原表单不变。
    [[nodiscard]] bool addFileField(const QString &fieldName, const QString &filePath);

    /**
     * @brief 添加文件字段（从 QByteArray）
     *
     * @param fieldName 字段名称
     * @param fileName 文件名（会出现在请求中）
     * @param fileData 文件数据
     * @param mimeType MIME 类型
     *
     * @par 示例：
     * @code
     * QByteArray imageData = loadImageFromMemory();
     * formData.addFileField("avatar", "photo.jpg", imageData, "image/jpeg");
     * @endcode
     */
    void addFileField(const QString &fieldName,
                      const QString &fileName,
                      const QByteArray &fileData,
                      const QString &mimeType);

    // ========== 编码和获取 ==========

    /**
     * @brief 编码为 multipart/form-data 格式的字节数组
     *
     * @return 编码后的请求体（包含所有字段和文件）
     *
     * @note 该类只保存 owning parts，返回值始终是完整编码结果
     */
    [[nodiscard]] QByteArray toByteArray() const;

    /**
     * @brief 获取 Content-Type 头的值
     *
     * @return 完整的 Content-Type 字符串，包含 boundary
     *
     * @par 示例：
     * @code
     * request.setRawHeader(QByteArrayLiteral("Content-Type"), formData.contentType().toUtf8());
     * @endcode
     */
    [[nodiscard]] QString contentType() const;

    /**
     * @brief 获取 boundary 字符串
     *
     * @return boundary 字符串（不包含前导 "--"）
     */
    [[nodiscard]] QString boundary() const;

    /**
     * @brief 设置 boundary 字符串（用于可复现/可控的 multipart 编码）
     *
     * @param boundary boundary 字符串（不包含前导 "--"）
     * @return 设置成功返回 true；参数非法返回 false（保持原 boundary 不变）
     *
     * @note 接受 1–70 个 ASCII 字符，包括字母、数字和 `'()+_,-./:=?`。
     *       空白及其他字符被拒绝。需要引号的合法值由 contentType() 自动引用。
     */
    [[nodiscard]] bool setBoundary(const QString &boundary);

    /**
     * @brief 计算编码后的总大小（字节）
     *
     * @return 请求体的总大小
     *
     * @note 用于设置 Content-Length 头
     */
    [[nodiscard]] qint64 size() const;

    // ========== 查询和清理 ==========

    /**
     * @brief 获取字段数量
     *
     * @return 字段总数（文本字段 + 文件字段）
     */
    [[nodiscard]] int fieldCount() const;

    /**
     * @brief 清空所有字段
     */
    void clear();

private:
    QSharedDataPointer<QCMultipartFormDataData> d;
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCMultipartFormData)

#endif // QCMULTIPARTFORMDATA_H
