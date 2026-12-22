#include "QCNetworkSslConfig.h"
#include "QCWebSocket.h"
#include "QCWebSocketTestServer.h"
#include "test_websocket_evidence_utils.h"

#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryFile>
#include <QtTest>

#include <chrono>
#include <curl/curl.h>

using namespace QCurl;

namespace {
namespace Evidence = TestWebSocketEvidenceUtils;

// SHA-256 of the DER SubjectPublicKeyInfo in testdata/http2/localhost.crt.
const QString fixturePin = QStringLiteral("sha256//c+b6Q1AtXTCPl1keWd2pfGndgov8AGKedY7U9Nk7Ib8=");
const QString otherPin   = QStringLiteral("sha256//AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=");
} // namespace

class tst_QCWebSocketEndpointTls final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void endpointRestrictions_data();
    void endpointRestrictions();
    void unsupportedOption_data();
    void unsupportedOption();
    void rejectInvalidUpgradeEvidence_data();
    void rejectInvalidUpgradeEvidence();

private:
    void verifyHandshake(QCNetworkSslConfig config,
                         CURLcode expectedCode,
                         const QString &option = {});
};

void tst_QCWebSocketEndpointTls::initTestCase()
{
    // Keep the standalone loopback suite independent of any inherited proxy settings.
    QVERIFY(qputenv("no_proxy", QByteArrayLiteral("localhost,127.0.0.1")));
}

void tst_QCWebSocketEndpointTls::endpointRestrictions_data()
{
    QTest::addColumn<QCNetworkSslConfig>("config");
    QTest::addColumn<CURLcode>("expectedCode");

    QCNetworkSslConfig pin;
    pin.setPinnedPublicKey(fixturePin);
    QTest::newRow("trusted-matching-pin") << pin << CURLE_OK;
    QCNetworkSslConfig minimum;
    minimum.setMinTlsVersion(QCNetworkTlsVersion::Tls1_2);
    QTest::newRow("compatible-minimum-tls12") << minimum << CURLE_OK;

    pin.setPinnedPublicKey(otherPin);
    minimum.setMinTlsVersion(QCNetworkTlsVersion::Tls1_3);
    for (const auto policy :
         {QCUnsupportedSecurityOptionPolicy::Fail, QCUnsupportedSecurityOptionPolicy::Warn}) {
        const bool warn = policy == QCUnsupportedSecurityOptionPolicy::Warn;
        pin.setUnsupportedSecurityPolicy(policy);
        minimum.setUnsupportedSecurityPolicy(policy);
        QTest::newRow(warn ? "trusted-wrong-pin-warn" : "trusted-wrong-pin-fail")
            << pin << CURLE_SSL_PINNEDPUBKEYNOTMATCH;
        QTest::newRow(warn ? "requires-tls13-warn" : "requires-tls13-fail")
            << minimum << CURLE_SSL_CONNECT_ERROR;
    }
}

void tst_QCWebSocketEndpointTls::endpointRestrictions()
{
    QFETCH(QCNetworkSslConfig, config);
    QFETCH(CURLcode, expectedCode);
    verifyHandshake(config, expectedCode);
}

void tst_QCWebSocketEndpointTls::unsupportedOption_data()
{
    QTest::addColumn<QByteArray>("option");
    QTest::addColumn<QCNetworkSslConfig>("config");
    const auto addPolicies = [](const QByteArray &option, QCNetworkSslConfig config) {
        config.setUnsupportedSecurityPolicy(QCUnsupportedSecurityOptionPolicy::Fail);
        QTest::addRow("%s-fail", option.constData()) << option << config;
        config.setUnsupportedSecurityPolicy(QCUnsupportedSecurityOptionPolicy::Warn);
        QTest::addRow("%s-warn", option.constData()) << option << config;
    };
    QCNetworkSslConfig pin;
    pin.setPinnedPublicKey(fixturePin);
    addPolicies("CURLOPT_PINNEDPUBLICKEY", pin);
    QCNetworkSslConfig minimum;
    minimum.setMinTlsVersion(QCNetworkTlsVersion::Tls1_2);
    addPolicies("CURLOPT_SSLVERSION", minimum);
    QCNetworkSslConfig cipher;
    cipher.setCipherList(QStringLiteral("ECDHE-RSA-AES128-GCM-SHA256"));
    addPolicies("CURLOPT_SSL_CIPHER_LIST", cipher);
    QCNetworkSslConfig tls13;
    tls13.setTls13Ciphers(QStringLiteral("TLS_AES_128_GCM_SHA256"));
    addPolicies("CURLOPT_TLS13_CIPHERS", tls13);
}

void tst_QCWebSocketEndpointTls::unsupportedOption()
{
    QFETCH(QByteArray, option);
    QFETCH(QCNetworkSslConfig, config);
    const char *variable = "QCURL_TEST_FORCE_CAPABILITY_ERROR";
    const auto previous  = qgetenv(variable);
    const auto restore   = qScopeGuard([variable, previous]() {
        if (previous.isNull()) {
            qunsetenv(variable);
        } else {
            qputenv(variable, previous);
        }
    });
    QVERIFY(qputenv(variable, option));
    const QString name = QString::fromLatin1(option);
    if (config.unsupportedSecurityPolicy() == QCUnsupportedSecurityOptionPolicy::Warn) {
        // QtTest fails the row if the expected warning never reaches the public log.
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QRegularExpression::escape(name)));
        verifyHandshake(config, CURLE_OK);
    } else {
        verifyHandshake(config, CURLE_NOT_BUILT_IN, name);
    }
}

void tst_QCWebSocketEndpointTls::verifyHandshake(QCNetworkSslConfig config,
                                                 CURLcode expectedCode,
                                                 const QString &option)
{
    // 每行独占一个服务，负例可以等待全部连接处理完毕。
    QCWebSocketTestServer server;
    QVERIFY2(server.start(QCWebSocketTestServer::Mode::WssMaxTls12),
             qPrintable(server.skipReason()));
    QVERIFY(!server.artifactsPath().isEmpty());
    config.setCaCertPath(server.caCertPath());
    QCWebSocketOptions options;
    options.setSslConfig(config);
    QVERIFY(options.setConnectTimeout(std::chrono::milliseconds{3000}));
    const QString caseId = QString::fromLatin1(QTest::currentDataTag());
    const QUrl url       = Evidence::buildCaseUrl(server.baseUrl(), QStringLiteral("/"), caseId);
    const auto artifact  = server.artifactsPath();
    const auto upgrade   = QStringLiteral("handshake_ok");
    QCWebSocket socket(url, options);
    QSignalSpy connected(&socket, &QCWebSocket::connected);
    QSignalSpy errors(&socket, &QCWebSocket::errorOccurred);
    QVERIFY(socket.open().isAccepted());
    QTRY_VERIFY_WITH_TIMEOUT(!connected.isEmpty() || !errors.isEmpty(), 5000);

    if (expectedCode == CURLE_OK) {
        QVERIFY2(errors.isEmpty(), qPrintable(socket.errorString()));
        QVERIFY(socket.errorString().isEmpty());
        QCOMPARE(connected.count(), 1);
        QCOMPARE(socket.state(), QCWebSocket::State::Connected);
        const auto handshakes = Evidence::waitCaseEvents(artifact, caseId, upgrade, 1, 2000);
        QVERIFY2(handshakes.error.isEmpty(), qPrintable(handshakes.error));
        QVERIFY(handshakes.tls);
        QCOMPARE(handshakes.events.size(), 1);
        QCOMPARE(handshakes.events.first().value(QStringLiteral("tlsVersion")).toString(),
                 QStringLiteral("TLSv1.2"));
        return;
    }

    QTRY_COMPARE_WITH_TIMEOUT(socket.state(), QCWebSocket::State::Closed, 2000);
    QCOMPARE(connected.count(), 0);
    QCOMPARE(errors.count(), 1);
    const QString message = errors.first().at(0).toString();
    QCOMPARE(socket.errorString(), message);
    QVERIFY2(message.contains(QString::fromUtf8(curl_easy_strerror(expectedCode))),
             qPrintable(message));
    if (!option.isEmpty()) {
        QVERIFY2(message.contains(option), qPrintable(message));
    }
    const auto finishError = server.finishEvidence(3000);
    QVERIFY2(finishError.isEmpty(), qPrintable(finishError));
    const auto evidenceError = Evidence::verifyNoUpgrade(artifact, caseId);
    QVERIFY2(evidenceError.isEmpty(), qPrintable(evidenceError));
}

void tst_QCWebSocketEndpointTls::rejectInvalidUpgradeEvidence_data()
{
    QTest::addColumn<QByteArray>("record");
    const QByteArray end = "{\"event\":\"server_shutdown\",\"pid\":1}\n";
    QTest::newRow("no-completion") << QByteArray();
    QTest::newRow("bad-record") << ("broken\n" + end);
    QTest::newRow("wrong-server") << QByteArray("{\"event\":\"server_shutdown\",\"pid\":2}\n");
    QTest::newRow("upgrade") << ("{\"event\":\"handshake_ok\",\"case\":\"row\"}\n" + end);
}

void tst_QCWebSocketEndpointTls::rejectInvalidUpgradeEvidence()
{
    QFETCH(QByteArray, record);
    QTemporaryFile file;
    QVERIFY(file.open());
    const auto path      = file.fileName();
    const QString caseId = QStringLiteral("row");
    QVERIFY(!Evidence::verifyNoUpgrade(path + QStringLiteral(".missing"), caseId).isEmpty());
    const QJsonObject start{{QStringLiteral("event"), QStringLiteral("server_start")},
                            {QStringLiteral("pid"), 1},
                            {QStringLiteral("tls"), true},
                            {QStringLiteral("artifactsPath"), path}};
    const auto data = QJsonDocument(start).toJson(QJsonDocument::Compact) + '\n' + record;
    QCOMPARE(file.write(data), data.size());
    QVERIFY(file.flush());
    QVERIFY(!Evidence::verifyNoUpgrade(path, caseId).isEmpty());
}

QTEST_GUILESS_MAIN(tst_QCWebSocketEndpointTls)
#include "tst_QCWebSocketEndpointTls.moc"
