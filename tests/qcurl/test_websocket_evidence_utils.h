#ifndef QCURL_TEST_WEBSOCKET_EVIDENCE_UTILS_H
#define QCURL_TEST_WEBSOCKET_EVIDENCE_UTILS_H

#include "test_wait_utils.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QUrl>
#include <QUrlQuery>

namespace QCurl::TestWebSocketEvidenceUtils {

inline QUrl buildCaseUrl(const QString &baseUrl, const QString &path, const QString &caseId)
{
    QUrl url(baseUrl);
    if (!path.isEmpty()) {
        url.setPath(path.startsWith('/') ? path : QStringLiteral("/") + path);
    }

    QUrlQuery query(url);
    query.addQueryItem(QStringLiteral("case"), caseId);
    url.setQuery(query);
    return url;
}

struct Evidence
{
    QList<QJsonObject> events;
    QString error;
    bool tls      = false;
    bool finished = false;
};

template<typename Predicate>
Evidence readJsonlObjects(const QString &jsonlPath, Predicate &&predicate)
{
    Evidence out;
    QFile file(jsonlPath);
    if (!file.open(QIODevice::ReadOnly)) {
        return {{}, QStringLiteral("无法打开 %1：%2").arg(jsonlPath, file.errorString())};
    }

    qint64 pid     = 0;
    int lineNumber = 0;
    while (!file.atEnd()) {
        const auto line   = file.readLine();
        const auto object = QJsonDocument::fromJson(line).object();
        const auto event  = object.value(QStringLiteral("event")).toString();
        ++lineNumber;
        if (!line.endsWith('\n') || event.isEmpty() || out.finished
            || (event == QStringLiteral("handshake_ok")
                && object.value(QStringLiteral("case")).toString().isEmpty())) {
            return {{}, QStringLiteral("%1 第 %2 行证据无效").arg(jsonlPath).arg(lineNumber)};
        }
        if (lineNumber == 1 || event == QStringLiteral("server_start")) {
            pid = object.value(QStringLiteral("pid")).toInteger();
            if (lineNumber != 1 || event != QStringLiteral("server_start") || pid <= 0
                || object.value(QStringLiteral("artifactsPath")).toString() != jsonlPath
                || !object.value(QStringLiteral("tls")).isBool()) {
                return {{}, QStringLiteral("%1 的 server_start 与本次服务不符").arg(jsonlPath)};
            }
            out.tls = object.value(QStringLiteral("tls")).toBool();
        } else if (event == QStringLiteral("server_shutdown")) {
            if (object.value(QStringLiteral("pid")).toInteger() != pid) {
                return {{}, QStringLiteral("%1 的服务结束记录不匹配").arg(jsonlPath)};
            }
            out.finished = true;
        }
        if (predicate(object)) {
            out.events.append(object);
        }
    }
    if (file.error() != QFileDevice::NoError || lineNumber == 0) {
        return {{}, QStringLiteral("读取 %1 失败或文件为空：%2").arg(jsonlPath, file.errorString())};
    }
    return out;
}

inline Evidence readCaseEventsOnce(const QString &jsonlPath,
                                   const QString &caseId,
                                   const QString &event)
{
    return readJsonlObjects(jsonlPath, [&](const QJsonObject &object) {
        if (!event.isEmpty() && object.value(QStringLiteral("event")).toString() != event) {
            return false;
        }
        return object.value(QStringLiteral("case")).toString() == caseId;
    });
}

inline Evidence waitCaseEvents(const QString &jsonlPath,
                               const QString &caseId,
                               const QString &event,
                               int minCount,
                               int timeoutMs)
{
    Evidence out;
    const bool ready = TestWaitUtils::waitUntil(
        [&]() {
            out = readCaseEventsOnce(jsonlPath, caseId, event);
            return !out.error.isEmpty() || out.events.size() >= minCount;
        },
        timeoutMs,
        50);
    if (!ready) {
        out.error = QStringLiteral("等待 %1 的 %2 超时：%3").arg(caseId, event, jsonlPath);
    }
    return out;
}

inline Evidence readFrameEventsByCaseOnce(const QString &jsonlPath,
                                          const QString &caseId,
                                          const QString &direction)
{
    return readJsonlObjects(jsonlPath, [&](const QJsonObject &object) {
        if (object.value(QStringLiteral("event")).toString() != QStringLiteral("ws_frame")) {
            return false;
        }
        if (object.value(QStringLiteral("case")).toString() != caseId) {
            return false;
        }
        if (!direction.isEmpty()
            && object.value(QStringLiteral("direction")).toString() != direction) {
            return false;
        }
        return true;
    });
}

inline Evidence waitFrameEventsByCase(const QString &jsonlPath,
                                      const QString &caseId,
                                      int minCount,
                                      int timeoutMs,
                                      const QString &direction)
{
    // 未发送帧的断言需等服务端处理完该连接，不能把等不到帧当作成功。
    if (minCount == 0) {
        const auto closed = waitCaseEvents(jsonlPath,
                                           caseId,
                                           QStringLiteral("connection_closed"),
                                           1,
                                           timeoutMs);
        if (!closed.error.isEmpty()) {
            return closed;
        }
        return readFrameEventsByCaseOnce(jsonlPath, caseId, direction);
    }
    Evidence out;
    const bool ready = TestWaitUtils::waitUntil(
        [&]() {
            out = readFrameEventsByCaseOnce(jsonlPath, caseId, direction);
            return !out.error.isEmpty() || out.events.size() >= minCount;
        },
        timeoutMs,
        50);
    if (!ready) {
        out.error = QStringLiteral("等待 %1 的 %2 帧超时：%3").arg(caseId, direction, jsonlPath);
    }
    return out;
}

inline QString verifyHandshakeEvidence(const QString &jsonlPath,
                                       const QString &caseId,
                                       const QString &expectedPath,
                                       bool requireTlsServerStart,
                                       int minCount,
                                       int timeoutMs)
{
    const auto result = waitCaseEvents(jsonlPath,
                                       caseId,
                                       QStringLiteral("handshake_ok"),
                                       minCount,
                                       timeoutMs);
    if (!result.error.isEmpty()) {
        return result.error;
    }
    if (requireTlsServerStart && !result.tls) {
        return QStringLiteral("%1 并非 WSS 服务的记录").arg(jsonlPath);
    }
    for (const auto &handshake : result.events) {
        if (handshake.value(QStringLiteral("path")).toString() != expectedPath) {
            return QStringLiteral("%1 的握手路径与 %2 不符").arg(caseId, expectedPath);
        }
    }
    return {};
}

/// 只判断本次 WSS 服务是否记录了该用例成功升级，不推断 TLS 握手结果。
inline QString verifyNoUpgrade(const QString &jsonlPath, const QString &caseId)
{
    const auto result = readCaseEventsOnce(jsonlPath, caseId, QStringLiteral("handshake_ok"));
    if (!result.error.isEmpty()) {
        return result.error;
    }
    if (!result.tls || !result.finished) {
        return QStringLiteral("缺少本次 WSS 服务的完整取证记录：%1").arg(jsonlPath);
    }
    if (!result.events.isEmpty()) {
        return QStringLiteral("%1 意外记录了成功的 WebSocket Upgrade").arg(caseId);
    }
    return {};
}

} // namespace QCurl::TestWebSocketEvidenceUtils

#endif // QCURL_TEST_WEBSOCKET_EVIDENCE_UTILS_H
