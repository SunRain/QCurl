/**
 * @brief 比较单次 GET、十次串行 GET 和一次 HEAD 的全程耗时。
 * 可用 QCURL_HTTP3_TEST_URL 指定同一个本地地址，QCURL_HTTP3_TEST_CA 指定其测试证书。
 */
#include "QCNetworkAccessManager.h"
#include "QCNetworkHttpVersion.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkSslConfig.h"

#include <QElapsedTimer>
#include <QEventLoop>
#include <QMap>
#include <QTest>
#include <QTextStream>

#include <chrono>
#include <curl/curl.h>
#include <utility>

using namespace QCurl;

namespace {

QByteArray finalProtocol(const QCNetworkReply &reply)
{
    // 原始头可能包含代理、临时响应或重定向。只认最后一个状态行，并与终态码核对。
    QByteArray statusLine;
    for (const auto &line : reply.rawHeaderData().split('\n')) {
        if (line.startsWith("HTTP/")) {
            statusLine = line;
        }
    }
    const auto fields = statusLine.simplified().split(' ');
    if (fields.size() < 2 || fields.at(1) != QByteArray::number(reply.httpStatusCode())) {
        return {};
    }
    return fields.first();
}

} // namespace

class BenchmarkHttp3 : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void transfer_data();
    void transfer();
    void cleanupTestCase();

private:
    struct Result
    {
        QByteArray scenario;
        QByteArray protocol;
        qint64 elapsedNs;
        qint64 bytes;
    };

    QCNetworkAccessManager m_manager;
    QMap<QByteArray, Result> m_results;
};

void BenchmarkHttp3::transfer_data()
{
    QTest::addColumn<QCNetworkHttpVersion>("version");
    QTest::addColumn<QByteArray>("expected");
    QTest::addColumn<QUrl>("url");
    QTest::addColumn<bool>("head");
    QTest::addColumn<int>("count");

    const auto addRows = [](QCNetworkHttpVersion version, const QByteArray &protocol) {
        const auto target = [](const QString &url) {
            return QUrl(qEnvironmentVariable("QCURL_HTTP3_TEST_URL", url));
        };
        QTest::newRow(("GET-" + protocol).constData())
            << version << protocol
            << target(QStringLiteral("https://speed.cloudflare.com/cdn-cgi/trace")) << false << 1;
        QTest::newRow(("GETx10-" + protocol).constData())
            << version << protocol << target(QStringLiteral("https://httpbin.org/bytes/10240"))
            << false << 10;
        QTest::newRow(("HEAD-" + protocol).constData())
            << version << protocol << target(QStringLiteral("https://www.cloudflare.com")) << true
            << 1;
    };
    addRows(QCNetworkHttpVersion::Http1_1, "HTTP/1.1");
    addRows(QCNetworkHttpVersion::Http2, "HTTP/2");
    addRows(QCNetworkHttpVersion::Http3, "HTTP/3");
}

void BenchmarkHttp3::transfer()
{
    QFETCH(QCNetworkHttpVersion, version);
    QFETCH(QByteArray, expected);
    QFETCH(QUrl, url);
    QFETCH(bool, head);
    QFETCH(int, count);
    // Qt Test 可能先预热同一行，后续测量失败时不能留下预热结果。
    const QByteArray tag = QTest::currentDataTag();
    m_results.remove(tag);
    if (version == QCNetworkHttpVersion::Http3
        && !(curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_HTTP3)) {
        QSKIP("当前 libcurl 不支持 HTTP/3");
    }

    QCNetworkRequest request(url);
    request.setHttpVersion(version);
    request.setTimeout(std::chrono::seconds(10));
    const auto ca = qEnvironmentVariable("QCURL_HTTP3_TEST_CA");
    if (!ca.isEmpty() && qEnvironmentVariableIsSet("QCURL_HTTP3_TEST_URL")) {
        QCNetworkSslConfig ssl;
        ssl.setCaCertPath(ca);
        request.setSslConfig(ssl);
    }
    qint64 bytes = 0;
    QElapsedTimer timer;
    timer.start();
    for (int i = 0; i < count; ++i) {
        QEventLoop loop;
        auto *reply = head ? m_manager.head(request) : m_manager.get(request);
        QVERIFY2(reply, "未创建请求");
        connect(reply, &QCNetworkReply::finished, &loop, &QEventLoop::quit);
        if (!reply->isFinished()) {
            loop.exec();
        }
        reply->deleteLater();

        QVERIFY2(reply->error() == NetworkError::NoError, qPrintable(reply->errorString()));
        const int status = reply->httpStatusCode();
        QVERIFY2(status >= 200 && status < 300,
                 qPrintable(QStringLiteral("最终状态码：%1").arg(status)));
        const auto actual = finalProtocol(*reply);
        if (actual.isEmpty()) {
            QSKIP("无法确认最终协议");
        }
        if (actual != expected) {
            QSKIP(("实际协议与样本不符：" + actual).constData());
        }
        bytes += reply->bytesReceived();
    }

    // 只在整组通过后发布一次，避免自动计时把失败或降级也算作有效测量。
    const auto elapsed        = timer.nsecsElapsed();
    const QByteArray scenario = head ? "HEAD 全程" : count == 1 ? "单次 GET" : "十次串行 GET";
    m_results.insert(tag, {scenario, expected, elapsed, bytes});
    QTest::setBenchmarkResult(elapsed, QTest::WalltimeNanoseconds);
}

void BenchmarkHttp3::cleanupTestCase()
{
    QTextStream out(stdout);
    out << "有效样本：" << m_results.size() << '\n';
    for (const auto &result : std::as_const(m_results)) {
        out << result.scenario << " " << result.protocol << "：" << result.elapsedNs / 1e6
            << " ms，" << result.bytes << " 字节";
        if (result.bytes > 0 && result.elapsedNs > 0) {
            out << "，" << result.bytes * 1e9 / result.elapsedNs / (1024 * 1024) << " MiB/s";
        }
        out << '\n';
    }
}

QTEST_GUILESS_MAIN(BenchmarkHttp3)
#include "benchmark_http3.moc"
