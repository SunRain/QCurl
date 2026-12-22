#ifndef QCURL_TESTS_LIBCURL_CONSISTENCY_LC_NATIVE_TLS_TRACE_H
#define QCURL_TESTS_LIBCURL_CONSISTENCY_LC_NATIVE_TLS_TRACE_H

#include <curl/curl.h>
#include <fstream>
#include <string>
#include <string_view>

/** 独立记录 native 客户端的协议证据，不从服务端或预期结果补值。 */
class NativeTlsTrace
{
public:
    /** 只在测试显式开启时装配 debug callback，并保存实际请求路由。 */
    bool configure(CURL *curl, const std::string &url, const std::string &proxyScheme);
    /** 在真实 perform 完成后查询原生秒数；getinfo 失败保留空值及实际查询码。 */
    bool recordResult(CURL *curl, CURLcode result);
    /** 返回采集文件状态；禁用 trace 时不伪造协议观察。 */
    bool good() const;

private:
    static int debugCallback(CURL *, curl_infotype type, char *data, size_t size, void *context);
    void append(curl_infotype type, std::string_view text);
    std::ofstream m_output;
    CURL *m_handle = nullptr;
    bool m_enabled = false;
};

#endif // QCURL_TESTS_LIBCURL_CONSISTENCY_LC_NATIVE_TLS_TRACE_H
