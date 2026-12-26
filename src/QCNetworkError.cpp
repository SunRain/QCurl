#include "QCNetworkError.h"

#include <curl/curl.h>
#include <limits>

namespace QCurl {

QString errorString(NetworkError error)
{
    int errorCode = static_cast<int>(error);

    // HTTP 错误
    if (errorCode >= 400 && errorCode < 600) {
        switch (error) {
            case NetworkError::HttpBadRequest:
                return QStringLiteral("HTTP 400: Bad Request");
            case NetworkError::HttpUnauthorized:
                return QStringLiteral("HTTP 401: Unauthorized");
            case NetworkError::HttpForbidden:
                return QStringLiteral("HTTP 403: Forbidden");
            case NetworkError::HttpNotFound:
                return QStringLiteral("HTTP 404: Not Found");
            case NetworkError::HttpMethodNotAllowed:
                return QStringLiteral("HTTP 405: Method Not Allowed");
            case NetworkError::HttpTimeout:
                return QStringLiteral("HTTP 408: Request Timeout");
            case NetworkError::HttpTooManyRequests:
                return QStringLiteral("HTTP 429: Too Many Requests (rate limited)");
            case NetworkError::HttpInternalServerError:
                return QStringLiteral("HTTP 500: Internal Server Error");
            case NetworkError::HttpNotImplemented:
                return QStringLiteral("HTTP 501: Not Implemented");
            case NetworkError::HttpBadGateway:
                return QStringLiteral("HTTP 502: Bad Gateway");
            case NetworkError::HttpServiceUnavailable:
                return QStringLiteral("HTTP 503: Service Unavailable");
            case NetworkError::HttpGatewayTimeout:
                return QStringLiteral("HTTP 504: Gateway Timeout");
            default:
                return QStringLiteral("HTTP %1 error").arg(errorCode);
        }
    }

    // 其他错误
    switch (error) {
        case NetworkError::NoError:
            return QStringLiteral("No error");
        case NetworkError::ConnectionRefused:
            return QStringLiteral("Connection refused");
        case NetworkError::ConnectionTimeout:
            return QStringLiteral("Connection timed out");
        case NetworkError::HostNotFound:
            return QStringLiteral("Host name resolution failed");
        case NetworkError::SslHandshakeFailed:
            return QStringLiteral("SSL handshake failed");
        case NetworkError::TooManyRedirects:
            return QStringLiteral("Too many redirects");
        case NetworkError::OperationCancelled:
            return QStringLiteral("Operation cancelled");
        case NetworkError::InvalidRequest:
            return QStringLiteral("Invalid request");
        case NetworkError::BodyTooLarge:
            return QStringLiteral("Response body exceeds the memory limit");
        case NetworkError::OutputDeviceError:
            return QStringLiteral("Output device error");
        case NetworkError::InputDeviceError:
            return QStringLiteral("Input device error");
        case NetworkError::ReplayNotSupported:
            return QStringLiteral("Request body replay is not supported");
        case NetworkError::CallbackError:
            return QStringLiteral("Callback execution failed");
        case NetworkError::UnsupportedCapability:
            return QStringLiteral("The runtime does not support this capability");
        case NetworkError::RedirectNotFollowed:
            return QStringLiteral("Download job did not follow the HTTP redirect");
        case NetworkError::Unknown:
            return QStringLiteral("Unknown error");
        default:
            // libcurl 错误
            if (errorCode >= static_cast<int>(NetworkError::CurlErrorBase)) {
                CURLcode curlCode = static_cast<CURLcode>(
                    errorCode - static_cast<int>(NetworkError::CurlErrorBase));
                return QString::fromUtf8(curl_easy_strerror(curlCode));
            }
            return QStringLiteral("Unknown error (%1)").arg(errorCode);
    }
}

NetworkError fromCurlCode(int codeValue) noexcept
{
    constexpr int base = static_cast<int>(NetworkError::CurlErrorBase);
    if (codeValue < 0 || codeValue > std::numeric_limits<int>::max() - base) {
        return NetworkError::Unknown;
    }
    if (codeValue == CURLE_OK) {
        return NetworkError::NoError;
    }

    // 常见错误映射
    switch (codeValue) {
        case CURLE_COULDNT_RESOLVE_HOST:
            return NetworkError::HostNotFound;
        case CURLE_COULDNT_CONNECT:
            return NetworkError::ConnectionRefused;
        case CURLE_OPERATION_TIMEDOUT:
            return NetworkError::ConnectionTimeout;
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
            return NetworkError::SslHandshakeFailed;
        case CURLE_TOO_MANY_REDIRECTS:
            return NetworkError::TooManyRedirects;
        case CURLE_ABORTED_BY_CALLBACK:
            return NetworkError::OperationCancelled;
        case CURLE_URL_MALFORMAT:
            return NetworkError::InvalidRequest;
        default:
            // 其他 libcurl 错误映射到 CurlErrorBase + code
            return static_cast<NetworkError>(base + codeValue);
    }
}

NetworkError fromHttpCode(long httpCode) noexcept
{
    if (httpCode >= 600) {
        return NetworkError::Unknown;
    }
    if (httpCode >= 400) {
        return static_cast<NetworkError>(httpCode);
    }
    return NetworkError::NoError;
}

bool isHttpError(NetworkError error) noexcept
{
    int errorCode = static_cast<int>(error);
    return errorCode >= 400 && errorCode < 600;
}

bool isCurlError(NetworkError error) noexcept
{
    int errorCode = static_cast<int>(error);

    // 检查是否在 CurlErrorBase 范围内（>= 1000）
    if (errorCode >= static_cast<int>(NetworkError::CurlErrorBase)) {
        return true;
    }

    // 检查是否是映射的 curl 错误（范围在 0-99，但不是 NoError）
    if (errorCode == 0) {
        return false; // NoError
    }

    // 以下是从 fromCurlCode() 映射的错误码
    switch (error) {
        case NetworkError::HostNotFound:       // 6
        case NetworkError::ConnectionRefused:  // 7
        case NetworkError::ConnectionTimeout:  // 28
        case NetworkError::OperationCancelled: // 42
        case NetworkError::TooManyRedirects:   // 47
        case NetworkError::SslHandshakeFailed: // 60
        case NetworkError::InvalidRequest:     // 3
            return true;
        default:
            return false;
    }
}

} // namespace QCurl
