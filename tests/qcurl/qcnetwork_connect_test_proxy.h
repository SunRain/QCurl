#ifndef QCNETWORK_CONNECT_TEST_PROXY_H
#define QCNETWORK_CONNECT_TEST_PROXY_H

#include "qcurl_tls_test_server.h"

#include <QHostAddress>
#include <QSharedPointer>
#include <QTcpServer>
#include <QTcpSocket>

/// 固定转发到本地 TLS 夹具的 CONNECT 代理；首次 407 用于验证原生认证重发与 trace 资格。
class ConnectTestProxy final : public QObject
{
    Q_OBJECT

public:
    explicit ConnectTestProxy(quint16 upstreamPort)
        : m_upstreamPort(upstreamPort)
    {
        connect(&m_tlsServer,
                &TlsTestTcpServer::socketAccepted,
                this,
                &ConnectTestProxy::acceptTlsSocket);
        connect(&m_server, &QTcpServer::newConnection, this, [this] {
            while (auto *client = m_server.nextPendingConnection()) {
                acceptSocket(client);
            }
        });
    }

    bool start() { return m_server.listen(QHostAddress::LocalHost, 0); }
    /// 用真实 TLS listener 包裹同一 CONNECT parser 与转发路径。
    bool startTls(const QString &certificatePath,
                  const QString &keyPath,
                  const QSslConfiguration &configuration = QSslConfiguration::defaultConfiguration())
    {
        const auto certificates = QSslCertificate::fromPath(certificatePath);
        QFile key(keyPath);
        if (certificates.isEmpty() || !key.open(QIODevice::ReadOnly)) {
            m_errorString = QStringLiteral("HTTPS proxy 测试证书不可读");
            return false;
        }
        m_tlsConfiguration = configuration;
        m_tlsConfiguration.setLocalCertificate(certificates.first());
        m_tlsConfiguration.setPrivateKey(QSslKey(key.readAll(), QSsl::Rsa, QSsl::Pem));
        m_tlsConfiguration.setPeerVerifyMode(QSslSocket::VerifyNone);
        m_tlsEnabled = m_tlsServer.listen(QHostAddress::LocalHost, 0);
        return m_tlsEnabled;
    }
    quint16 port() const { return m_tlsEnabled ? m_tlsServer.serverPort() : m_server.serverPort(); }
    QList<QByteArray> requests() const { return m_requests; }
    QString errorString() const { return m_errorString; }
    /// 仅为 CONNECT 成功段追加字段，不改写隧道内的目标字节。
    void setResponseHeaders(const QByteArray &headers) { m_responseHeaders = headers; }

private:
    Q_DISABLE_COPY_MOVE(ConnectTestProxy)

    void acceptTlsSocket(qintptr descriptor)
    {
        auto *socket = new QSslSocket(this);
        if (!socket->setSocketDescriptor(descriptor)) {
            m_errorString = socket->errorString();
            socket->deleteLater();
            return;
        }
        socket->setSslConfiguration(m_tlsConfiguration);
        connect(socket, &QSslSocket::encrypted, this, [this, socket]() { acceptSocket(socket); });
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        socket->startServerEncryption();
    }

    void forward(QTcpSocket *client, const QSharedPointer<QByteArray> &pending, qsizetype end)
    {
        auto *upstream = new QTcpSocket(client);
        connect(upstream, &QTcpSocket::connected, client, [this, client, upstream, pending, end] {
            client->write("HTTP/1.1 200 Connection established\r\n" + m_responseHeaders + "\r\n");
            upstream->write(pending->sliced(end + 4));
            upstream->write(client->readAll());
            connect(client, &QTcpSocket::readyRead, upstream, [client, upstream] {
                upstream->write(client->readAll());
            });
        });
        connect(upstream, &QTcpSocket::readyRead, client, [client, upstream] {
            client->write(upstream->readAll());
        });
        connect(upstream, &QTcpSocket::disconnected, client, &QTcpSocket::disconnectFromHost);
        connect(upstream, &QTcpSocket::errorOccurred, client, [this, client, upstream] {
            m_errorString = upstream->errorString();
            client->disconnectFromHost();
        });
        upstream->connectToHost(QHostAddress::LocalHost, m_upstreamPort);
    }

    void acceptSocket(QTcpSocket *client)
    {
        auto pending = QSharedPointer<QByteArray>::create();
        connect(client, &QTcpSocket::disconnected, client, &QObject::deleteLater);
        connect(client, &QTcpSocket::readyRead, this, [this, client, pending] {
            pending->append(client->readAll());
            const qsizetype end = pending->indexOf("\r\n\r\n");
            if (end < 0) {
                if (pending->size() > 16384) {
                    m_errorString = QStringLiteral("CONNECT 请求头超过夹具上限");
                    client->disconnectFromHost();
                }
                return;
            }
            const QByteArray request = pending->first(end + 4);
            m_requests.append(request);
            if (!request.startsWith("CONNECT ")) {
                m_errorString = QStringLiteral("代理未收到 CONNECT 请求");
                client->disconnectFromHost();
                return;
            }
            if (!request.toLower().contains("\r\nproxy-authorization:")) {
                // 保留连接以隔离认证协商；关闭后重连属于原生 libcurl 的独立传输行为。
                client->write("HTTP/1.1 407 Proxy Authentication Required\r\n"
                              "Proxy-Authenticate: Basic realm=\"qcurl-fixture\"\r\n"
                              "Content-Length: 0\r\n\r\n");
                pending->clear();
                return;
            }
            disconnect(client, &QTcpSocket::readyRead, this, nullptr);
            forward(client, pending, end);
        });
    }

    QTcpServer m_server{this};
    TlsTestTcpServer m_tlsServer{this};
    QSslConfiguration m_tlsConfiguration;
    bool m_tlsEnabled = false;
    quint16 m_upstreamPort;
    QList<QByteArray> m_requests;
    QByteArray m_responseHeaders;
    QString m_errorString;
};

#endif // QCNETWORK_CONNECT_TEST_PROXY_H
