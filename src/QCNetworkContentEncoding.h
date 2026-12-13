/**
 * @file
 * @brief 为 acceptedEncodings 配置提供常用编码名，保留自定义文本能力。
 */

#ifndef QCNETWORKCONTENTENCODING_H
#define QCNETWORKCONTENTENCODING_H

#include <QLatin1StringView>

/// 编码名称只表达请求意图；实际算法支持取决于 libcurl 构建，不保证可以解码。
namespace QCurl::contentencoding {

inline constexpr QLatin1StringView kGzip("gzip");
inline constexpr QLatin1StringView kDeflate("deflate");
inline constexpr QLatin1StringView kBrotli("br");
inline constexpr QLatin1StringView kZstd("zstd");
inline constexpr QLatin1StringView kIdentity("identity");

} // namespace QCurl::contentencoding

#endif // QCNETWORKCONTENTENCODING_H
