/**
 * @file
 * @brief 声明缓存策略枚举与辅助接口。
 */

#ifndef QCNETWORKCACHEPOLICY_H
#define QCNETWORKCACHEPOLICY_H

namespace QCurl {

/**
 * @brief HTTP 缓存策略
 *
 * 请求或响应的 no-cache、max-age=0 要求先验证，不能直接命中或在断线时回放。
 * 请求 no-store 跳过读取、自动验证和存储。GET/HEAD 的调用方前置条件（含显式空值，
 * If-Range 仅适用于带范围的 GET）交给源站判断，不补验证头，不合并其 304。
 * OnlyCache 始终不联网，无法直接使用缓存时异步返回 InvalidRequest。
 *
 */
enum class QCNetworkCachePolicy {
    /**
     * @brief 优先使用缓存，允许普通过期
     *
     * 无法直接使用缓存时发起网络请求，按响应的存储规则更新缓存。
     */
    AlwaysCache,

    /**
     * @brief 优先使用缓存（默认策略）
     *
     * 直接使用符合要求的新鲜条目。需要重验证时可自动发送缓存验证器，
     * 仅在 304 与旧实体匹配时还原原响应。否则按网络结果处理。
     */
    PreferCache,

    /**
     * @brief 优先使用网络
     *
     * 总是发起网络请求。
     * 在收到响应头或正文之前失败，且双方均不要求重验证时，可回退到普通过期条目。
     */
    PreferNetwork,

    /**
     * @brief 仅使用网络（不使用缓存）
     *
     * 总是发起网络请求，不读取缓存，不写入缓存。
     */
    OnlyNetwork,

    /**
     * @brief 仅使用缓存（不发起网络请求）
     *
     * 可使用普通过期条目，但不绕过强制重验证和调用方前置条件。
     */
    OnlyCache,
};

} // namespace QCurl

#endif // QCNETWORKCACHEPOLICY_H
