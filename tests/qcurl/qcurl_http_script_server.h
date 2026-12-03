#ifndef QCURL_HTTP_SCRIPT_SERVER_H
#define QCURL_HTTP_SCRIPT_SERVER_H

#include <QDateTime>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QSharedPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>

/// 本地真实 HTTP 夹具：记录请求，按顺序返回指定响应，生成大响应时不保留完整 body。
class HttpScriptServer final : public QObject
{
    Q_OBJECT

public:
    struct Response
    {
        QByteArray headers;
        QByteArray body;
        qint64 generatedBytes = 0;
        int delayMs           = 0;
        bool stampDate        = false;
        int bodyDelayMs       = 0;
    };

    explicit HttpScriptServer(QList<Response> responses, QObject *parent = nullptr)
        : QObject(parent)
        , m_responses(std::move(responses))
    {
        connect(&m_server, &QTcpServer::newConnection, this, [this]() {
            while (auto *socket = m_server.nextPendingConnection()) {
                acceptSocket(socket);
            }
        });
    }

    bool start() { return m_server.listen(QHostAddress::LocalHost, 0); }
    QUrl url() const
    {
        return QUrl(QStringLiteral("http://127.0.0.1:%1/resource").arg(m_server.serverPort()));
    }
    QList<QByteArray> requests() const { return m_requests; }
    QList<qint64> requestTimes() const { return m_requestTimes; }
    QList<QByteArray> responseDates() const { return m_responseDates; }
    int connectionCount() const { return m_connectionCount; }
    int peakRequests() const { return m_peakRequests; }
    int activeRequests() const { return m_activeRequests; }

    static Response response(int status, const QByteArray &body, const QByteArray &headers = {})
    {
        return {QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(status)
                    + QByteArrayLiteral(" Test\r\nContent-Length: ")
                    + QByteArray::number(body.size()) + QByteArrayLiteral("\r\n") + headers
                    + QByteArrayLiteral("Connection: close\r\n\r\n"),
                body};
    }

private:
    Q_DISABLE_COPY_MOVE(HttpScriptServer)

    static bool requestComplete(const QByteArray &buffer)
    {
        const qsizetype headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            return false;
        }
        // 已知长度的上传必须等到完整正文，不能用只收到请求头的观察证明 PUT 正文正确。
        for (const auto &line : buffer.first(headerEnd).split('\n')) {
            if (line.toLower().startsWith("content-length:")) {
                bool ok             = false;
                const qint64 length = line.mid(line.indexOf(':') + 1).trimmed().toLongLong(&ok);
                return ok && length >= 0 && buffer.size() - headerEnd - 4 >= length;
            }
        }
        return true;
    }

    void acceptSocket(QTcpSocket *socket)
    {
        ++m_connectionCount;
        auto buffer = QSharedPointer<QByteArray>::create();
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QTcpSocket::readyRead, this, [this, socket, buffer]() {
            buffer->append(socket->readAll());
            if (!requestComplete(*buffer)) {
                return;
            }
            disconnect(socket, &QTcpSocket::readyRead, this, nullptr);
            m_requests.append(*buffer);
            m_requestTimes.append(m_clock.elapsed());
            ++m_activeRequests;
            m_peakRequests = qMax(m_peakRequests, m_activeRequests);
            connect(socket, &QTcpSocket::disconnected, this, [this]() { --m_activeRequests; });
            if (m_responses.isEmpty()) {
                socket->disconnectFromHost();
                return;
            }
            const auto index     = qMin(m_requests.size() - 1, m_responses.size() - 1);
            const Response reply = m_responses.at(index);
            QTimer::singleShot(reply.delayMs, Qt::PreciseTimer, socket, [this, socket, reply]() {
                sendResponse(socket, reply);
            });
        });
    }

    void sendResponse(QTcpSocket *socket, const Response &reply)
    {
        QByteArray headers = reply.headers;
        const auto date    = QDateTime::currentDateTimeUtc()
                                 .toString(QStringLiteral("ddd, dd MMM yyyy HH:mm:ss 'GMT'"))
                                 .toLatin1();
        m_responseDates.append(date);
        if (reply.stampDate) {
            headers.replace("\r\nConnection:", "\r\nDate: " + date + "\r\nConnection:");
        }
        socket->write(headers);
        if (reply.bodyDelayMs > 0) {
            QTimer::singleShot(reply.bodyDelayMs, Qt::PreciseTimer, socket, [socket, reply] {
                sendBody(socket, reply);
            });
        } else {
            sendBody(socket, reply);
        }
    }

    static void sendBody(QTcpSocket *socket, const Response &reply)
    {
        socket->write(reply.body);
        auto remaining = QSharedPointer<qint64>::create(reply.generatedBytes);
        connect(socket, &QTcpSocket::bytesWritten, socket, [socket, remaining](qint64) {
            pumpResponse(socket, remaining);
        });
        pumpResponse(socket, remaining);
    }

    static void pumpResponse(QTcpSocket *socket, const QSharedPointer<qint64> &remaining)
    {
        if (socket->state() != QAbstractSocket::ConnectedState) {
            return;
        }
        if (*remaining > 0 && socket->bytesToWrite() < 65536) {
            const qint64 count = qMin<qint64>(*remaining, 65536);
            socket->write(QByteArray(count, 'x'));
            *remaining -= count;
        }
        if (*remaining == 0 && socket->bytesToWrite() == 0) {
            socket->disconnectFromHost();
        }
    }

    QElapsedTimer m_clock = [] {
        QElapsedTimer timer;
        timer.start();
        return timer;
    }();
    QList<qint64> m_requestTimes;
    QList<QByteArray> m_responseDates;
    QTcpServer m_server;
    QList<Response> m_responses;
    QList<QByteArray> m_requests;
    int m_connectionCount = 0;
    int m_activeRequests  = 0;
    int m_peakRequests    = 0;
};

#endif
