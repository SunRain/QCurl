#ifndef QCWEBSOCKET_STALLED_PEER_H
#define QCWEBSOCKET_STALLED_PEER_H

#include <QCryptographicHash>
#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>
#include <QtEndian>

/// Real TCP peer that stops reading after the upgrade and records unmasked frames.
class StalledWebSocketPeer final : public QObject
{
public:
    StalledWebSocketPeer()
    {
        connect(&server, &QTcpServer::newConnection, this, [this] {
            peer = server.nextPendingConnection();
            input.clear();
            upgraded = false;
            paused = false;
            // A reopened client starts an independent handshake; ignore the old TCP peer.
            auto *connection = peer;
            connect(connection, &QTcpSocket::readyRead, this, [this, connection] {
                if (peer == connection)
                    read();
            });
        });
    }
    bool start() { return server.listen(QHostAddress::LocalHost, 0); }
    QUrl url() const { return QUrl(QStringLiteral("ws://127.0.0.1:%1/").arg(server.serverPort())); }
    void resume()
    {
        paused = false;
        peer->setReadBufferSize(0);
        read();
    }
    static QByteArray frame(const QByteArray &payload, quint8 opcode = 1, bool final = true)
    {
        Q_ASSERT(payload.size() <= 125);
        QByteArray wire;
        wire.append(char((final ? 0x80 : 0) | opcode));
        wire.append(char(payload.size()));
        wire.append(payload);
        return wire;
    }
    bool sendFrames(const QByteArray &wire)
    {
        if (!upgraded) {
            return false;
        }
        ++writes;
        const bool accepted = peer->write(wire) == wire.size();
        peer->flush();
        return accepted;
    }
    bool outputDrained() const { return upgraded && peer->bytesToWrite() == 0; }

    QList<QByteArray> frames;
    bool closed    = false;
    bool malformed = false;
    int writes = 0;
    int receivedCloseCode = 0;

private:
    void read()
    {
        if (paused)
            return;
        input += peer->readAll();
        if (!upgraded) {
            const auto end = input.indexOf("\r\n\r\n");
            if (end < 0)
                return;
            QByteArray key;
            for (const auto &line : input.left(end).split('\n')) {
                if (line.toLower().startsWith("sec-websocket-key:"))
                    key = line.mid(line.indexOf(':') + 1).trimmed();
            }
            const auto accept = QCryptographicHash::hash(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
                                                         QCryptographicHash::Sha1)
                                    .toBase64();
            peer->write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: "
                        "Upgrade\r\nSec-WebSocket-Accept: "
                        + accept + "\r\n\r\n");
            input.remove(0, end + 4);
            upgraded = true;
            paused   = true;
            peer->setReadBufferSize(1);
            return;
        }
        while (readFrame()) {
        }
    }
    bool readFrame()
    {
        if (input.size() < 2)
            return false;
        const auto opcode = quint8(input[0]) & 15;
        const bool masked = quint8(input[1]) & 128;
        quint64 length    = quint8(input[1]) & 127;
        qsizetype offset  = 2;
        if (length == 126) {
            if (input.size() < 4)
                return false;
            length = qFromBigEndian<quint16>(input.constData() + 2);
            offset = 4;
        } else if (length == 127) {
            if (input.size() < 10)
                return false;
            length = qFromBigEndian<quint64>(input.constData() + 2);
            offset = 10;
        }
        if (!masked || length > 64 * 1024 * 1024) {
            malformed = true;
            return false;
        }
        if (quint64(input.size()) < quint64(offset + 4) + length)
            return false;
        const auto mask = input.mid(offset, 4);
        offset += 4;
        auto payload = input.mid(offset, qsizetype(length));
        for (qsizetype i = 0; i < payload.size(); ++i)
            payload[i] = char(quint8(payload[i]) ^ quint8(mask[i % 4]));
        input.remove(0, offset + qsizetype(length));
        if (opcode == 8) {
            closed = true;
            if (payload.size() == 1 || payload.size() > 125) {
                malformed = true;
                return false;
            }
            receivedCloseCode = payload.isEmpty() ? 1005 : (quint8(payload[0]) << 8) | quint8(payload[1]);
            peer->write(frame(payload, 8));
        } else if (opcode == 2) {
            frames.append(payload);
        } else {
            malformed = true;
        }
        return !input.isEmpty() && !malformed;
    }
    QTcpServer server;
    QTcpSocket *peer = nullptr;
    QByteArray input;
    bool upgraded = false;
    bool paused   = false;
};
#endif
