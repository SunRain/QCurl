/**
 * @file
 * @brief 声明 QCurl Core cookie 值类型。
 */

#ifndef QCCOOKIE_H
#define QCCOOKIE_H

#include "QCGlobal.h"

#include <QByteArray>
#include <QDateTime>
#include <QMetaType>
#include <QSharedDataPointer>
#include <QString>

namespace QCurl {

class QCCookieData;

/**
 * @brief QCurl 自有 cookie 数据模型，不暴露 QtNetwork 或 libcurl 表示。
 * @note 修改共享副本时可能分配内存；移动后的源对象可析构或重新赋值。
 */
class QCURL_EXPORT QCCookie
{
public:
    QCCookie();
    QCCookie(const QByteArray &name, const QByteArray &value);
    QCCookie(const QCCookie &other);
    /// 移动共享状态，不分离或分配数据。
    QCCookie(QCCookie &&other) noexcept;
    ~QCCookie();

    QCCookie &operator=(const QCCookie &other);
    /// 移动共享状态并释放原值，支持自移动赋值。
    QCCookie &operator=(QCCookie &&other) noexcept;

    /// 交换共享状态，不分离或分配数据。
    void swap(QCCookie &other) noexcept;

    [[nodiscard]] QByteArray name() const;
    void setName(const QByteArray &name);

    [[nodiscard]] QByteArray value() const;
    void setValue(const QByteArray &value);

    [[nodiscard]] QString domain() const;
    void setDomain(const QString &domain);

    [[nodiscard]] QString path() const;
    void setPath(const QString &path);

    [[nodiscard]] QDateTime expirationDate() const;
    void setExpirationDate(const QDateTime &expirationDate);

    [[nodiscard]] bool isSecure() const noexcept;
    void setSecure(bool secure);

    [[nodiscard]] bool isHttpOnly() const noexcept;
    void setHttpOnly(bool httpOnly);

    [[nodiscard]] bool isHostOnly() const noexcept;
    void setHostOnly(bool hostOnly);

private:
    QSharedDataPointer<QCCookieData> d;
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCCookie)
Q_DECLARE_METATYPE(QCurl::QCCookie)

#endif // QCCOOKIE_H
