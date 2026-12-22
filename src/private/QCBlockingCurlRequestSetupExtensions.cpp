/**
 * @file
 * @brief 在 Blocking 既有插点应用共同代理、传输及认证策略。
 */
#include "private/QCBlockingCurlRequestSetup_p.h"

namespace QCurl::Internal {

namespace {

bool restoreProxyDefaults(CURL *handle, bool direct, RequestOptionStorage *storage)
{
    // nullptr 恢复 fresh easy 的环境默认；None 的空串则明确禁用代理。
    const char *endpoint = direct ? "" : nullptr;
    const char *unset    = nullptr;
    return applyBlockingRequestOption(handle, storage, QCURL_CURL_OPTION(CURLOPT_PROXY), endpoint)
           && applyBlockingRequestOption(handle, storage, QCURL_CURL_OPTION(CURLOPT_NOPROXY), unset)
           && applyBlockingRequestOption(handle, storage, QCURL_CURL_OPTION(CURLOPT_PROXYPORT), 0L)
           && applyBlockingRequestOption(handle,
                                         storage,
                                         QCURL_CURL_OPTION(CURLOPT_PROXYTYPE),
                                         static_cast<long>(CURLPROXY_HTTP))
           && applyBlockingRequestOption(handle,
                                         storage,
                                         QCURL_CURL_OPTION(CURLOPT_PROXYUSERNAME),
                                         unset)
           && applyBlockingRequestOption(handle,
                                         storage,
                                         QCURL_CURL_OPTION(CURLOPT_PROXYPASSWORD),
                                         unset)
           && applyBlockingRequestOption(handle,
                                         storage,
                                         QCURL_CURL_OPTION(CURLOPT_PROXYAUTH),
                                         static_cast<long>(CURLAUTH_BASIC));
}

bool configureProxyEndpoint(CURL *handle,
                            const RequestProxyEndpoint &proxy,
                            RequestOptionStorage *storage)
{
    return applyBlockingRequestOption(handle,
                                      storage,
                                      QCURL_CURL_OPTION(CURLOPT_PROXY),
                                      proxy.host.constData())
           && applyBlockingRequestOption(handle,
                                         storage,
                                         QCURL_CURL_OPTION(CURLOPT_PROXYPORT),
                                         proxy.port)
           && applyBlockingRequestOption(handle,
                                         storage,
                                         QCURL_CURL_OPTION(CURLOPT_PROXYTYPE),
                                         proxy.type)
           && applyBlockingRequestOption(handle, storage, QCURL_CURL_OPTION(CURLOPT_NOPROXY), "")
           && applyBlockingRequestOption(handle,
                                         storage,
                                         QCURL_CURL_OPTION(CURLOPT_PROXYUSERNAME),
                                         proxy.user ? proxy.user->constData() : nullptr)
           && applyBlockingRequestOption(handle,
                                         storage,
                                         QCURL_CURL_OPTION(CURLOPT_PROXYPASSWORD),
                                         proxy.password ? proxy.password->constData() : nullptr)
           && (!proxy.negotiateHttpAuth
               || applyBlockingRequestOption(handle,
                                             storage,
                                             QCURL_CURL_OPTION(CURLOPT_PROXYAUTH),
                                             static_cast<long>(CURLAUTH_ANY)));
}

} // namespace

bool configureProxyOptions(CURL *handle, const RequestPolicy &policy, RequestOptionStorage *storage)
{
    const auto &proxy = policy.proxy;
    if (!proxy || proxy->requestedType == QCNetworkProxyConfig::ProxyType::None) {
        return restoreProxyDefaults(handle, proxy.has_value(), storage);
    }
    return configureProxyEndpoint(handle, *proxy, storage);
}

bool configureTransferOptions(CURL *handle,
                              const RequestPolicy &policy,
                              RequestOptionStorage *storage)
{
    const auto &headers  = policy.headers;
    const auto &transfer = policy.transfer;
    return (!headers.referer
            || applyBlockingRequestOption(handle,
                                          storage,
                                          QCURL_CURL_OPTION(CURLOPT_REFERER),
                                          headers.referer->constData()))
           && (!headers.acceptEncoding
               || applyBlockingRequestOption(handle,
                                             storage,
                                             QCURL_CURL_OPTION(CURLOPT_ACCEPT_ENCODING),
                                             headers.acceptEncoding->constData()))
           && (!transfer.downloadBytesPerSecond
               || applyBlockingRequestOption(handle,
                                             storage,
                                             QCURL_CURL_OPTION(CURLOPT_MAX_RECV_SPEED_LARGE),
                                             *transfer.downloadBytesPerSecond))
           && (!transfer.uploadBytesPerSecond
               || applyBlockingRequestOption(handle,
                                             storage,
                                             QCURL_CURL_OPTION(CURLOPT_MAX_SEND_SPEED_LARGE),
                                             *transfer.uploadBytesPerSecond));
}

bool configureAuthOptions(CURL *handle, const RequestPolicy &policy, RequestOptionStorage *storage)
{
    const auto &headers = policy.headers;
    if (headers.credentials) {
        const auto &credentials = *headers.credentials;
        if (!applyBlockingRequestOption(handle,
                                        storage,
                                        QCURL_CURL_OPTION(CURLOPT_USERNAME),
                                        credentials.user.constData())
            || !applyBlockingRequestOption(handle,
                                           storage,
                                           QCURL_CURL_OPTION(CURLOPT_PASSWORD),
                                           credentials.password.constData())
            || !applyBlockingRequestOption(handle,
                                           storage,
                                           QCURL_CURL_OPTION(CURLOPT_HTTPAUTH),
                                           credentials.method)) {
            return false;
        }
    }
    return !headers.unrestrictedAuth
           || applyBlockingRequestOption(handle,
                                         storage,
                                         QCURL_CURL_OPTION(CURLOPT_UNRESTRICTED_AUTH),
                                         CurlOptions::kEnabled);
}

} // namespace QCurl::Internal
