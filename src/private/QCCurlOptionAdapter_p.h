/**
 * @file
 * @brief 封装 libcurl option 的合同值与单位转换。
 */

#ifndef QCCURLOPTIONADAPTER_P_H
#define QCCURLOPTIONADAPTER_P_H

#include <QString>
#include <QStringList>

#include <chrono>
#include <curl/curl.h>
#include <limits>
#include <memory>

#ifdef QCURL_WEBSOCKET_SUPPORT
#include <curl/websockets.h>
#endif

namespace QCurl::Internal::CurlOptions {

struct Option
{
    CURLoption id;
    const char *name;
};

// 保留调用处 token（包括别名）的名称；选项查询接口可以被 libcurl 构建禁用。
#define QCURL_CURL_OPTION(option) (::QCurl::Internal::CurlOptions::Option{option, #option})

/**
 * @brief 释放 libcurl header list 的 RAII deleter。
 */
struct CurlSlistDeleter
{
    void operator()(curl_slist *list) const noexcept
    {
        if (list) {
            curl_slist_free_all(list);
        }
    }
};

using CurlSlistOwner = std::unique_ptr<curl_slist, CurlSlistDeleter>;

// libcurl 使用 long 表达布尔与部分枚举合同值；业务层不得直接写这些数值。
constexpr long kDisabled         = 0L;
constexpr long kEnabled          = 1L;
constexpr long kVerifyHostStrict = 2L;

/// 仅这两个原生错误表示选项或构建能力缺失，不包含参数和传输错误。
[[nodiscard]] inline bool isCapabilityRelatedError(CURLcode code) noexcept
{
    return code == CURLE_UNKNOWN_OPTION || code == CURLE_NOT_BUILT_IN;
}

[[nodiscard]] bool shouldForceMultiFailure(const char *failurePoint);

[[nodiscard]] bool shouldForceSlistAppendFailure(const char *optionName, int appendIndex = 1);

[[nodiscard]] bool buildCurlSlist(const QStringList &values,
                                  curl_slist **output,
                                  QString *error,
                                  const char *optionName);

[[nodiscard]] inline CURLM *createMultiHandle()
{
    if (shouldForceMultiFailure("init")) {
        return nullptr;
    }
    return curl_multi_init();
}

[[nodiscard]] inline CURLMcode addMultiHandle(CURLM *multiHandle, CURL *easyHandle)
{
    if (shouldForceMultiFailure("add")) {
        return CURLM_INTERNAL_ERROR;
    }
    return curl_multi_add_handle(multiHandle, easyHandle);
}

#ifdef QCURL_WEBSOCKET_SUPPORT
constexpr long kConnectOnlyWebSocket = 2L;
#endif

[[nodiscard]] inline CURLcode setLong(CURL *handle, CURLoption option, long value)
{
    return curl_easy_setopt(handle, option, value);
}

[[nodiscard]] inline CURLcode setString(CURL *handle, CURLoption option, const char *value)
{
    return curl_easy_setopt(handle, option, value);
}

#ifdef QCURL_ENABLE_TEST_HOOKS
[[nodiscard]] CURLcode forcedOptionError(const char *optionName);
#endif

template<typename T>
[[nodiscard]] inline CURLcode setWithTestHook(CURL *handle, Option option, T value)
{
#ifdef QCURL_ENABLE_TEST_HOOKS
    const CURLcode forcedError = forcedOptionError(option.name);
    if (forcedError != CURLE_OK) {
        return forcedError;
    }
#endif
    return curl_easy_setopt(handle, option.id, value);
}

[[nodiscard]] static inline CURLcode setHttpHeaderList(CURL *handle, curl_slist *headers)
{
    return setWithTestHook(handle, QCURL_CURL_OPTION(CURLOPT_HTTPHEADER), headers);
}

[[nodiscard]] inline CURLcode setEnabled(CURL *handle, CURLoption option, bool enabled)
{
    return setLong(handle, option, enabled ? kEnabled : kDisabled);
}

[[nodiscard]] inline CURLcode setSslVerifyPeerWithTestHook(CURL *handle, bool enabled)
{
    return setWithTestHook(handle,
                           QCURL_CURL_OPTION(CURLOPT_SSL_VERIFYPEER),
                           enabled ? kEnabled : kDisabled);
}

[[nodiscard]] inline CURLcode setSslVerifyHostWithTestHook(CURL *handle, bool enabled)
{
    return setWithTestHook(handle,
                           QCURL_CURL_OPTION(CURLOPT_SSL_VERIFYHOST),
                           enabled ? kVerifyHostStrict : kDisabled);
}

[[nodiscard]] inline CURLcode setProxySslVerifyPeerWithTestHook(CURL *handle, bool enabled)
{
    return setWithTestHook(handle,
                           QCURL_CURL_OPTION(CURLOPT_PROXY_SSL_VERIFYPEER),
                           enabled ? kEnabled : kDisabled);
}

[[nodiscard]] inline CURLcode setProxySslVerifyHostWithTestHook(CURL *handle, bool enabled)
{
    return setWithTestHook(handle,
                           QCURL_CURL_OPTION(CURLOPT_PROXY_SSL_VERIFYHOST),
                           enabled ? kVerifyHostStrict : kDisabled);
}

#ifdef QCURL_WEBSOCKET_SUPPORT
[[nodiscard]] inline CURLcode setConnectOnlyWebSocket(CURL *handle)
{
    return setLong(handle, CURLOPT_CONNECT_ONLY, kConnectOnlyWebSocket);
}

[[nodiscard]] inline CURLcode setWebSocketNoAutoPong(CURL *handle)
{
    return setLong(handle, CURLOPT_WS_OPTIONS, CURLWS_NOAUTOPONG);
}
#endif // QCURL_WEBSOCKET_SUPPORT

[[nodiscard]] inline bool tryCurlMilliseconds(std::chrono::milliseconds timeout, long *out) noexcept
{
    if (!out || timeout.count() <= 0) {
        return false;
    }

    constexpr auto kMaxCurlMilliseconds = std::chrono::milliseconds{
        std::numeric_limits<long>::max()};
    if (timeout > kMaxCurlMilliseconds) {
        return false;
    }

    *out = static_cast<long>(timeout.count());
    return true;
}

[[nodiscard]] inline CURLcode setConnectTimeout(CURL *handle, std::chrono::milliseconds timeout)
{
    long timeoutMs = 0;
    if (!tryCurlMilliseconds(timeout, &timeoutMs)) {
        return CURLE_BAD_FUNCTION_ARGUMENT;
    }

    return setLong(handle, CURLOPT_CONNECTTIMEOUT_MS, timeoutMs);
}

[[nodiscard]] inline CURLcode setVerbose(CURL *handle, bool enabled)
{
    return setEnabled(handle, CURLOPT_VERBOSE, enabled);
}

[[nodiscard]] inline CURLMcode wakeupMultiHandle(CURLM *handle)
{
    return curl_multi_wakeup(handle);
}

} // namespace QCurl::Internal::CurlOptions

#endif // QCCURLOPTIONADAPTER_P_H
