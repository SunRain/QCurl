/**
 * @file
 * @brief 应用 method、body size、请求头与传输限速规则。
 */

#include "QCCurlHandleManager.h"
#include "private/QCReplyCurlConfiguration_p.h"

#include <limits>

namespace QCurl::Internal {

ReplyCurlConfigurationResult QCReplyCurlConfiguration::applyMethod(CURL *easy) const
{
    ReplyCurlConfigurationResult result;
    const auto setFlag = [&](bool enabled, CurlOptions::Option option) {
        return !enabled
               || required(CurlOptions::setEnabled(easy, option.id, true), option.name, result);
    };
    if (!setFlag(m_plan.setNoBody, QCURL_CURL_OPTION(CURLOPT_NOBODY))
        || !setFlag(m_plan.setHttpGet, QCURL_CURL_OPTION(CURLOPT_HTTPGET))
        || !setFlag(m_plan.setPost, QCURL_CURL_OPTION(CURLOPT_POST))
        || !setFlag(m_plan.setUpload, QCURL_CURL_OPTION(CURLOPT_UPLOAD))) {
        return result;
    }
    if (!m_plan.customRequest.isEmpty()) {
        Q_UNUSED(requiredOption(easy,
                                QCURL_CURL_OPTION(CURLOPT_CUSTOMREQUEST),
                                m_plan.customRequest.constData(),
                                result));
    }
    return result;
}

ReplyCurlConfigurationResult QCReplyCurlConfiguration::applyTransferBody(CURL *easy,
                                                                         qint64 bodySourceSize) const
{
    ReplyCurlConfigurationResult result;
    switch (m_plan.transferMode) {
        case CurlTransferMode::None:
            break;
        case CurlTransferMode::InlineBytes:
            if (requiredOption(easy,
                               QCURL_CURL_OPTION(CURLOPT_POSTFIELDS),
                               m_plan.normalized.body.inlineBytes.constData(),
                               result)) {
                Q_UNUSED(requiredOption(easy,
                                        QCURL_CURL_OPTION(CURLOPT_POSTFIELDSIZE_LARGE),
                                        static_cast<curl_off_t>(m_plan.bodySizeBytes),
                                        result));
            }
            break;
        case CurlTransferMode::RequestBodySource:
            if (m_plan.setPost) {
                if (requiredOption(easy,
                                   QCURL_CURL_OPTION(CURLOPT_POSTFIELDS),
                                   static_cast<const char *>(nullptr),
                                   result)) {
                    Q_UNUSED(requiredOption(easy,
                                            QCURL_CURL_OPTION(CURLOPT_POSTFIELDSIZE_LARGE),
                                            static_cast<curl_off_t>(bodySourceSize),
                                            result));
                }
            } else if (m_plan.setUpload) {
                Q_UNUSED(requiredOption(easy,
                                        QCURL_CURL_OPTION(CURLOPT_INFILESIZE_LARGE),
                                        static_cast<curl_off_t>(bodySourceSize),
                                        result));
            }
            break;
    }
    return result;
}

void QCReplyCurlConfiguration::configureExpectContinueTimeout(
    CURL *easy, ReplyCurlConfigurationResult &result) const
{
    const auto &normalized = m_plan.normalized;
    const auto timeout     = normalized.request.expect100ContinueTimeout();
    if (!timeout) {
        return;
    }
    if ((normalized.method != HttpMethod::Put && normalized.method != HttpMethod::Post)
        || !m_plan.hasRequestBody) {
        warn(result,
             QStringLiteral("Request configuration: Expect: 100-continue timeout only applies to "
                            "PUT/POST with a body; "
                            "ignored"));
        return;
    }
    const long long milliseconds = static_cast<long long>(timeout->count());
    if (milliseconds < 0) {
        warn(result,
             QStringLiteral(
                 "Request configuration: Expect: 100-continue timeout must be >= 0 (ignored)"));
        return;
    }
    const long maximum = std::numeric_limits<long>::max();
    const long value   = milliseconds > static_cast<long long>(maximum)
                             ? maximum
                             : static_cast<long>(milliseconds);
    if (milliseconds > static_cast<long long>(maximum)) {
        warn(result,
             QStringLiteral("Request configuration: Expect: 100-continue timeout is too large; "
                            "clamped to LONG_MAX ms"));
    }
    optionalOption(easy, QCURL_CURL_OPTION(CURLOPT_EXPECT_100_TIMEOUT_MS), value, result);
}

bool QCReplyCurlConfiguration::appendRequestHeaders(QCCurlHandleManager &handle,
                                                    ReplyCurlConfigurationResult &result) const
{
    const auto &request = m_plan.normalized.request;
    const auto headers  = request.rawHeaders();
    for (const auto &[name, value] : headers) {
        const QByteArray line = name + QByteArrayLiteral(": ") + value;
        if (!handle.appendHeader(line)) {
            result.failure = QStringLiteral("Failed to append CURLOPT_HTTPHEADER");
            return false;
        }
    }
    return !handle.headerList()
           || requiredOption(handle.handle(),
                             QCURL_CURL_OPTION(CURLOPT_HTTPHEADER),
                             handle.headerList(),
                             result);
}

bool QCReplyCurlConfiguration::configureReferer(CURL *easy,
                                                ReplyCurlConfigurationResult &result) const
{
    if (m_policy.diagnostics.refererConflict) {
        warn(result,
             QStringLiteral(
                 "Request configuration conflict: an explicit Referer header is set; ignoring "
                 "request.setReferer(...)"));
    }
    const auto &referer = requestPolicy().headers.referer;
    return !referer
           || requiredOption(easy, QCURL_CURL_OPTION(CURLOPT_REFERER), referer->constData(), result);
}

void QCReplyCurlConfiguration::appendAcceptEncodingConflictWarning(
    ReplyCurlConfigurationResult &result) const
{
    if (m_policy.diagnostics.encodingConflict) {
        warn(result,
             QStringLiteral(
                 "Request configuration conflict: an explicit Accept-Encoding header is set; "
                 "ignoring "
                 "autoDecompression/acceptedEncodings (automatic decompression is disabled)"));
    }
}

bool QCReplyCurlConfiguration::configureAcceptEncoding(CURL *easy,
                                                       ReplyCurlConfigurationResult &result) const
{
    appendAcceptEncodingConflictWarning(result);
    const auto &encoding = requestPolicy().headers.acceptEncoding;
    return !encoding
           || requiredOption(easy,
                             QCURL_CURL_OPTION(CURLOPT_ACCEPT_ENCODING),
                             encoding->constData(),
                             result);
}

bool QCReplyCurlConfiguration::configureTransferLimits(CURL *easy,
                                                       ReplyCurlConfigurationResult &result) const
{
    const auto &transfer = requestPolicy().transfer;
    return (!transfer.downloadBytesPerSecond
            || requiredOption(easy,
                              QCURL_CURL_OPTION(CURLOPT_MAX_RECV_SPEED_LARGE),
                              *transfer.downloadBytesPerSecond,
                              result))
           && (!transfer.uploadBytesPerSecond
               || requiredOption(easy,
                                 QCURL_CURL_OPTION(CURLOPT_MAX_SEND_SPEED_LARGE),
                                 *transfer.uploadBytesPerSecond,
                                 result));
}

ReplyCurlConfigurationResult QCReplyCurlConfiguration::applyHeadersAndLimits(
    QCCurlHandleManager &handle)
{
    ReplyCurlConfigurationResult result;
    configureExpectContinueTimeout(handle.handle(), result);
    const bool configured = appendRequestHeaders(handle, result)
                            && configureReferer(handle.handle(), result)
                            && configureAcceptEncoding(handle.handle(), result)
                            && configureTransferLimits(handle.handle(), result);
    Q_UNUSED(configured);
    return result;
}

ReplyCurlConfigurationResult QCReplyCurlConfiguration::mockConflictWarnings() const
{
    ReplyCurlConfigurationResult result;
    appendAcceptEncodingConflictWarning(result);
    return result;
}

} // namespace QCurl::Internal
