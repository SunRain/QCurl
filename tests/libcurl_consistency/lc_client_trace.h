#ifndef QCURL_TESTS_LIBCURL_CONSISTENCY_LC_CLIENT_TRACE_H
#define QCURL_TESTS_LIBCURL_CONSISTENCY_LC_CLIENT_TRACE_H

#include <algorithm>
#include <curl/curl.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace qcurl::lc {

struct ClientTraceLine
{
    std::string_view kind;
    std::string text;
};

inline bool traceStartsWith(std::string_view text, std::string_view prefix)
{
    return text.substr(0, prefix.size()) == prefix;
}

inline bool isTlsVersion(std::string_view text)
{
    return text == "TLSv1" || text == "TLSv1.0" || text == "TLSv1.1" || text == "TLSv1.2"
           || text == "TLSv1.3";
}

inline bool isHttpVersion(std::string_view text)
{
    return text == "HTTP/1.0" || text == "HTTP/1.1" || text == "HTTP/2" || text == "HTTP/3";
}

inline std::string tlsConnectionText(std::string_view line)
{
    constexpr std::string_view prefix = "SSL connection using ";
    if (!traceStartsWith(line, prefix)) {
        return {};
    }
    const auto parameters = line.substr(prefix.size());
    const auto versionEnd = parameters.find(" / ");
    if (versionEnd == std::string_view::npos || !isTlsVersion(parameters.substr(0, versionEnd))) {
        return {};
    }
    const auto remaining   = parameters.substr(versionEnd + 3);
    const auto cipher      = remaining.substr(0, remaining.find(" / "));
    const bool validCipher = !cipher.empty() && cipher.size() <= 128
                             && std::all_of(cipher.begin(), cipher.end(), [](unsigned char ch) {
                                    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
                                           || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
                                });
    return validCipher ? std::string(prefix) + std::string(parameters.substr(0, versionEnd)) + " / "
                             + std::string(cipher)
                       : std::string();
}

inline std::string sanitizedTlsText(std::string_view line)
{
    // 这两条失败文本分别表示中止和继续，完整静态句不能被同一前缀吞并。
    if (line == "SSL certificate verification failed"
        || line == "SSL certificate verification failed, continuing anyway!"
        || line == "SSL certificate verified via OpenSSL.") {
        return std::string(line);
    }
    constexpr std::string_view prefixes[]{
        "SSL certificate problem:",
        "SSL certificate OpenSSL verify result:",
        "TLS connect error:",
        "OpenSSL SSL_read:",
        "OpenSSL SSL_write:",
        "failed setting cipher list:",
        "could not load PEM client certificate",
        "unable to set private key file:",
        "SSL: public key does not match pinned public key",
    };
    for (const auto prefix : prefixes) {
        if (traceStartsWith(line, prefix)
            && (line.size() == prefix.size() || line[prefix.size()] == ' '
                || line[prefix.size()] == ',' || line[prefix.size()] == ':')) {
            return std::string(prefix);
        }
    }
    const auto versionEnd = line.find(' ');
    if (versionEnd != std::string_view::npos && isTlsVersion(line.substr(0, versionEnd))) {
        for (const std::string_view suffix : {" (IN), TLS handshake,",
                                              " (OUT), TLS handshake,",
                                              " (IN), TLS alert,",
                                              " (OUT), TLS alert,"}) {
            if (traceStartsWith(line.substr(versionEnd), suffix)) {
                return std::string(line.substr(0, versionEnd + suffix.size()));
            }
        }
    }
    return tlsConnectionText(line);
}

inline std::string sanitizedHttpTrace(curl_infotype type, std::string_view line)
{
    if (type == CURLINFO_HEADER_IN) {
        const auto separator = line.find(' ');
        if (separator == std::string_view::npos || !isHttpVersion(line.substr(0, separator))) {
            return {};
        }
        const auto status = line.substr(separator + 1);
        if (status.size() < 3 || (status.size() > 3 && status[3] != ' ')
            || !std::all_of(status.begin(), status.begin() + 3, [](char ch) {
                   return ch >= '0' && ch <= '9';
               })) {
            return {};
        }
        return std::string(line.substr(0, separator + 4));
    }
    const auto methodEnd    = line.find(' ');
    const auto versionStart = line.rfind(' ');
    if (methodEnd == std::string_view::npos || versionStart <= methodEnd
        || !isHttpVersion(line.substr(versionStart + 1))) {
        return {};
    }
    constexpr std::string_view
        methods[]{"CONNECT", "GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS", "TRACE"};
    for (const auto method : methods) {
        if (line.substr(0, methodEnd) == method) {
            return std::string(method) + " <target> " + std::string(line.substr(versionStart + 1));
        }
    }
    return {};
}

/** 两端独立 callback 共用清洗；只认完整可信行的静态前缀，不从参数中的词语推断阶段。 */
inline std::optional<ClientTraceLine> sanitizedClientTrace(curl_infotype type, std::string_view raw)
{
    if (type != CURLINFO_TEXT && type != CURLINFO_HEADER_IN && type != CURLINFO_HEADER_OUT) {
        return std::nullopt;
    }
    const auto end = raw.find('\n');
    if (end == std::string_view::npos || (type == CURLINFO_TEXT && end + 1 != raw.size())) {
        return std::nullopt;
    }
    auto line = raw.substr(0, end);
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }
    const auto start = line.find_first_not_of(" \t");
    if (start == std::string_view::npos) {
        return std::nullopt;
    }
    line.remove_prefix(start);
    line = line.substr(0, line.find_last_not_of(" \t") + 1);
    if ((line.size() >= 3 && line.substr(line.size() - 3) == "...")
        || std::any_of(line.begin(), line.end(), [](unsigned char ch) { return ch < 0x20; })) {
        return std::nullopt;
    }
    auto text = type == CURLINFO_TEXT ? sanitizedTlsText(line) : sanitizedHttpTrace(type, line);
    if (text.empty()) {
        return std::nullopt;
    }
    const auto kind = type == CURLINFO_TEXT        ? "text"
                      : type == CURLINFO_HEADER_IN ? "header_in"
                                                   : "header_out";
    return ClientTraceLine{kind, std::move(text)};
}

} // namespace qcurl::lc

#endif // QCURL_TESTS_LIBCURL_CONSISTENCY_LC_CLIENT_TRACE_H
