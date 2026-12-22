#include "lc_native_tls_trace.h"

#include "lc_client_trace.h"

#include <cstdlib>
#include <string_view>

namespace {

std::string jsonString(std::string_view value)
{
    std::string result = "\"";
    for (const unsigned char ch : value) {
        if (ch == '\\' || ch == '"') {
            result += '\\';
        }
        if (ch == '\r' || ch == '\n') {
            continue;
        }
        if (ch < 0x20) {
            result += ' ';
        } else {
            result += static_cast<char>(ch);
        }
    }
    return result + "\"";
}

} // namespace

bool NativeTlsTrace::configure(CURL *curl, const std::string &url, const std::string &proxyScheme)
{
    std::ofstream diagnostic("native_diagnostics.json", std::ios::trunc);
    diagnostic << "{\"curlcode\":null,\"http_code\":null,"
                  "\"libcurl_retry_after_seconds\":null,\"retry_after_query_code\":null}\n";
    diagnostic.close();
    if (!diagnostic.good()) {
        return false;
    }
    const char *enabled = std::getenv("QCURL_LC_TLS_TRACE");
    m_enabled           = enabled && std::string_view(enabled) == "1";
    if (!m_enabled) {
        return true;
    }
    m_handle = curl;
    m_output.open("tls_client_trace.jsonl", std::ios::trunc);
    std::ofstream route("tls_client_route.json", std::ios::trunc);
    const bool https = url.rfind("https://", 0) == 0;
    route << "{\"origin_scheme\":" << jsonString(https ? "https" : "http")
          << ",\"proxy_scheme\":" << jsonString(proxyScheme)
          << ",\"tunnel\":" << (https && !proxyScheme.empty() ? "true" : "false") << "}\n";
    route.close();
    return m_output.good() && route.good()
           && curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, &NativeTlsTrace::debugCallback)
                  == CURLE_OK
           && curl_easy_setopt(curl, CURLOPT_DEBUGDATA, this) == CURLE_OK
           && curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L) == CURLE_OK;
}

int NativeTlsTrace::debugCallback(
    CURL *handle, curl_infotype type, char *data, size_t size, void *context)
{
    auto *self = static_cast<NativeTlsTrace *>(context);
    if (self && handle == self->m_handle
        && (type == CURLINFO_TEXT || type == CURLINFO_HEADER_IN || type == CURLINFO_HEADER_OUT)) {
        self->append(type, std::string_view(data, size));
    }
    return 0;
}

void NativeTlsTrace::append(curl_infotype type, std::string_view text)
{
    const auto line = qcurl::lc::sanitizedClientTrace(type, text);
    if (!line) {
        return;
    }
    m_output << "{\"source\":\"native.primary_easy.debug_callback\",\"kind\":"
             << jsonString(line->kind) << ",\"text\":" << jsonString(line->text) << "}\n";
    m_output.flush();
}

bool NativeTlsTrace::recordResult(CURL *curl, CURLcode result)
{
    long httpCode           = 0;
    curl_off_t retryAfter   = 0;
    const auto statusResult = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    const auto retryResult  = curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &retryAfter);
    std::ofstream output("native_diagnostics.json", std::ios::trunc);
    output << "{\"curlcode\":" << static_cast<int>(result) << ",\"http_code\":";
    output << (statusResult == CURLE_OK ? std::to_string(httpCode) : "null");
    output << ",\"libcurl_retry_after_seconds\":"
           << (retryResult == CURLE_OK ? std::to_string(retryAfter) : "null")
           << ",\"retry_after_query_code\":" << static_cast<int>(retryResult) << "}\n";
    output.close();
    return output.good() && good();
}

bool NativeTlsTrace::good() const
{
    return !m_enabled || m_output.good();
}
