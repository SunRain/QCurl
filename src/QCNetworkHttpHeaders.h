/**
 * @file
 * @brief 为 raw header API 提供常用 HTTP 头名，不限制自定义字段。
 */

#ifndef QCNETWORKHTTPHEADERS_H
#define QCNETWORKHTTPHEADERS_H

#include "QCGlobal.h"

#include <QByteArrayView>

/// 常用 HTTP 头的规范显示名称；内部小写索引须显式归一化。
namespace QCurl::httpheaders {

inline constexpr QByteArrayView kAccept             = "Accept";
inline constexpr QByteArrayView kAcceptEncoding     = "Accept-Encoding";
inline constexpr QByteArrayView kAuthorization      = "Authorization";
inline constexpr QByteArrayView kCacheControl       = "Cache-Control";
inline constexpr QByteArrayView kContentEncoding    = "Content-Encoding";
inline constexpr QByteArrayView kContentLength      = "Content-Length";
inline constexpr QByteArrayView kContentRange       = "Content-Range";
inline constexpr QByteArrayView kContentType        = "Content-Type";
inline constexpr QByteArrayView kCookie             = "Cookie";
inline constexpr QByteArrayView kETag               = "ETag";
inline constexpr QByteArrayView kIdempotencyKey     = "Idempotency-Key";
inline constexpr QByteArrayView kIfModifiedSince    = "If-Modified-Since";
inline constexpr QByteArrayView kIfNoneMatch        = "If-None-Match";
inline constexpr QByteArrayView kLastModified       = "Last-Modified";
inline constexpr QByteArrayView kPragma             = "Pragma";
inline constexpr QByteArrayView kProxyAuthorization = "Proxy-Authorization";
inline constexpr QByteArrayView kRange              = "Range";
inline constexpr QByteArrayView kReferer            = "Referer";
inline constexpr QByteArrayView kRetryAfter         = "Retry-After";
inline constexpr QByteArrayView kSetCookie          = "Set-Cookie";
inline constexpr QByteArrayView kUserAgent          = "User-Agent";

} // namespace QCurl::httpheaders

#endif // QCNETWORKHTTPHEADERS_H
