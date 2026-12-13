/**
 * @file
 * @brief 声明 Blocking Extras 的 cookie 快照值类型。
 */

#ifndef QCBLOCKINGCOOKIESTORE_H
#define QCBLOCKINGCOOKIESTORE_H

#include "QCCookie.h"
#include "QCGlobal.h"

#include <QList>
#include <QSharedDataPointer>

namespace QCurl {

class QCCookieDeltaData;
class QCCookieSnapshotData;

/**
 * @brief Blocking request 入口使用的显式 cookie 快照值类型。
 *
 * 快照只保存 cookie 值，不绑定目标 URL，也不执行域、路径、Secure、有效期或 host-only
 * 筛选。调用方须保留来源主机信息，并为每个预期目标提供已筛选的快照；不得将整个 cookie
 * store 不加筛选地复用于不同目标。重定向的目标范围约束见 QCBlockingRequestOptions。
 * 默认构造和移动后的源对象均为空，首次写入非空列表时才分配共享数据。
 */
class QCURL_BLOCKING_EXTRAS_EXPORT QCCookieSnapshot
{
public:
    QCCookieSnapshot();
    explicit QCCookieSnapshot(const QList<QCCookie> &cookies);
    QCCookieSnapshot(const QCCookieSnapshot &other);
    /// 转移共享状态；源对象变为空快照并可继续写入。
    QCCookieSnapshot(QCCookieSnapshot &&other) noexcept;
    ~QCCookieSnapshot();

    QCCookieSnapshot &operator=(const QCCookieSnapshot &other);
    /// 转移共享状态并释放原值，支持自移动赋值。
    QCCookieSnapshot &operator=(QCCookieSnapshot &&other) noexcept;

    /// 交换共享状态，不分离或分配数据。
    void swap(QCCookieSnapshot &other) noexcept;

    [[nodiscard]] QList<QCCookie> cookies() const;
    void setCookies(const QList<QCCookie> &cookies);

private:
    QSharedDataPointer<QCCookieSnapshotData> d;
};

/**
 * @brief Blocking response 返回的 cookie 增量值类型。
 * 默认构造和移动后的源对象均为空，首次写入非空列表时才分配共享数据。
 */
class QCURL_BLOCKING_EXTRAS_EXPORT QCCookieDelta
{
public:
    QCCookieDelta();
    explicit QCCookieDelta(const QList<QCCookie> &cookies);
    QCCookieDelta(const QCCookieDelta &other);
    /// 转移共享状态；源对象变为空增量并可继续写入。
    QCCookieDelta(QCCookieDelta &&other) noexcept;
    ~QCCookieDelta();

    QCCookieDelta &operator=(const QCCookieDelta &other);
    /// 转移共享状态并释放原值，支持自移动赋值。
    QCCookieDelta &operator=(QCCookieDelta &&other) noexcept;

    /// 交换共享状态，不分离或分配数据。
    void swap(QCCookieDelta &other) noexcept;

    [[nodiscard]] QList<QCCookie> cookies() const;
    void setCookies(const QList<QCCookie> &cookies);
    [[nodiscard]] bool isEmpty() const;

private:
    QSharedDataPointer<QCCookieDeltaData> d;
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCCookieSnapshot)
Q_DECLARE_SHARED_NS_EXT(QCurl, QCCookieDelta)

#endif // QCBLOCKINGCOOKIESTORE_H
