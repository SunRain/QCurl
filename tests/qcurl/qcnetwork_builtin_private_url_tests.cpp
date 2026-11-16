#include "QCNetworkAccessManager.h"
#include "QCNetworkCachePolicy.h"
#include "QCNetworkDefaultLogger.h"
#include "QCNetworkDiagnosticQueryPolicy.h"
#include "QCNetworkMemoryCache.h"
#include "QCNetworkMiddleware.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "private/QCNetworkMiddlewareInternal_p.h"
#include "qcnetwork_builtin_log_test.h"
#include "qcurl_http_script_server.h"

#include <QLoggingCategory>
#include <QMutex>
#include <QMutexLocker>
#include <QPointer>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QtTest>

#include <memory>

using namespace QCurl;

namespace {
QMutex s_privateMessagesMutex;
QStringList s_privateMessages;

void capturePrivateMessage(QtMsgType, const QMessageLogContext &, const QString &message)
{
    QMutexLocker locker(&s_privateMessagesMutex);
    s_privateMessages.append(message);
}

void clearPrivateMessages()
{
    QMutexLocker locker(&s_privateMessagesMutex);
    s_privateMessages.clear();
}

QStringList privateMessages()
{
    QMutexLocker locker(&s_privateMessagesMutex);
    return s_privateMessages;
}

void verifyPrivateMessages(bool trace)
{
    const QString log = privateMessages().join('\n');
    for (const char *secret : {"private-path-marker",
                               "private-query-marker",
                               "private-redirect-marker",
                               "private-header-marker",
                               "127.0.0.1"}) {
        QVERIFY2(!log.contains(QString::fromLatin1(secret)), qPrintable(log));
    }
    QVERIFY(log.contains(QStringLiteral("[REDACTED URL]")));
    const QRegularExpression completion(QStringLiteral(
        R"(Request finished Transfer token: ([1-9][0-9]*) CURLcode: 0 HTTP code: )"));
    QVERIFY2(completion.match(log).hasMatch(), qPrintable(log));
    QVERIFY(!log.contains(QStringLiteral("QCurl::QCNetworkReply(")));
    if (trace) {
        QVERIFY(log.contains(QStringLiteral("HEADER_OUT")));
    }
}

void verifyStructuredErrors(const QStringList &messages, NetworkError error, int status)
{
    const QString fields
        = QStringLiteral("error=%1 status=%2 ").arg(static_cast<int>(error)).arg(status);
    for (const auto &prefix :
         {QStringLiteral("[QCurl Middleware] Response error:"), QStringLiteral("[QCurl] Error:")}) {
        const auto entries = messages.filter(prefix);
        QCOMPARE(entries.size(), 1);
        QVERIFY2(entries.constFirst().contains(fields), qPrintable(entries.constFirst()));
    }
}

} // namespace

void tst_QCNetworkBuiltinLogRedaction::privateUrlDiagnostics_data()
{
    QTest::addColumn<bool>("trace");
    QTest::addColumn<int>("status");
    for (bool trace : {false, true}) {
        for (int status : {200, 302, 503}) {
            QTest::newRow(qPrintable(QStringLiteral("trace-%1-status-%2").arg(trace).arg(status)))
                << trace << status;
        }
    }
}

void tst_QCNetworkBuiltinLogRedaction::privateUrlDiagnostics()
{
    QFETCH(bool, trace);
    QFETCH(int, status);
    HttpScriptServer server({HttpScriptServer::response(
        status,
        "body",
        "Location: /private-redirect-marker?opaque=secret\r\nX-Private: "
        "private-header-marker\r\n")});
    QVERIFY(server.start());
    const bool previousDebug = QLoggingCategory::defaultCategory()->isDebugEnabled();
    QLoggingCategory::defaultCategory()->setEnabled(QtDebugMsg, true);
    clearPrivateMessages();
    const auto previous = qInstallMessageHandler(capturePrivateMessage);
    const auto restore  = qScopeGuard([previous, previousDebug] {
        qInstallMessageHandler(previous);
        QLoggingCategory::defaultCategory()->setEnabled(QtDebugMsg, previousDebug);
    });
    QCNetworkAccessManager manager;
    QCLoggingMiddleware logging;
    QCErrorHandlingMiddleware errors;
    manager.addMiddleware(&logging);
    manager.addMiddleware(&errors);
    auto logger = QCNetworkLoggerHandle::create<QCNetworkDefaultLogger>();
    static_cast<QCNetworkDefaultLogger *>(logger.get())->setMinLogLevel(NetworkLogLevel::Debug);
    manager.setLogger(logger);
    manager.setDebugTraceEnabled(trace);
    auto url = server.url();
    url.setPath(QStringLiteral("/private-path-marker"));
    url.setQuery(QStringLiteral("signature=private-query-marker"));
    QCNetworkRequest request(url);
    request.setFollowLocation(false);
    request.setDiagnosticQueryPolicy(QCNetworkDiagnosticQueryPolicy::RedactedUrl);
    qDebug() << request;
    auto *reply = manager.get(request);
    QVERIFY(reply);
    // 应用可用私密地址命名对象；内建完成日志不能借 QObject 调试输出回显该名称。
    reply->setObjectName(url.toString());
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    QVERIFY(finished.wait());
    QCOMPARE(reply->httpStatusCode(), status);
    QCOMPARE(reply->url(), url);
    QCOMPARE(server.requests().size(), 1);
    QVERIFY(server.requests().first().startsWith(
        "GET /private-path-marker?signature=private-query-marker HTTP/1.1\r\n"));
    verifyPrivateMessages(trace);
    if (status >= 400) {
        verifyStructuredErrors(privateMessages(), NetworkError::HttpServiceUnavailable, status);
    }
}

void tst_QCNetworkBuiltinLogRedaction::privateErrorsKeepStructuredDiagnostics_data()
{
    QTest::addColumn<NetworkError>("error");
    QTest::newRow("output-device") << NetworkError::OutputDeviceError;
    QTest::newRow("callback") << NetworkError::CallbackError;
}

void tst_QCNetworkBuiltinLogRedaction::privateErrorsKeepStructuredDiagnostics()
{
    QFETCH(NetworkError, error);
    clearPrivateMessages();
    const auto previous = qInstallMessageHandler(capturePrivateMessage);
    const auto restore  = qScopeGuard([previous] { qInstallMessageHandler(previous); });
    QCNetworkMemoryCache cache;
    QCLoggingMiddleware logging;
    QCErrorHandlingMiddleware errors;
    QCNetworkAccessManager manager;
    manager.setCache(&cache);
    manager.addMiddleware(&logging);
    manager.addMiddleware(&errors);
    int callbackCount = 0;
    QString callbackError;
    errors.setErrorCallback([&](const QString &message) {
        ++callbackCount;
        callbackError = message;
    });
    QCNetworkRequest request{QUrl(QStringLiteral("http://example.invalid/private-path-marker"))};
    request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    request.setDiagnosticQueryPolicy(QCNetworkDiagnosticQueryPolicy::RedactedUrl);
    auto *reply = manager.get(request);
    QVERIFY(reply);
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    const QString rawError = QStringLiteral(
        "failed for https://example.invalid/private-error-marker?opaque=private-query-marker");
    // 在进入网络 attempt 前报告失败，不能依赖 multi 的 Debug 完成日志补充错误分类。
    reply->abortWithError(error, rawError);
    QCOMPARE(finished.count(), 1);
    QCOMPARE(reply->error(), error);
    QCOMPARE(reply->errorString(), rawError);
    QCOMPARE(callbackCount, 1);
    QCOMPARE(callbackError, rawError);
    const auto messages = privateMessages();
    verifyStructuredErrors(messages, error, 0);
    const QString log = messages.join('\n');
    QVERIFY2(!log.contains(QStringLiteral("private-error-marker")), qPrintable(log));
    QVERIFY2(!log.contains(QStringLiteral("private-query-marker")), qPrintable(log));
    QVERIFY(log.contains(QStringLiteral("[REDACTED: private transfer error]")));
    QVERIFY(!log.contains(QStringLiteral("Request finished")));
}

void tst_QCNetworkBuiltinLogRedaction::errorCallbackCanDestroyManager_data()
{
    QTest::addColumn<QCNetworkDiagnosticQueryPolicy>("policy");
    QTest::addColumn<QString>("expectedDiagnostic");
    QTest::newRow("default") << QCNetworkDiagnosticQueryPolicy::Redacted
                             << QStringLiteral("Cache miss with OnlyCache policy");
    QTest::newRow("full") << QCNetworkDiagnosticQueryPolicy::Full
                          << QStringLiteral("Cache miss with OnlyCache policy");
    QTest::newRow("private") << QCNetworkDiagnosticQueryPolicy::RedactedUrl
                             << QStringLiteral("[REDACTED: private transfer error]");
}

void tst_QCNetworkBuiltinLogRedaction::errorCallbackCanDestroyManager()
{
    QFETCH(QCNetworkDiagnosticQueryPolicy, policy);
    QFETCH(QString, expectedDiagnostic);
    clearPrivateMessages();
    const auto previous = qInstallMessageHandler(capturePrivateMessage);
    const auto restore  = qScopeGuard([previous] { qInstallMessageHandler(previous); });
    QCNetworkMemoryCache cache;
    QCErrorHandlingMiddleware errors;
    auto manager = std::make_unique<QCNetworkAccessManager>();
    manager->setCache(&cache);
    int callbackCount = 0;
    QString callbackError;
    errors.setErrorCallback([&](const QString &error) {
        ++callbackCount;
        callbackError = error;
        manager.reset();
    });
    manager->addMiddleware(&errors);
    QCNetworkRequest request{QUrl(QStringLiteral("http://example.invalid/private-path"))};
    request.setCachePolicy(QCNetworkCachePolicy::OnlyCache);
    request.setDiagnosticQueryPolicy(policy);
    QPointer<QCNetworkReply> reply = manager->get(request);
    QVERIFY(reply);
    QTRY_COMPARE(callbackCount, 1);
    QVERIFY(!manager);
    QVERIFY(reply.isNull());
    QCOMPARE(callbackError, QStringLiteral("Cache miss with OnlyCache policy"));
    const QString log = privateMessages().join('\n');
    QVERIFY2(log.contains(expectedDiagnostic), qPrintable(log));
    QVERIFY2(log.contains(QStringLiteral("error=3 status=0 ")), qPrintable(log));
    if (policy == QCNetworkDiagnosticQueryPolicy::RedactedUrl) {
        QVERIFY2(!log.contains(callbackError), qPrintable(log));
    }
}
