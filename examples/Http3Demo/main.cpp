#include "QCNetworkAccessManager.h"
#include "QCNetworkHttpVersion.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QTimer>

#include <chrono>
#include <curl/curl.h>

using namespace QCurl;

class Http3Demo : public QObject
{
    Q_OBJECT

public:
    explicit Http3Demo(int option)
    {
        QString target = QStringLiteral("https://cloudflare-quic.com");
        if (option == 2) {
            target = QStringLiteral("https://httpbin.org/get");
        } else if (option >= 4) {
            target = QStringLiteral("https://www.google.com");
        }
        m_url = QUrl(qEnvironmentVariable("QCURL_HTTP3_TEST_URL", target));
        if (option == 4) {
            m_trials     = {{QCNetworkHttpVersion::Http1_1, "HTTP/1.1"},
                            {QCNetworkHttpVersion::Http2, "HTTP/2"},
                            {QCNetworkHttpVersion::Http3, "HTTP/3"}};
            m_iterations = 3;
        } else if (option == 3) {
            m_trials = {{QCNetworkHttpVersion::Http3Only, "Http3Only"}};
        } else if (option == 5) {
            m_trials = {{QCNetworkHttpVersion::HttpAny, "HttpAny"}};
        } else {
            m_trials = {{QCNetworkHttpVersion::Http3, "HTTP/3"}};
        }
    }

    /// 每次只排队一项，比较状态与管理器一起存活到最后一次回调。
    void runNext()
    {
        const auto &trial = m_trials.first();
        QCNetworkRequest request(m_url);
        request.setHttpVersion(trial.version);
        request.setTimeout(std::chrono::seconds(10));
        qInfo().noquote() << "请求策略：" << trial.name << "第" << m_attempt + 1 << "次";
        m_timer.start();
        auto *reply = m_manager.get(request);
        if (!reply) {
            qWarning() << "无法创建请求";
            QCoreApplication::exit(1);
            return;
        }
        connect(reply, &QCNetworkReply::finished, this, [this, reply] {
            const auto elapsed  = m_timer.elapsed();
            const auto protocol = reportResponse(*reply);
            if (protocol.isEmpty()) {
                m_exitCode = 1;
            } else if (protocol == m_trials.first().name) {
                m_elapsedMs += elapsed;
                ++m_successes;
            }
            reply->deleteLater();
            if (++m_attempt == m_iterations) {
                reportVersion();
            }
            if (m_trials.isEmpty()) {
                QCoreApplication::exit(m_exitCode);
            } else {
                QTimer::singleShot(0, this, &Http3Demo::runNext);
            }
        });
    }

private:
    [[nodiscard]] QByteArray reportResponse(const QCNetworkReply &reply) const
    {
        const int status = reply.httpStatusCode();
        if (reply.error() != NetworkError::NoError || status < 200 || status >= 300) {
            qWarning() << "请求失败：" << status << reply.errorString();
            return {};
        }
        QByteArray protocol;
        for (const auto &line : reply.rawHeaderData().split('\n')) {
            if (line.startsWith("HTTP/")) {
                protocol = line.left(line.indexOf(' '));
            }
        }
        qInfo().noquote() << "最终协议：" << protocol << "状态码：" << status << "响应字节："
                          << reply.bytesReceived();
        if (m_trials.first().version == QCNetworkHttpVersion::Http3Only && protocol != "HTTP/3") {
            qWarning() << "仅 HTTP/3 模式未获得 HTTP/3 响应";
            return {};
        }
        return protocol;
    }

    void reportVersion()
    {
        const auto trial = m_trials.takeFirst();
        if (m_iterations == 1) {
            return;
        }
        if (m_successes == 0) {
            qInfo().noquote() << trial.name << "无匹配样本";
        } else {
            qInfo().noquote() << trial.name << "有效次数：" << m_successes << "平均响应时间："
                              << double(m_elapsedMs) / m_successes << "ms";
        }
        m_attempt   = 0;
        m_successes = 0;
        m_elapsedMs = 0;
    }

    struct Trial
    {
        QCNetworkHttpVersion version;
        QByteArray name;
    };

    QUrl m_url;
    QCNetworkAccessManager m_manager;
    QList<Trial> m_trials;
    int m_iterations = 1;
    QElapsedTimer m_timer;
    qint64 m_elapsedMs = 0;
    int m_successes    = 0;
    int m_attempt      = 0;
    int m_exitCode     = 0;
};

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const auto *version = curl_version_info(CURLVERSION_NOW);
    qInfo() << "libcurl" << version->version << "支持 HTTP/3："
            << bool(version->features & CURL_VERSION_HTTP3);
    qInfo() << "1 基本请求，2 允许降级，3 仅 HTTP/3，4 版本对比，5 自动协商";
    const int option = app.arguments().value(1, QStringLiteral("1")).toInt();
    if (option < 1 || option > 5) {
        qWarning() << "请指定 1 到 5 之间的演示编号";
        return 1;
    }
    Http3Demo demo(option);
    QTimer::singleShot(0, &demo, &Http3Demo::runNext);

    return app.exec();
}

#include "main.moc"
