#include "lc_tls_trace.h"

#include "QCNetworkAccessManager.h"
#include "QCNetworkHttpVersion.h"
#include "QCNetworkProxyConfig.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkSslConfig.h"
#include "lc_client_trace.h"
#include "private/QCNetworkTraceCallback_p.h"
#include "qcnetwork_managed_reply_wait_helper.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>
#include <QtTest>

namespace {

thread_local ClientTlsTrace *s_clientTrace = nullptr;

QCurl::QCNetworkProxyConfig tunnelProxy()
{
    QCurl::QCNetworkProxyConfig proxy;
    const QString scheme = qEnvironmentVariable("QCURL_LC_PROXY_SCHEME");
    proxy.setType(scheme == QStringLiteral("https") ? QCurl::QCNetworkProxyConfig::ProxyType::Https
                                                    : QCurl::QCNetworkProxyConfig::ProxyType::Http);
    proxy.setHostName(qEnvironmentVariable("QCURL_LC_PROXY_HOST"));
    proxy.setPort(static_cast<quint16>(qEnvironmentVariableIntValue("QCURL_LC_PROXY_PORT")));
    proxy.setUserName(qEnvironmentVariable("QCURL_LC_PROXY_USER"));
    proxy.setPassword(qEnvironmentVariable("QCURL_LC_PROXY_PASS"));
    if (scheme == QStringLiteral("https")) {
        QCurl::QCNetworkProxyConfig::ProxyTlsConfig tls;
        tls.setVerifyPeer(true);
        tls.setVerifyHost(true);
        tls.setCaCertPath(qEnvironmentVariable("QCURL_LC_PROXY_CA_CERT_PATH"));
        proxy.setTlsConfig(tls);
    }
    return proxy;
}

} // namespace

ClientTlsTrace::ClientTlsTrace(QCurl::QCNetworkAccessManager &manager)
    : m_manager(&manager)
    , m_output(QStringLiteral("tls_client_trace.jsonl"))
{
    if (qEnvironmentVariableIntValue("QCURL_LC_TLS_TRACE") != 1) {
        return;
    }
    if (s_clientTrace || !m_output.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        QTest::qFail("TLS 采集器重叠或文件无法打开", __FILE__, __LINE__);
        return;
    }
    s_clientTrace = this;
    m_destroyed   = QObject::connect(
        &manager, &QObject::destroyed, &manager, [this] { stop(); }, Qt::DirectConnection);
    QCurl::Internal::setReplyTraceTestObserver(&ClientTlsTrace::observe);
}

ClientTlsTrace::~ClientTlsTrace()
{
    stop();
    QObject::disconnect(m_destroyed);
}

void ClientTlsTrace::stop()
{
    if (s_clientTrace == this) {
        QCurl::Internal::setReplyTraceTestObserver(nullptr);
        s_clientTrace = nullptr;
    }
    m_output.close();
}

void ClientTlsTrace::observe(const QCurl::QCNetworkReply *reply,
                             curl_infotype type,
                             const QCurl::Internal::TraceCallback &callback)
{
    if (s_clientTrace) {
        s_clientTrace->append(reply, type, callback);
    }
}

void ClientTlsTrace::append(const QCurl::QCNetworkReply *reply,
                            curl_infotype type,
                            const QCurl::Internal::TraceCallback &callback)
{
    if (!m_manager || !reply || reply->parent() != m_manager.data()) {
        return;
    }
    if (!m_replyBound) {
        m_reply      = reply;
        m_replyBound = true;
    }
    // 首个 Reply 销毁后不接续别的请求；截断只丢当前 callback，不开启跨行推断。
    if (m_reply.data() != reply || callback.context.source != QCurl::Internal::TraceSource::Caller
        || !callback.context.sourceToken || callback.context.ambiguous
        || callback.context.truncated) {
        return;
    }
    const auto line = qcurl::lc::sanitizedClientTrace(type,
                                                      std::string_view(callback.body.data(),
                                                                       static_cast<size_t>(
                                                                           callback.body.size())));
    if (!line) {
        return;
    }
    const QJsonObject row{{QStringLiteral("source"),
                           QStringLiteral("qcurl.reply.primary_easy.debug_callback")},
                          {QStringLiteral("kind"),
                           QString::fromLatin1(line->kind.data(), line->kind.size())},
                          {QStringLiteral("text"), QString::fromStdString(line->text)}};
    const QByteArray data = QJsonDocument(row).toJson(QJsonDocument::Compact) + '\n';
    if (m_output.write(data) != data.size() || !m_output.flush()) {
        QTest::qFail("无法保存客户端 TLS trace", __FILE__, __LINE__);
        stop();
    }
}

void recordClientTlsRoute(const QCurl::QCNetworkRequest &request)
{
    if (qEnvironmentVariableIntValue("QCURL_LC_TLS_TRACE") != 1) {
        return;
    }
    QString proxyScheme;
    if (const auto proxy = request.proxyConfig()) {
        if (proxy->type() == QCurl::QCNetworkProxyConfig::ProxyType::Https) {
            proxyScheme = QStringLiteral("https");
        } else if (proxy->type() == QCurl::QCNetworkProxyConfig::ProxyType::Http) {
            proxyScheme = QStringLiteral("http");
        }
    }
    const QString originScheme = request.url().scheme();
    const QJsonObject route{{QStringLiteral("origin_scheme"), originScheme},
                            {QStringLiteral("proxy_scheme"), proxyScheme},
                            {QStringLiteral("tunnel"),
                             !proxyScheme.isEmpty() && originScheme == QStringLiteral("https")}};
    QFile output(QStringLiteral("tls_client_route.json"));
    QVERIFY(output.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const QByteArray data = QJsonDocument(route).toJson(QJsonDocument::Compact);
    QCOMPARE(output.write(data), data.size());
    QVERIFY(output.flush());
}

void runTlsTunnelCase(QCurl::QCNetworkAccessManager &manager)
{
    QCurl::QCNetworkRequest request{QUrl(qEnvironmentVariable("QCURL_LC_TARGET_URL"))};
    request.setHttpVersion(QCurl::QCNetworkHttpVersion::Http1_1);
    request.setProxyConfig(tunnelProxy());
    auto tls = QCurl::QCNetworkSslConfig::defaultConfig();
    tls.setCaCertPath(qEnvironmentVariable("QCURL_LC_CA_CERT_PATH"));
    request.setSslConfig(tls);
    recordClientTlsRoute(request);
    auto *reply = QCurl::TestSupport::sendWaitedAsyncTestReply(manager, request);
    QVERIFY(reply);
    QVERIFY(reply->isFinished());
    const auto body = reply->readAll();
    QVERIFY(body.has_value());
    QFile output(QStringLiteral("download_0.data"));
    QVERIFY(output.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(output.write(*body), body->size());
    QVERIFY(output.flush());
    // Reply 暂留 manager 子对象；调用方在返回后读取终态公开诊断再销毁。
}
