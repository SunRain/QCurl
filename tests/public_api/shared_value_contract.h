#ifndef QCURL_PUBLIC_API_SHARED_VALUE_CONTRACT_H
#define QCURL_PUBLIC_API_SHARED_VALUE_CONTRACT_H

#include <QList>
#include <QTypeInfo>

#include <type_traits>
#include <utility>

namespace QCurl::PublicApiTest {

template<typename T>
constexpr bool kSharedValueContract = std::is_nothrow_move_constructible_v<T>
                                      && std::is_nothrow_move_assignable_v<T>
                                      && std::is_nothrow_swappable_v<T>
                                      && QTypeInfo<T>::isRelocatable
                                      && noexcept(std::declval<T &>().swap(std::declval<T &>()))
                                      && noexcept(swap(std::declval<T &>(), std::declval<T &>()));

// 真实实例化移动与析构，验证安装头的不完整 data 边界、写时分离与容器重定位。
template<typename T, typename Prepare, typename Read>
bool checkSharedValue(Prepare prepare, Read read)
{
    T source;
    if (!prepare(source, 1)) {
        return false;
    }
    const T snapshot(source);
    const auto expected = read(snapshot);
    T moved(std::move(source));
    source = T{};
    T assigned;
    assigned = std::move(moved);
    moved    = T{};
    moved.swap(assigned);
    if (read(moved) != expected || read(snapshot) != expected) {
        return false;
    }
    swap(moved, source);
    auto &self = source;
    source     = std::move(self);
    if (read(source) != expected || !prepare(source, 2) || read(source) == expected
        || read(snapshot) != expected) {
        return false;
    }
    QList<T> values{snapshot, source};
    values.reserve(values.capacity() + 32);
    return read(values[0]) == expected && read(values[1]) == read(source);
}

} // namespace QCurl::PublicApiTest

#endif // QCURL_PUBLIC_API_SHARED_VALUE_CONTRACT_H
