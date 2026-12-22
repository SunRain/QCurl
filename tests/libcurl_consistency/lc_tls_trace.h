#ifndef QCURL_TESTS_LIBCURL_CONSISTENCY_LC_TLS_TRACE_H
#define QCURL_TESTS_LIBCURL_CONSISTENCY_LC_TLS_TRACE_H

#include <QFile>
#include <QMetaObject>
#include <QPointer>

#include <curl/curl.h>

namespace QCurl {
class QCNetworkAccessManager;
class QCNetworkReply;
class QCNetworkRequest;
namespace Internal {
struct TraceCallback;
}
} // namespace QCurl

/** 只在所属线程借用测试窄入口；作用域结束或 manager 销毁即撤销，不接管产品 logger。 */
class ClientTlsTrace final
{
public:
    explicit ClientTlsTrace(QCurl::QCNetworkAccessManager &manager);
    ~ClientTlsTrace();
    ClientTlsTrace(const ClientTlsTrace &)            = delete;
    ClientTlsTrace &operator=(const ClientTlsTrace &) = delete;

private:
    static void observe(const QCurl::QCNetworkReply *reply,
                        curl_infotype type,
                        const QCurl::Internal::TraceCallback &callback);
    void append(const QCurl::QCNetworkReply *reply,
                curl_infotype type,
                const QCurl::Internal::TraceCallback &callback);
    void stop();

    QPointer<QCurl::QCNetworkAccessManager> m_manager;
    QPointer<const QCurl::QCNetworkReply> m_reply;
    QMetaObject::Connection m_destroyed;
    QFile m_output;
    bool m_replyBound = false;
};

/** 保存本次实际装配的请求协议，仅用于区分哪些观测阶段适用。 */
void recordClientTlsRoute(const QCurl::QCNetworkRequest &request);
/** 执行测试端指定的 CONNECT 路径，保存公开读取的响应。 */
void runTlsTunnelCase(QCurl::QCNetworkAccessManager &manager);

#endif // QCURL_TESTS_LIBCURL_CONSISTENCY_LC_TLS_TRACE_H
