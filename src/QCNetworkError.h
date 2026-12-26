/**
 * @file
 * @brief 声明网络错误类型与映射接口。
 */

#ifndef QCNETWORKERROR_H
#define QCNETWORKERROR_H

#include "QCGlobal.h"

#include <QString>

namespace QCurl {

/**
 * @brief 网络错误码枚举
 *
 * 定义了高层次的网络错误类型，比直接使用 libcurl 错误码更易理解。
 * 保留了与 libcurl 错误码的映射关系。
 *
 * @par 错误分类
 * - 0-99: 无错误和通用错误
 * - 100-199: 连接错误
 * - 400-599: HTTP 状态码错误
 * - 200-299: 应用层交付错误
 * - 1000+: libcurl 底层错误（CURLE_* + 1000）
 *
 */
enum class NetworkError {
    // 无错误
    NoError = 0,

    // 连接错误
    ConnectionRefused  = 7,  ///< 连接被拒绝
    ConnectionTimeout  = 28, ///< 连接超时
    HostNotFound       = 6,  ///< 主机名解析失败
    SslHandshakeFailed = 60, ///< SSL 握手失败
    TooManyRedirects   = 47, ///< 重定向次数过多

    // HTTP 状态码错误（直接映射）
    HttpBadRequest          = 400, ///< HTTP 400 Bad Request
    HttpUnauthorized        = 401, ///< HTTP 401 Unauthorized
    HttpForbidden           = 403, ///< HTTP 403 Forbidden
    HttpNotFound            = 404, ///< HTTP 404 Not Found
    HttpMethodNotAllowed    = 405, ///< HTTP 405 Method Not Allowed
    HttpTimeout             = 408, ///< HTTP 408 Request Timeout
    HttpTooManyRequests     = 429, ///< HTTP 429 Too Many Requests
    HttpInternalServerError = 500, ///< HTTP 500 Internal Server Error
    HttpNotImplemented      = 501, ///< HTTP 501 Not Implemented
    HttpBadGateway          = 502, ///< HTTP 502 Bad Gateway
    HttpServiceUnavailable  = 503, ///< HTTP 503 Service Unavailable
    HttpGatewayTimeout      = 504, ///< HTTP 504 Gateway Timeout

    // libcurl 错误（基数 1000）
    CurlErrorBase = 1000, ///< libcurl 错误起始值（CURLE_* + 1000）

    // 应用层错误
    OperationCancelled    = 42,  ///< 操作被用户取消
    InvalidRequest        = 3,   ///< 无效的请求（URL 格式错误等）
    BodyTooLarge          = 200, ///< 原始头、下载 Job 拒读未读量或 Blocking 内存响应体超限
    OutputDeviceError     = 201, ///< Blocking Extras 输出设备写入失败
    InputDeviceError      = 202, ///< Blocking Extras 输入设备读取失败
    ReplayNotSupported    = 203, ///< Blocking Extras 输入设备不支持重放
    CallbackError         = 204, ///< Blocking Extras 回调执行失败
    UnsupportedCapability = 205, ///< 请求显式能力当前运行时不支持
    RedirectNotFollowed   = 206, ///< 下载任务未跟随重定向，拒绝交付响应
    Unknown               = 99,  ///< 未知错误
};

/**
 * @brief 获取错误描述字符串
 *
 * @param error 错误码
 * @return QString 库自产的固定英文开发者诊断；未映射的 libcurl 错误保留原生描述。
 * 描述不随 locale 或应用翻译器变化。程序应按错误码分类，不依赖诊断措辞。
 */
[[nodiscard]] QCURL_EXPORT QString errorString(NetworkError error);

/**
 * @brief 从 libcurl 错误码转换为 NetworkError
 *
 * @param code libcurl 的错误码数值（CURLcode）
 * @return NetworkError 对应的网络错误枚举
 * 输入为负数或映射结果超出 int 范围时返回 Unknown。
 */
[[nodiscard]] QCURL_EXPORT NetworkError fromCurlCode(int code) noexcept;

/**
 * @brief 从 HTTP 状态码转换为 NetworkError
 *
 * @param httpCode HTTP 状态码（如 404、500）
 * @return 小于 400 时返回 NoError，400～599 按原值映射，600 及以上返回 Unknown。
 */
[[nodiscard]] QCURL_EXPORT NetworkError fromHttpCode(long httpCode) noexcept;

/**
 * @brief 检查错误是否为 HTTP 错误
 *
 * @param error 错误码
 * @return bool true 表示是 HTTP 4xx/5xx 错误
 */
[[nodiscard]] QCURL_EXPORT bool isHttpError(NetworkError error) noexcept;

/**
 * @brief 检查错误是否为 libcurl 底层错误
 *
 * @param error 错误码
 * @return bool true 表示是 libcurl 的 CURLE_* 错误
 */
[[nodiscard]] QCURL_EXPORT bool isCurlError(NetworkError error) noexcept;

} // namespace QCurl

#endif // QCNETWORKERROR_H
