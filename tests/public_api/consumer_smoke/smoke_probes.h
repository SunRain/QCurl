#ifndef QCURL_PUBLIC_API_CONSUMER_SMOKE_PROBES_H
#define QCURL_PUBLIC_API_CONSUMER_SMOKE_PROBES_H

class QObject;

namespace QCurl {
class QCNetworkAccessManager;
class QCNetworkProxyConfig;
class QCNetworkRequest;
} // namespace QCurl

/// 验证无效 URL 的本地诊断终态及请求策略快照。
bool nativeDiagnosticContract(QCurl::QCNetworkAccessManager &manager);

/// 配置共享的 manager 与请求，失败时保留原 smoke 退出码。
int runRequestSetupProbe(QCurl::QCNetworkAccessManager &manager,
                         QCurl::QCNetworkRequest &request,
                         QCurl::QCNetworkProxyConfig &proxyConfig);

/// 验证内存缓存读写与清空契约。
int runCacheProbe(const QCurl::QCNetworkRequest &request);

/// 保活请求体设备与下载任务，随后执行 manager 契约。
int runPayloadProbe(QObject &app,
                    QCurl::QCNetworkAccessManager &manager,
                    QCurl::QCNetworkRequest &request,
                    QCurl::QCNetworkProxyConfig &proxyConfig);

/// 按原顺序验证配置、取消、日志、连接池、Cookie 与中间件。
int runManagerControlProbe(QCurl::QCNetworkAccessManager &manager,
                           QCurl::QCNetworkRequest &request,
                           QCurl::QCNetworkProxyConfig &proxyConfig);

#endif // QCURL_PUBLIC_API_CONSUMER_SMOKE_PROBES_H
