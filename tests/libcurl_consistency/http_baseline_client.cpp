#include "cli_parse.h"
#include "lc_native_tls_trace.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

struct Args
{
    std::string proto  = "http/1.1";
    std::string method = "GET";
    std::string url;
    std::vector<std::string> resolveEntries;
    std::vector<std::string> connectToEntries;
    std::optional<std::string> allowedProtocols;
    std::optional<std::string> allowedRedirProtocols;
    std::optional<curl_off_t> maxRecvSpeed;
    std::optional<curl_off_t> maxSendSpeed;
    std::string outFile       = "download_0.data";
    std::string headerOutFile = "response_headers_0.data";
    std::string progressOutFile;
    std::optional<std::string> acceptEncoding; // "gzip,br" | ""(all)
    std::vector<std::string> headers;
    std::string user;
    std::string pass;
    std::string httpAuth; // basic | any | anysafe
    bool unrestrictedAuth = false;
    std::string proxy;
    std::string proxyType = "http";
    std::string proxyUser;
    std::string proxyPass;
    std::string cookieFile;
    std::string cookieJar;
    std::string caInfo;
    std::string clientCert;
    std::string clientKey;
    std::string clientKeyPassword;
    std::string tlsMinVersion;
    std::string cipherList;
    std::string tls13Ciphers;
    std::string forcedUnsupportedOption;
    std::string ipResolve;
    bool proxySecure     = false;
    bool proxyVerifyPeer = true;
    bool proxyVerifyHost = true;
    std::string proxyCaInfo;
    std::string proxyTlsMinVersion;
    std::string proxyCipherList;
    std::string proxyTls13Ciphers;
    std::string pinnedPublicKey;
    bool multipartDemo  = false;
    bool followLocation = false;
    long maxRedirs      = 10;
    bool autoReferer    = false;
    std::optional<long> postRedir;
    std::string referer;
    bool streamBody         = false;
    bool seekableBody       = false;
    bool unknownSize        = false;
    bool verifyPeer         = false;
    bool verifyHost         = false;
    long connectTimeoutMs   = -1;
    long totalTimeoutMs     = -1;
    long expect100TimeoutMs = -1;
    long lowSpeedTimeS      = -1;
    long lowSpeedLimit      = -1;
    long abortAfterBytes    = -1;
    long dataSize           = -1;
    int repeat              = 1;
    bool expect100Continue  = false;
};

struct CurlSlistDeleter
{
    void operator()(curl_slist *p) const
    {
        if (p) {
            curl_slist_free_all(p);
        }
    }
};
using CurlSlistPtr = std::unique_ptr<curl_slist, CurlSlistDeleter>;

struct TransferSummary
{
    curl_off_t dlNowMax   = 0;
    curl_off_t dlTotalMax = 0;
    curl_off_t ulNowMax   = 0;
    curl_off_t ulTotalMax = 0;
    curl_off_t dlPrev     = -1;
    curl_off_t ulPrev     = -1;
    bool dlMonotonic      = true;
    bool ulMonotonic      = true;
    int dlEvents          = 0;
    int ulEvents          = 0;
};

struct ProgressContext
{
    curl_off_t abortAfterBytes = -1;
    bool enableAbort           = false;
    bool enableRecord          = false;
    TransferSummary summary;
};

std::optional<long> httpVersionOption(const std::string &proto)
{
    if (proto == "http/1.1") {
        return CURL_HTTP_VERSION_1_1;
    }
    if (proto == "h2") {
        return CURL_HTTP_VERSION_2TLS;
    }
    if (proto == "h3") {
        return CURL_HTTP_VERSION_3;
    }
    if (proto == "h3-only") {
        return CURL_HTTP_VERSION_3ONLY;
    }
    return std::nullopt;
}

const char *httpVersionName(long version)
{
    switch (version) {
        case CURL_HTTP_VERSION_1_0:
            return "http/1.0";
        case CURL_HTTP_VERSION_1_1:
            return "http/1.1";
        case CURL_HTTP_VERSION_2_0:
        case CURL_HTTP_VERSION_2TLS:
            return "h2";
        case CURL_HTTP_VERSION_3:
            return "h3";
        case CURL_HTTP_VERSION_3ONLY:
            return "h3-only";
        case CURL_HTTP_VERSION_NONE:
            return "none";
        default:
            return "unknown";
    }
}

std::optional<long> tlsMinValue(const std::string &value)
{
    if (value.empty()) {
        return std::nullopt;
    }
    if (value == "tls1.0") {
        return CURL_SSLVERSION_TLSv1_0;
    }
    if (value == "tls1.1") {
        return CURL_SSLVERSION_TLSv1_1;
    }
    if (value == "tls1.2") {
        return CURL_SSLVERSION_TLSv1_2;
    }
#ifdef CURL_SSLVERSION_TLSv1_3
    if (value == "tls1.3") {
        return CURL_SSLVERSION_TLSv1_3;
    }
#endif
    return std::nullopt;
}

bool setTlsPolicy(CURL *curl,
                  const std::string &minimum,
                  const std::string &cipherList,
                  const std::string &tls13Ciphers,
                  bool proxy,
                  const std::string &forcedUnsupportedOption)
{
    const auto version = tlsMinValue(minimum);
    if (!minimum.empty() && !version.has_value()) {
        std::cerr << "unsupported TLS minimum version: " << minimum << "\n";
        return false;
    }
    if (version.has_value()) {
        const CURLoption option = proxy ? CURLOPT_PROXY_SSLVERSION : CURLOPT_SSLVERSION;
        const char *optionName  = proxy ? "CURLOPT_PROXY_SSLVERSION" : "CURLOPT_SSLVERSION";
        if (forcedUnsupportedOption == optionName) {
            std::cerr << "forced unsupported option: " << optionName << "\n";
            return false;
        }
        const CURLcode rc = curl_easy_setopt(curl, option, version.value());
        if (rc == CURLE_UNKNOWN_OPTION || rc == CURLE_NOT_BUILT_IN) {
            std::cerr << "unsupported TLS minimum version option\n";
            return false;
        }
        if (rc != CURLE_OK) {
            std::cerr << "TLS minimum version option failed: " << curl_easy_strerror(rc) << "\n";
            return false;
        }
    }

    if (!cipherList.empty()) {
        const CURLoption option = proxy ? CURLOPT_PROXY_SSL_CIPHER_LIST : CURLOPT_SSL_CIPHER_LIST;
        const char *optionName  = proxy ? "CURLOPT_PROXY_SSL_CIPHER_LIST"
                                        : "CURLOPT_SSL_CIPHER_LIST";
        if (forcedUnsupportedOption == optionName) {
            std::cerr << "forced unsupported option: " << optionName << "\n";
            return false;
        }
        const CURLcode rc = curl_easy_setopt(curl, option, cipherList.c_str());
        if (rc == CURLE_UNKNOWN_OPTION || rc == CURLE_NOT_BUILT_IN) {
            std::cerr << "unsupported TLS cipher-list option\n";
            return false;
        }
        if (rc != CURLE_OK) {
            std::cerr << "TLS cipher-list option failed: " << curl_easy_strerror(rc) << "\n";
            return false;
        }
    }

    if (!tls13Ciphers.empty()) {
        const CURLoption option = proxy ? CURLOPT_PROXY_TLS13_CIPHERS : CURLOPT_TLS13_CIPHERS;
        const char *optionName  = proxy ? "CURLOPT_PROXY_TLS13_CIPHERS" : "CURLOPT_TLS13_CIPHERS";
        if (forcedUnsupportedOption == optionName) {
            std::cerr << "forced unsupported option: " << optionName << "\n";
            return false;
        }
        const CURLcode rc = curl_easy_setopt(curl, option, tls13Ciphers.c_str());
        if (rc == CURLE_UNKNOWN_OPTION || rc == CURLE_NOT_BUILT_IN) {
            std::cerr << "unsupported TLS 1.3 cipher-list option\n";
            return false;
        }
        if (rc != CURLE_OK) {
            std::cerr << "TLS 1.3 cipher-list option failed: " << curl_easy_strerror(rc) << "\n";
            return false;
        }
    }
    return true;
}

int xferInfoCallback(
    void *userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    auto *ctx = static_cast<ProgressContext *>(userdata);
    if (!ctx) {
        return 0;
    }

    if (ctx->enableRecord) {
        if (ctx->summary.dlPrev >= 0 && dlnow < ctx->summary.dlPrev) {
            ctx->summary.dlMonotonic = false;
        }
        if (ctx->summary.ulPrev >= 0 && ulnow < ctx->summary.ulPrev) {
            ctx->summary.ulMonotonic = false;
        }
        ctx->summary.dlPrev = dlnow;
        ctx->summary.ulPrev = ulnow;

        if (dlnow > ctx->summary.dlNowMax) {
            ctx->summary.dlNowMax = dlnow;
        }
        if (dltotal > ctx->summary.dlTotalMax) {
            ctx->summary.dlTotalMax = dltotal;
        }
        if (ulnow > ctx->summary.ulNowMax) {
            ctx->summary.ulNowMax = ulnow;
        }
        if (ultotal > ctx->summary.ulTotalMax) {
            ctx->summary.ulTotalMax = ultotal;
        }

        ++ctx->summary.dlEvents;
        ++ctx->summary.ulEvents;
    }

    if (ctx->enableAbort && ctx->abortAfterBytes > 0 && dlnow >= ctx->abortAfterBytes) {
        return 1; // 中止传输（CURLE_ABORTED_BY_CALLBACK）
    }
    return 0;
}

size_t writeCallback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    auto *out = static_cast<std::ofstream *>(userdata);
    if (!out || !out->is_open()) {
        return 0;
    }
    const size_t total = size * nmemb;
    if (total == 0) {
        return 0;
    }
    out->write(ptr, static_cast<std::streamsize>(total));
    if (!out->good()) {
        return 0;
    }
    return total;
}

size_t headerCallback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    auto *buf = static_cast<std::string *>(userdata);
    if (!buf) {
        return 0;
    }
    const size_t total = size * nmemb;
    if (total == 0) {
        return 0;
    }
    buf->append(ptr, total);
    return total;
}

std::string attemptFileName(const std::string &path, int attempt)
{
    const std::size_t separator = path.find_last_of("/\\");
    const std::size_t extension = path.find_last_of('.');
    const std::size_t suffixAt = extension != std::string::npos
                                         && (separator == std::string::npos || extension > separator)
                                     ? extension
                                     : path.size();
    return path.substr(0, suffixAt) + "_attempt_" + std::to_string(attempt) + path.substr(suffixAt);
}

bool copyBinaryFile(const std::string &sourcePath, const std::string &destinationPath)
{
    std::error_code error;
    return std::filesystem::copy_file(sourcePath,
                                      destinationPath,
                                      std::filesystem::copy_options::overwrite_existing,
                                      error)
           && !error;
}

bool writeBinaryFile(const std::string &path, const std::string &data)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(data.data(), static_cast<std::streamsize>(data.size()));
    output.close();
    return output.good();
}

struct BodyStream
{
    const char *data   = nullptr;
    std::size_t len    = 0;
    std::size_t offset = 0;

    void reset() { offset = 0; }

    std::size_t remaining() const
    {
        if (offset >= len) {
            return 0;
        }
        return len - offset;
    }
};

size_t readBodyCallback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    auto *ctx = static_cast<BodyStream *>(userdata);
    if (!ctx || !ptr) {
        return 0;
    }
    const std::size_t max = size * nmemb;
    if (max == 0) {
        return 0;
    }
    const std::size_t remain = ctx->remaining();
    if (remain == 0) {
        return 0;
    }
    const std::size_t n = std::min(max, remain);
    std::memcpy(ptr, ctx->data + ctx->offset, n);
    ctx->offset += n;
    return n;
}

int seekBodyCallback(void *userdata, curl_off_t offset, int origin)
{
    auto *ctx = static_cast<BodyStream *>(userdata);
    if (!ctx) {
        return CURL_SEEKFUNC_FAIL;
    }

    curl_off_t base = 0;
    if (origin == SEEK_SET) {
        base = 0;
    } else if (origin == SEEK_CUR) {
        base = static_cast<curl_off_t>(ctx->offset);
    } else if (origin == SEEK_END) {
        base = static_cast<curl_off_t>(ctx->len);
    } else {
        return CURL_SEEKFUNC_FAIL;
    }

    const curl_off_t next = base + offset;
    if (next < 0 || next > static_cast<curl_off_t>(ctx->len)) {
        return CURL_SEEKFUNC_FAIL;
    }
    ctx->offset = static_cast<std::size_t>(next);
    return CURL_SEEKFUNC_OK;
}

std::string toUpperAscii(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::toupper(c)));
    }
    return out;
}

std::string toLowerAscii(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::optional<unsigned long> httpAuthMask(const std::string &s)
{
    const std::string v = toLowerAscii(s);
    if (v == "basic") {
        return CURLAUTH_BASIC;
    }
    if (v == "any") {
        return CURLAUTH_ANY;
    }
    if (v == "anysafe") {
        return CURLAUTH_ANYSAFE;
    }
    return std::nullopt;
}

std::optional<Args> parseArgs(int argc, char **argv)
{
    Args out;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-V" && i + 1 < argc) {
            out.proto = argv[++i];
            continue;
        }
        if (arg == "--method" && i + 1 < argc) {
            out.method = toUpperAscii(argv[++i]);
            continue;
        }
        if (arg == "--multipart-demo") {
            out.multipartDemo = true;
            out.method        = "POST";
            continue;
        }
        if (arg == "--stream-body") {
            out.streamBody = true;
            continue;
        }
        if (arg == "--seekable-body") {
            out.seekableBody = true;
            continue;
        }
        if (arg == "--unknown-size") {
            out.unknownSize = true;
            continue;
        }
        if (arg == "--out" && i + 1 < argc) {
            out.outFile = argv[++i];
            continue;
        }
        if (arg == "--header-out" && i + 1 < argc) {
            out.headerOutFile = argv[++i];
            continue;
        }
        if (arg == "--progress-out" && i + 1 < argc) {
            out.progressOutFile = argv[++i];
            continue;
        }
        if (arg == "--user" && i + 1 < argc) {
            out.user = argv[++i];
            continue;
        }
        if (arg == "--pass" && i + 1 < argc) {
            out.pass = argv[++i];
            continue;
        }
        if (arg == "--httpauth" && i + 1 < argc) {
            out.httpAuth = argv[++i];
            continue;
        }
        if (arg == "--unrestricted-auth") {
            out.unrestrictedAuth = true;
            continue;
        }
        if (arg == "--proxy" && i + 1 < argc) {
            out.proxy = argv[++i];
            continue;
        }
        if (arg == "--proxy-type" && i + 1 < argc) {
            out.proxyType = argv[++i];
            continue;
        }
        if (arg == "--proxy-user" && i + 1 < argc) {
            out.proxyUser = argv[++i];
            continue;
        }
        if (arg == "--proxy-pass" && i + 1 < argc) {
            out.proxyPass = argv[++i];
            continue;
        }
        if (arg == "--cookiefile" && i + 1 < argc) {
            out.cookieFile = argv[++i];
            continue;
        }
        if (arg == "--cookiejar" && i + 1 < argc) {
            out.cookieJar = argv[++i];
            continue;
        }
        if (arg == "--cainfo" && i + 1 < argc) {
            out.caInfo = argv[++i];
            continue;
        }
        if (arg == "--cert" && i + 1 < argc) {
            out.clientCert = argv[++i];
            continue;
        }
        if (arg == "--key" && i + 1 < argc) {
            out.clientKey = argv[++i];
            continue;
        }
        if (arg == "--key-pass" && i + 1 < argc) {
            out.clientKeyPassword = argv[++i];
            continue;
        }
        if (arg == "--tls-min" && i + 1 < argc) {
            out.tlsMinVersion = argv[++i];
            continue;
        }
        if (arg == "--cipher-list" && i + 1 < argc) {
            out.cipherList = argv[++i];
            continue;
        }
        if (arg == "--tls13-ciphers" && i + 1 < argc) {
            out.tls13Ciphers = argv[++i];
            continue;
        }
        if (arg == "--force-unsupported-option" && i + 1 < argc) {
            out.forcedUnsupportedOption = argv[++i];
            continue;
        }
        if (arg == "--ip-resolve" && i + 1 < argc) {
            out.ipResolve = argv[++i];
            continue;
        }
        if (arg == "--proxy-secure") {
            out.proxySecure = true;
            continue;
        }
        if (arg == "--proxy-no-verify-peer") {
            out.proxyVerifyPeer = false;
            continue;
        }
        if (arg == "--proxy-no-verify-host") {
            out.proxyVerifyHost = false;
            continue;
        }
        if (arg == "--proxy-cainfo" && i + 1 < argc) {
            out.proxyCaInfo = argv[++i];
            continue;
        }
        if (arg == "--proxy-tls-min" && i + 1 < argc) {
            out.proxyTlsMinVersion = argv[++i];
            continue;
        }
        if (arg == "--proxy-cipher-list" && i + 1 < argc) {
            out.proxyCipherList = argv[++i];
            continue;
        }
        if (arg == "--proxy-tls13-ciphers" && i + 1 < argc) {
            out.proxyTls13Ciphers = argv[++i];
            continue;
        }
        if (arg == "--pinned-public-key" && i + 1 < argc) {
            out.pinnedPublicKey = argv[++i];
            continue;
        }
        if (arg == "--resolve" && i + 1 < argc) {
            out.resolveEntries.push_back(argv[++i]);
            continue;
        }
        if (arg == "--connect-to" && i + 1 < argc) {
            out.connectToEntries.push_back(argv[++i]);
            continue;
        }
        if (arg == "--allowed-protocols" && i + 1 < argc) {
            out.allowedProtocols = argv[++i];
            continue;
        }
        if (arg == "--allowed-redir-protocols" && i + 1 < argc) {
            out.allowedRedirProtocols = argv[++i];
            continue;
        }
        if (arg == "--max-recv-speed" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<long long>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.maxRecvSpeed = static_cast<curl_off_t>(*value);
            continue;
        }
        if (arg == "--max-send-speed" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<long long>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.maxSendSpeed = static_cast<curl_off_t>(*value);
            continue;
        }
        if (arg == "--connect-timeout-ms" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<long>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.connectTimeoutMs = *value;
            continue;
        }
        if (arg == "--timeout-ms" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<long>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.totalTimeoutMs = *value;
            continue;
        }
        if (arg == "--expect100-timeout-ms" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<long>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.expect100TimeoutMs = *value;
            continue;
        }
        if (arg == "--low-speed-time" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<long>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.lowSpeedTimeS = *value;
            continue;
        }
        if (arg == "--low-speed-limit" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<long>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.lowSpeedLimit = *value;
            continue;
        }
        if (arg == "--abort-after-bytes" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<long>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.abortAfterBytes = *value;
            continue;
        }
        if (arg == "--data-size" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<long>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.dataSize = *value;
            continue;
        }
        if (arg == "--expect100") {
            out.expect100Continue = true;
            continue;
        }
        if (arg == "--repeat" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<int>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.repeat = *value;
            continue;
        }
        if (arg == "--follow") {
            out.followLocation = true;
            continue;
        }
        if (arg == "--max-redirs" && i + 1 < argc) {
            const auto value = qcurl::lc::parseInt<long>(argv[++i]);
            if (!value.has_value()) {
                return std::nullopt;
            }
            out.maxRedirs = *value;
            continue;
        }
        if (arg == "--auto-referer") {
            out.autoReferer = true;
            continue;
        }
        if (arg == "--post-redir" && i + 1 < argc) {
            const std::string v = toLowerAscii(argv[++i]);
            if (v == "default") {
                out.postRedir.reset();
            } else if (v == "301") {
                out.postRedir = CURL_REDIR_POST_301;
            } else if (v == "302") {
                out.postRedir = CURL_REDIR_POST_302;
            } else if (v == "303") {
                out.postRedir = CURL_REDIR_POST_303;
            } else if (v == "all") {
                out.postRedir = CURL_REDIR_POST_ALL;
            } else {
                return std::nullopt;
            }
            continue;
        }
        if (arg == "--referer" && i + 1 < argc) {
            out.referer = argv[++i];
            continue;
        }
        if (arg == "--accept-encoding" && i + 1 < argc) {
            std::string v = argv[++i];
            if (toLowerAscii(v) == "all") {
                v.clear(); // 空字符串：让 libcurl 使用其内置支持的编码列表，并启用自动解压
            }
            out.acceptEncoding = v;
            continue;
        }
        if (arg == "--accept-encoding-all") {
            out.acceptEncoding = std::string();
            continue;
        }
        if (arg == "--header" && i + 1 < argc) {
            out.headers.push_back(argv[++i]);
            continue;
        }
        if (arg == "--secure") {
            out.verifyPeer = true;
            out.verifyHost = true;
            continue;
        }
        if (!arg.empty() && arg[0] == '-') {
            return std::nullopt;
        }
        out.url = arg;
    }

    if (out.url.empty()) {
        return std::nullopt;
    }
    return out;
}

int printUsage()
{
    std::cerr
        << "Usage: qcurl_lc_http_baseline [-V <http/1.1|h2|h3|h3-only>] [--out <file>]\n"
        << "  [--resolve <host:port:addr[,addr...]>] [--connect-to "
           "<host:port:connect-to-host:connect-to-port>]\n"
        << "  [--allowed-protocols <csv>] [--allowed-redir-protocols <csv>]\n"
        << "  [--max-recv-speed <bytes_per_sec>] [--max-send-speed <bytes_per_sec>]\n"
        << "  [--method <GET|HEAD|POST|PUT|PATCH|DELETE>] [--data-size <n>]\n"
        << "  [--stream-body [--seekable-body] [--unknown-size]]\n"
        << "  [--expect100]\n"
        << "  [--multipart-demo]\n"
        << "  [--header-out <file>]\n"
        << "  [--progress-out <file>] [--repeat <n>]\n"
        << "  [--user <user> --pass <pass> --httpauth <basic|any|anysafe>] [--unrestricted-auth]\n"
        << "  [--proxy <proxy_url> [--proxy-type <http|https|socks4|socks4a|socks5|socks5h>] "
           "--proxy-user <user> --proxy-pass <pass>]\n"
        << "  [--cookiefile <path>] [--cookiejar <path>]\n"
        << "  [--follow] [--max-redirs <n>]\n"
        << "  [--auto-referer] [--referer <url>] [--post-redir <default|301|302|303|all>]\n"
        << "  [--accept-encoding <csv|all>] [--accept-encoding-all] [--header <Name: Value>]\n"
        << "  [--secure] [--cainfo <path>] [--pinned-public-key <sha256//...|path>]\n"
        << "  [--cert <path> --key <path> [--key-pass <password>]]\n"
        << "  [--tls-min <tls1.0|tls1.1|tls1.2|tls1.3>] [--cipher-list <list>]\n"
        << "  [--tls13-ciphers <list>] [--ip-resolve <any|v4|v6>]\n"
        << "  [--proxy-secure] [--proxy-cainfo <path>] [--proxy-tls-min <version>]\n"
        << "  [--proxy-cipher-list <list>] [--proxy-tls13-ciphers <list>]\n"
        << "  [--proxy-no-verify-peer] [--proxy-no-verify-host]\n"
        << "  [--force-unsupported-option <option>]\n"
        << "  [--connect-timeout-ms <ms>] [--timeout-ms <ms>] [--expect100-timeout-ms <ms>]\n"
        << "  [--low-speed-time <s>] [--low-speed-limit <bytes_per_sec>]\n"
        << "  [--abort-after-bytes <n>]\n"
        << "  <url>\n";
    return 2;
}

bool isSupportedMethod(const std::string &method)
{
    return method == "GET" || method == "HEAD" || method == "POST" || method == "PUT"
           || method == "PATCH" || method == "DELETE";
}

bool writeProgressJson(const std::string &path, const TransferSummary &s)
{
    std::ofstream fp(path, std::ios::binary | std::ios::trunc);
    if (!fp.is_open()) {
        return false;
    }
    fp << "{"
       << "\"download\":{"
       << "\"monotonic\":" << (s.dlMonotonic ? "true" : "false") << ","
       << "\"now_max\":" << static_cast<long long>(s.dlNowMax) << ","
       << "\"total_max\":" << static_cast<long long>(s.dlTotalMax) << ","
       << "\"events_count\":" << s.dlEvents << "},"
       << "\"upload\":{"
       << "\"monotonic\":" << (s.ulMonotonic ? "true" : "false") << ","
       << "\"now_max\":" << static_cast<long long>(s.ulNowMax) << ","
       << "\"total_max\":" << static_cast<long long>(s.ulTotalMax) << ","
       << "\"events_count\":" << s.ulEvents << "}"
       << "}\n";
    fp.flush();
    return fp.good();
}

std::string makeMultipartDemoBinary()
{
    std::string out;
    out.resize(256);
    for (int i = 0; i < 256; ++i) {
        out[static_cast<std::size_t>(i)] = static_cast<char>(i);
    }
    return out;
}

} // namespace

int main(int argc, char **argv)
{
    const auto argsOpt = parseArgs(argc, argv);
    if (!argsOpt.has_value()) {
        return printUsage();
    }
    const Args args = *argsOpt;
    if (!isSupportedMethod(args.method)) {
        return printUsage();
    }
    if (args.repeat < 1) {
        return printUsage();
    }
    if (args.multipartDemo && args.dataSize > 0) {
        return printUsage();
    }
    if ((args.method == "GET" || args.method == "HEAD") && args.dataSize > 0) {
        return printUsage();
    }
    if (args.streamBody && args.multipartDemo) {
        return printUsage();
    }
    if (args.streamBody && !(args.method == "POST" || args.method == "PUT")) {
        return printUsage();
    }
    if (args.unknownSize && !args.streamBody) {
        return printUsage();
    }
    if (args.unknownSize && args.method != "POST") {
        return printUsage();
    }
    if (args.unknownSize && args.proto != "http/1.1") {
        return printUsage();
    }
    if (args.maxRecvSpeed.has_value() && args.maxRecvSpeed.value() < 0) {
        return printUsage();
    }
    if (args.maxSendSpeed.has_value() && args.maxSendSpeed.value() < 0) {
        return printUsage();
    }

    const CURLcode g = curl_global_init(CURL_GLOBAL_ALL);
    if (g != CURLE_OK) {
        std::cerr << "curl_global_init failed: " << curl_easy_strerror(g) << "\n";
        return 3;
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        curl_global_cleanup();
        std::cerr << "curl_easy_init failed\n";
        return 5;
    }

    NativeTlsTrace tlsTrace;
    if (!tlsTrace.configure(curl, args.url, args.proxy.empty() ? "" : args.proxyType)) {
        std::cerr << "client TLS trace configuration failed\n";
        curl_easy_cleanup(curl);
        curl_global_cleanup();
        return 8;
    }

    curl_easy_setopt(curl, CURLOPT_URL, args.url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, args.followLocation ? 1L : 0L);
    if (args.followLocation) {
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, args.maxRedirs);
        if (args.autoReferer) {
            curl_easy_setopt(curl, CURLOPT_AUTOREFERER, 1L);
        }
        if (args.postRedir.has_value()) {
            curl_easy_setopt(curl, CURLOPT_POSTREDIR, args.postRedir.value());
        }
    }
    if (!args.referer.empty()) {
        curl_easy_setopt(curl, CURLOPT_REFERER, args.referer.c_str());
    }
    if (args.acceptEncoding.has_value()) {
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, args.acceptEncoding.value().c_str());
    }
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, args.verifyPeer ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, args.verifyHost ? 2L : 0L);
    if (args.verifyPeer && !args.caInfo.empty()) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, args.caInfo.c_str());
    }
    if (!args.clientCert.empty()) {
        curl_easy_setopt(curl, CURLOPT_SSLCERT, args.clientCert.c_str());
    }
    if (!args.clientKey.empty()) {
        curl_easy_setopt(curl, CURLOPT_SSLKEY, args.clientKey.c_str());
    }
    if (!args.clientKeyPassword.empty()) {
        curl_easy_setopt(curl, CURLOPT_KEYPASSWD, args.clientKeyPassword.c_str());
    }
    if (!setTlsPolicy(curl,
                      args.tlsMinVersion,
                      args.cipherList,
                      args.tls13Ciphers,
                      false,
                      args.forcedUnsupportedOption)) {
        curl_easy_cleanup(curl);
        curl_global_cleanup();
        return 6;
    }
    if (!args.ipResolve.empty()) {
        long resolve = CURL_IPRESOLVE_WHATEVER;
        if (args.ipResolve == "v4") {
            resolve = CURL_IPRESOLVE_V4;
        } else if (args.ipResolve == "v6") {
            resolve = CURL_IPRESOLVE_V6;
        } else if (args.ipResolve != "any") {
            std::cerr << "unsupported IP resolve mode: " << args.ipResolve << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 6;
        }
        const CURLcode resolveRc = curl_easy_setopt(curl, CURLOPT_IPRESOLVE, resolve);
        if (resolveRc != CURLE_OK) {
            std::cerr << "IP resolve option failed: " << curl_easy_strerror(resolveRc) << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 6;
        }
    }
    if (!args.pinnedPublicKey.empty()) {
#if defined(LIBCURL_VERSION_NUM) && (LIBCURL_VERSION_NUM >= 0x072700)
        const CURLcode pinnedRc = curl_easy_setopt(curl,
                                                   CURLOPT_PINNEDPUBLICKEY,
                                                   args.pinnedPublicKey.c_str());
        if (pinnedRc == CURLE_UNKNOWN_OPTION || pinnedRc == CURLE_NOT_BUILT_IN) {
            std::cerr << "unsupported pinned public key (no CURLOPT_PINNEDPUBLICKEY)\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 6;
        }
        if (pinnedRc != CURLE_OK) {
            std::cerr << "curl_easy_setopt(CURLOPT_PINNEDPUBLICKEY) failed: "
                      << curl_easy_strerror(pinnedRc) << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 5;
        }
#else
        std::cerr << "unsupported pinned public key (no CURLOPT_PINNEDPUBLICKEY)\n";
        curl_easy_cleanup(curl);
        curl_global_cleanup();
        return 6;
#endif
    }

    CurlSlistPtr resolveSlist;
    CurlSlistPtr connectToSlist;
    for (const std::string &entry : args.resolveEntries) {
        curl_slist *next = curl_slist_append(resolveSlist.get(), entry.c_str());
        if (!next) {
            std::cerr << "curl_slist_append(--resolve) failed\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 5;
        }
        if (!resolveSlist) {
            resolveSlist.reset(next);
        }
    }
    for (const std::string &entry : args.connectToEntries) {
        curl_slist *next = curl_slist_append(connectToSlist.get(), entry.c_str());
        if (!next) {
            std::cerr << "curl_slist_append(--connect-to) failed\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 5;
        }
        if (!connectToSlist) {
            connectToSlist.reset(next);
        }
    }
    if (resolveSlist) {
        const CURLcode resolveRc = curl_easy_setopt(curl, CURLOPT_RESOLVE, resolveSlist.get());
        if (resolveRc != CURLE_OK) {
            std::cerr << "curl_easy_setopt(CURLOPT_RESOLVE) failed: "
                      << curl_easy_strerror(resolveRc) << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 5;
        }
    }
    if (connectToSlist) {
        const CURLcode connectToRc = curl_easy_setopt(curl,
                                                      CURLOPT_CONNECT_TO,
                                                      connectToSlist.get());
        if (connectToRc != CURLE_OK) {
            std::cerr << "curl_easy_setopt(CURLOPT_CONNECT_TO) failed: "
                      << curl_easy_strerror(connectToRc) << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 5;
        }
    }
    if (args.allowedProtocols.has_value()) {
        const CURLcode protocolsRc = curl_easy_setopt(curl,
                                                      CURLOPT_PROTOCOLS_STR,
                                                      args.allowedProtocols.value().c_str());
        if (protocolsRc == CURLE_UNKNOWN_OPTION || protocolsRc == CURLE_NOT_BUILT_IN) {
            std::cerr << "unsupported allowed-protocols (requires CURLOPT_PROTOCOLS_STR)\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 6;
        } else if (protocolsRc != CURLE_OK) {
            std::cerr << "curl_easy_setopt(CURLOPT_PROTOCOLS_STR) failed: "
                      << curl_easy_strerror(protocolsRc) << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 5;
        }
    }
    if (args.allowedRedirProtocols.has_value()) {
        const CURLcode redirRc = curl_easy_setopt(curl,
                                                  CURLOPT_REDIR_PROTOCOLS_STR,
                                                  args.allowedRedirProtocols.value().c_str());
        if (redirRc == CURLE_UNKNOWN_OPTION || redirRc == CURLE_NOT_BUILT_IN) {
            std::cerr << "unsupported allowed-redir-protocols "
                         "(requires CURLOPT_REDIR_PROTOCOLS_STR)\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 6;
        } else if (redirRc != CURLE_OK) {
            std::cerr << "curl_easy_setopt(CURLOPT_REDIR_PROTOCOLS_STR) failed: "
                      << curl_easy_strerror(redirRc) << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 5;
        }
    }
    if (args.maxRecvSpeed.has_value()) {
        const CURLcode speedRc = curl_easy_setopt(curl,
                                                  CURLOPT_MAX_RECV_SPEED_LARGE,
                                                  static_cast<curl_off_t>(
                                                      args.maxRecvSpeed.value()));
        if (speedRc == CURLE_UNKNOWN_OPTION || speedRc == CURLE_NOT_BUILT_IN) {
            std::cerr << "unsupported max recv speed (no CURLOPT_MAX_RECV_SPEED_LARGE)\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 6;
        }
        if (speedRc != CURLE_OK) {
            std::cerr << "curl_easy_setopt(CURLOPT_MAX_RECV_SPEED_LARGE) failed: "
                      << curl_easy_strerror(speedRc) << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 5;
        }
    }
    if (args.maxSendSpeed.has_value()) {
        const CURLcode speedRc = curl_easy_setopt(curl,
                                                  CURLOPT_MAX_SEND_SPEED_LARGE,
                                                  static_cast<curl_off_t>(
                                                      args.maxSendSpeed.value()));
        if (speedRc == CURLE_UNKNOWN_OPTION || speedRc == CURLE_NOT_BUILT_IN) {
            std::cerr << "unsupported max send speed (no CURLOPT_MAX_SEND_SPEED_LARGE)\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 6;
        }
        if (speedRc != CURLE_OK) {
            std::cerr << "curl_easy_setopt(CURLOPT_MAX_SEND_SPEED_LARGE) failed: "
                      << curl_easy_strerror(speedRc) << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 5;
        }
    }

    if (args.connectTimeoutMs > 0) {
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, args.connectTimeoutMs);
    }
    if (args.totalTimeoutMs > 0) {
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, args.totalTimeoutMs);
    }
    if (args.expect100TimeoutMs >= 0) {
        const CURLcode expectRc = curl_easy_setopt(curl,
                                                   CURLOPT_EXPECT_100_TIMEOUT_MS,
                                                   args.expect100TimeoutMs);
        if (expectRc == CURLE_UNKNOWN_OPTION || expectRc == CURLE_NOT_BUILT_IN) {
            std::cerr << "unsupported expect100-timeout-ms (no CURLOPT_EXPECT_100_TIMEOUT_MS)\n";
        } else if (expectRc != CURLE_OK) {
            std::cerr << "curl_easy_setopt(CURLOPT_EXPECT_100_TIMEOUT_MS) failed: "
                      << curl_easy_strerror(expectRc) << "\n";
        }
    }
    if (args.lowSpeedTimeS > 0) {
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, args.lowSpeedTimeS);
    }
    if (args.lowSpeedLimit > 0) {
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, args.lowSpeedLimit);
    }
    std::string body;
    if (args.dataSize > 0) {
        body.assign(static_cast<std::size_t>(args.dataSize), 'x');
    }
    BodyStream bodyStream;
    bodyStream.data = body.data();
    bodyStream.len  = body.size();

    curl_mime *mime     = nullptr;
    curl_slist *headers = nullptr;
    std::string multipartBinary;
    if (args.multipartDemo) {
        multipartBinary = makeMultipartDemoBinary();
        mime            = curl_mime_init(curl);
        if (!mime) {
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            std::cerr << "curl_mime_init failed\n";
            return 5;
        }

        curl_mimepart *p1 = curl_mime_addpart(mime);
        curl_mime_name(p1, "alpha");
        curl_mime_data(p1, "hello", CURL_ZERO_TERMINATED);

        curl_mimepart *p2 = curl_mime_addpart(mime);
        curl_mime_name(p2, "beta");
        curl_mime_data(p2, "world", CURL_ZERO_TERMINATED);

        curl_mimepart *p3 = curl_mime_addpart(mime);
        curl_mime_name(p3, "file");
        curl_mime_filename(p3, "a.bin");
        curl_mime_type(p3, "application/octet-stream");
        curl_mime_data(p3, multipartBinary.data(), multipartBinary.size());

        curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    }

    if (args.expect100Continue) {
        headers = curl_slist_append(headers, "Expect: 100-continue");
        if (!headers) {
            if (mime) {
                curl_mime_free(mime);
            }
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            std::cerr << "curl_slist_append failed\n";
            return 5;
        }
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }
    for (const std::string &header : args.headers) {
        headers = curl_slist_append(headers, header.c_str());
        if (!headers) {
            if (mime) {
                curl_mime_free(mime);
            }
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            std::cerr << "curl_slist_append(--header) failed\n";
            return 5;
        }
    }
    if (headers) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }

    if (args.method == "HEAD") {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (args.streamBody) {
        curl_easy_setopt(curl, CURLOPT_READFUNCTION, &readBodyCallback);
        curl_easy_setopt(curl, CURLOPT_READDATA, &bodyStream);
        if (args.seekableBody) {
            curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, &seekBodyCallback);
            curl_easy_setopt(curl, CURLOPT_SEEKDATA, &bodyStream);
        }

        if (args.method == "POST") {
            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, nullptr);
            const curl_off_t postSize = args.unknownSize ? static_cast<curl_off_t>(-1)
                                                         : static_cast<curl_off_t>(bodyStream.len);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, postSize);
        } else if (args.method == "PUT") {
            curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
            curl_easy_setopt(curl,
                             CURLOPT_INFILESIZE_LARGE,
                             static_cast<curl_off_t>(bodyStream.len));
        }
    } else if (args.method == "POST" && !args.multipartDemo) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    } else if (args.method == "PUT" || args.method == "PATCH" || args.method == "DELETE") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, args.method.c_str());
        if (!body.empty()) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
            curl_easy_setopt(curl,
                             CURLOPT_POSTFIELDSIZE_LARGE,
                             static_cast<curl_off_t>(body.size()));
        }
    }

    ProgressContext progressCtx;
    if (args.abortAfterBytes > 0) {
        progressCtx.abortAfterBytes = static_cast<curl_off_t>(args.abortAfterBytes);
        progressCtx.enableAbort     = true;
    }
    if (!args.progressOutFile.empty()) {
        progressCtx.enableRecord = true;
    }
    if (progressCtx.enableAbort || progressCtx.enableRecord) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &xferInfoCallback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progressCtx);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    }

    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &writeCallback);

    std::string headerData;
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &headerCallback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headerData);

    const auto requestedVersion = httpVersionOption(args.proto);
    if (!requestedVersion.has_value()) {
        curl_easy_cleanup(curl);
        curl_global_cleanup();
        std::cerr << "unsupported proto: " << args.proto << "\n";
        return 6;
    }
    const CURLcode versionRc = curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, *requestedVersion);
    if (versionRc != CURLE_OK) {
        std::cerr << "HTTP version configuration failed: " << curl_easy_strerror(versionRc)
                  << " stage=configuration option_curlcode=" << static_cast<int>(versionRc) << "\n";
        curl_easy_cleanup(curl);
        curl_global_cleanup();
        return 6;
    }

    if (!args.user.empty()) {
        curl_easy_setopt(curl, CURLOPT_USERNAME, args.user.c_str());
    }
    if (!args.pass.empty()) {
        curl_easy_setopt(curl, CURLOPT_PASSWORD, args.pass.c_str());
    }
    if (!args.httpAuth.empty()) {
        const auto maskOpt = httpAuthMask(args.httpAuth);
        if (!maskOpt.has_value()) {
            std::cerr << "unsupported httpauth: " << args.httpAuth << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 6;
        }
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, maskOpt.value());
    }
    if (args.unrestrictedAuth && args.followLocation) {
        curl_easy_setopt(curl, CURLOPT_UNRESTRICTED_AUTH, 1L);
    }

    if (!args.proxy.empty()) {
        curl_easy_setopt(curl, CURLOPT_PROXY, args.proxy.c_str());
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "");
        long proxyType = CURLPROXY_HTTP;
        if (args.proxyType == "http") {
            proxyType = CURLPROXY_HTTP;
        } else if (args.proxyType == "https") {
            proxyType = CURLPROXY_HTTPS;
        } else if (args.proxyType == "socks4") {
            proxyType = CURLPROXY_SOCKS4;
        } else if (args.proxyType == "socks4a") {
            proxyType = CURLPROXY_SOCKS4A;
        } else if (args.proxyType == "socks5") {
            proxyType = CURLPROXY_SOCKS5;
        } else if (args.proxyType == "socks5h" || args.proxyType == "socks5-hostname"
                   || args.proxyType == "socks5_hostname") {
            proxyType = CURLPROXY_SOCKS5_HOSTNAME;
        } else {
            std::cerr << "unsupported proxy type: " << args.proxyType << "\n";
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 6;
        }
        curl_easy_setopt(curl, CURLOPT_PROXYTYPE, proxyType);
        if (!args.proxyUser.empty()) {
            curl_easy_setopt(curl, CURLOPT_PROXYUSERNAME, args.proxyUser.c_str());
        }
        if (!args.proxyPass.empty()) {
            curl_easy_setopt(curl, CURLOPT_PROXYPASSWORD, args.proxyPass.c_str());
        }
        if (!args.proxyUser.empty() || !args.proxyPass.empty()) {
            curl_easy_setopt(curl, CURLOPT_PROXYAUTH, CURLAUTH_ANY);
        }
        if (args.proxySecure) {
            curl_easy_setopt(curl, CURLOPT_PROXY_SSL_VERIFYPEER, args.proxyVerifyPeer ? 1L : 0L);
            curl_easy_setopt(curl, CURLOPT_PROXY_SSL_VERIFYHOST, args.proxyVerifyHost ? 2L : 0L);
            if (!args.proxyCaInfo.empty()) {
                curl_easy_setopt(curl, CURLOPT_PROXY_CAINFO, args.proxyCaInfo.c_str());
            }
        }
        if (!setTlsPolicy(curl,
                          args.proxyTlsMinVersion,
                          args.proxyCipherList,
                          args.proxyTls13Ciphers,
                          true,
                          args.forcedUnsupportedOption)) {
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            return 6;
        }
    }

    if (!args.cookieFile.empty()) {
        curl_easy_setopt(curl, CURLOPT_COOKIEFILE, args.cookieFile.c_str());
    }
    if (!args.cookieJar.empty()) {
        curl_easy_setopt(curl, CURLOPT_COOKIEJAR, args.cookieJar.c_str());
    }

    CURLcode rc = CURLE_OK;
    for (int i = 0; i < args.repeat; ++i) {
        if (args.streamBody) {
            bodyStream.reset();
        }
        headerData.clear();
        const std::string attemptOutFile = args.repeat > 1 ? attemptFileName(args.outFile, i + 1)
                                                           : args.outFile;
        std::ofstream out(attemptOutFile, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            std::cerr << "failed to open output file: " << attemptOutFile << "\n";
            return 4;
        }
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
        rc = curl_easy_perform(curl);
        out.close();
        if (!out.good()) {
            curl_easy_cleanup(curl);
            curl_global_cleanup();
            std::cerr << "failed to write output file: " << attemptOutFile << "\n";
            return 4;
        }

        if (args.repeat > 1) {
            const std::string attemptHeaderFile = attemptFileName(args.headerOutFile, i + 1);
            if (!args.headerOutFile.empty() && !writeBinaryFile(attemptHeaderFile, headerData)) {
                curl_easy_cleanup(curl);
                curl_global_cleanup();
                std::cerr << "failed to write header output file: " << attemptHeaderFile << "\n";
                return 4;
            }
            if (!copyBinaryFile(attemptOutFile, args.outFile)) {
                curl_easy_cleanup(curl);
                curl_global_cleanup();
                std::cerr << "failed to copy final attempt output to: " << args.outFile << "\n";
                return 4;
            }
        }
        if (rc != CURLE_OK) {
            break;
        }
    }
    if (!tlsTrace.recordResult(curl, rc)) {
        std::cerr << "failed to write native diagnostics or TLS trace\n";
        curl_easy_cleanup(curl);
        curl_global_cleanup();
        return 8;
    }
    long httpCode                = 0;
    const CURLcode statusRc      = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    long negotiatedVersion       = CURL_HTTP_VERSION_NONE;
    const CURLcode versionInfoRc = curl_easy_getinfo(curl,
                                                     CURLINFO_HTTP_VERSION,
                                                     &negotiatedVersion);
    if (statusRc != CURLE_OK || versionInfoRc != CURLE_OK) {
        std::cerr << "HTTP result query failed\n";
        curl_easy_cleanup(curl);
        curl_global_cleanup();
        return 8;
    }
    std::cout << "requested_http_version=" << httpVersionName(*requestedVersion)
              << " negotiated_http_version=" << httpVersionName(negotiatedVersion) << "\n";

    if (!args.headerOutFile.empty() && !writeBinaryFile(args.headerOutFile, headerData)) {
        curl_easy_cleanup(curl);
        curl_global_cleanup();
        std::cerr << "failed to write header output file: " << args.headerOutFile << "\n";
        return 4;
    }

    if (mime) {
        curl_mime_free(mime);
        mime = nullptr;
    }
    if (headers) {
        curl_slist_free_all(headers);
        headers = nullptr;
    }
    curl_easy_cleanup(curl);

    std::cerr << "curlcode=" << static_cast<int>(rc) << " http_code=" << httpCode
              << " stage=null\n";

    if (!args.progressOutFile.empty()) {
        if (!writeProgressJson(args.progressOutFile, progressCtx.summary)) {
            std::cerr << "failed to write progress output file: " << args.progressOutFile << "\n";
        }
    }

    if (rc != CURLE_OK) {
        curl_global_cleanup();
        std::cerr << "curl_easy_perform failed: " << curl_easy_strerror(rc) << "\n";
        return 7;
    }

    curl_global_cleanup();
    return 0;
}
