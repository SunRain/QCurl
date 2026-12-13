#include "QCBlockingCookieStore.h"

#include <QSharedData>

#include <utility>

namespace QCurl {

/** 请求 cookie 快照的共享数据。 */
class QCCookieSnapshotData : public QSharedData
{
public:
    QList<QCCookie> cookies;
};

/** 响应 cookie 增量的共享数据。 */
class QCCookieDeltaData : public QSharedData
{
public:
    QList<QCCookie> cookies;
};

QCCookieSnapshot::QCCookieSnapshot() = default;

QCCookieSnapshot::QCCookieSnapshot(const QList<QCCookie> &cookies)
{
    setCookies(cookies);
}

QCCookieSnapshot::QCCookieSnapshot(const QCCookieSnapshot &other) = default;

QCCookieSnapshot::QCCookieSnapshot(QCCookieSnapshot &&other) noexcept
{
    d.swap(other.d);
}

QCCookieSnapshot::~QCCookieSnapshot() = default;

QCCookieSnapshot &QCCookieSnapshot::operator=(const QCCookieSnapshot &other) = default;

QCCookieSnapshot &QCCookieSnapshot::operator=(QCCookieSnapshot &&other) noexcept
{
    QCCookieSnapshot moved(std::move(other));
    swap(moved);
    return *this;
}

void QCCookieSnapshot::swap(QCCookieSnapshot &other) noexcept
{
    d.swap(other.d);
}

QList<QCCookie> QCCookieSnapshot::cookies() const
{
    return d ? d->cookies : QList<QCCookie>();
}

void QCCookieSnapshot::setCookies(const QList<QCCookie> &cookies)
{
    if (cookies.isEmpty()) {
        d.reset();
        return;
    }
    if (!d) {
        d = new QCCookieSnapshotData;
    }
    d->cookies = cookies;
}

QCCookieDelta::QCCookieDelta() = default;

QCCookieDelta::QCCookieDelta(const QList<QCCookie> &cookies)
{
    setCookies(cookies);
}

QCCookieDelta::QCCookieDelta(const QCCookieDelta &other) = default;

QCCookieDelta::QCCookieDelta(QCCookieDelta &&other) noexcept
{
    d.swap(other.d);
}

QCCookieDelta::~QCCookieDelta() = default;

QCCookieDelta &QCCookieDelta::operator=(const QCCookieDelta &other) = default;

QCCookieDelta &QCCookieDelta::operator=(QCCookieDelta &&other) noexcept
{
    QCCookieDelta moved(std::move(other));
    swap(moved);
    return *this;
}

void QCCookieDelta::swap(QCCookieDelta &other) noexcept
{
    d.swap(other.d);
}

QList<QCCookie> QCCookieDelta::cookies() const
{
    return d ? d->cookies : QList<QCCookie>();
}

void QCCookieDelta::setCookies(const QList<QCCookie> &cookies)
{
    if (cookies.isEmpty()) {
        d.reset();
        return;
    }
    if (!d) {
        d = new QCCookieDeltaData;
    }
    d->cookies = cookies;
}

bool QCCookieDelta::isEmpty() const
{
    return !d || d->cookies.isEmpty();
}

} // namespace QCurl
