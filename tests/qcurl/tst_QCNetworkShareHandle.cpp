#include "tst_QCNetworkShareHandle.h"

/**
 * @file tst_QCNetworkShareHandle.cpp
 * @brief manager share handle（Cookie/SSL session）基础契约测试
 *
 * 目标：
 * - 默认关闭：不共享 Cookie（两次独立请求无法复用登录态）
 * - 显式开启 shareCookies：同一 QCNetworkAccessManager 内可共享 Cookie（跨请求）
 * - 隔离：不同 manager 间 Cookie 不互通（避免多账号/多租户污染）
 * - 并发 smoke：开启 shareCookies 后高并发请求不死锁不崩溃
 */

#include "QCNetworkAccessManager.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "private/QCBlockingCurlRequestSetup_p.h"
#include "private/QCCurlRequiredOptionAdapter_p.h"
#include "qcurl_http_script_server.h"
#include "test_source_paths.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QTimer>
#include <QUrlQuery>
#include <QVector>
#include <QtTest/QtTest>

#include <algorithm>

using namespace QCurl;

void TestQCNetworkShareHandle::cookieJarPersistsBeforeUnbind_data()
{
    QTest::addColumn<bool>("share");
    QTest::addColumn<bool>("write");
    QTest::addColumn<bool>("flushFails");
    QTest::newRow("shared-write") << true << true << false;
    QTest::newRow("private-write") << false << true << false;
    QTest::newRow("read-only") << true << false << false;
    QTest::newRow("flush-fails") << true << true << true;
}

void TestQCNetworkShareHandle::cookieJarPersistsBeforeUnbind()
{
    QFETCH(bool, share);
    QFETCH(bool, write);
    QFETCH(bool, flushFails);
    const auto oldFailure = qgetenv("QCURL_TEST_FORCE_CAPABILITY_ERROR");
    const auto restore    = qScopeGuard(
        [oldFailure] { qputenv("QCURL_TEST_FORCE_CAPABILITY_ERROR", oldFailure); });
    HttpScriptServer server(
        {HttpScriptServer::response(200,
                                    "ok",
                                    "Set-Cookie: persisted=value; Path=/; Max-Age=3600\r\n"),
         HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath("cookies.txt");
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig config;
    config.setShareCookies(share);
    manager.setShareHandleConfig(config);
    manager.setCookieFilePath(path,
                              write ? QCNetworkAccessManager::WriteOnly
                                    : QCNetworkAccessManager::ReadOnly);
    Internal::clearShareCookieLifecycleForTest();
    auto *reply = manager.get(QCNetworkRequest(server.url()));
    if (flushFails) {
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(".*CURLOPT_COOKIELIST.*"));
        connect(reply, &QCNetworkReply::readyRead, reply, [] {
            qputenv("QCURL_TEST_FORCE_CAPABILITY_ERROR", "CURLOPT_COOKIELIST");
        });
    }
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait(3000));
    QCOMPARE(reply->error(), NetworkError::NoError);
    if (flushFails) {
        QVERIFY(reply->capabilityWarnings().join(QString()).contains("CURLOPT_COOKIELIST"));
        delete reply;
        return;
    }
    delete reply;
    if (!write) {
        QVERIFY(!QFileInfo::exists(path));
        return;
    }
    QFile jar(path);
    QVERIFY(jar.open(QIODevice::ReadOnly));
    QVERIFY(jar.readAll().contains("\tpersisted\tvalue"));
    if (share) {
        const auto events = Internal::shareCookieLifecycleForTest();
        QVERIFY(events.indexOf("http-cookie-flush") >= 0);
        QVERIFY(events.indexOf("http-cookie-flush") < events.indexOf("share-unbind"));
    }
    QCNetworkAccessManager reader;
    reader.setCookieFilePath(path, QCNetworkAccessManager::ReadOnly);
    auto *loaded = reader.get(QCNetworkRequest(server.url()));
    QSignalSpy loadedDone(loaded, &QCNetworkReply::finished);
    QVERIFY(loadedDone.wait(3000));
    QCOMPARE(loaded->error(), NetworkError::NoError);
    QVERIFY(server.requests().last().contains("persisted=value"));
    loaded->deleteLater();
}

void TestQCNetworkShareHandle::expiredImportedCookiesAreNotSent_data()
{
    QTest::addColumn<qint64>("epoch");
    QTest::addColumn<bool>("maxAge");
    QTest::addColumn<bool>("sent");
    QTest::newRow("epoch") << qint64(0) << false << false;
    QTest::newRow("before-epoch") << qint64(-1) << false << false;
    QTest::newRow("expired") << qint64(1) << false << false;
    QTest::newRow("max-age-zero") << qint64(0) << true << false;
    QTest::newRow("session") << qint64(0) << false << true;
    QTest::newRow("future") << qint64(4102444800) << false << true;
}

void TestQCNetworkShareHandle::expiredImportedCookiesAreNotSent()
{
    QFETCH(qint64, epoch);
    QFETCH(bool, maxAge);
    QFETCH(bool, sent);
    HttpScriptServer server({HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig config;
    config.setShareCookies(true);
    manager.setShareHandleConfig(config);
    QCCookie cookie("expires", "old");
    QVERIFY(manager.importCookies({cookie}, server.url()));
    if (maxAge) {
        const auto delta = Internal::extractCookieDelta(
            {{"Set-Cookie", "expires=old; Path=/; Max-Age=0"}});
        QCOMPARE(delta.cookies().size(), 1);
        cookie = delta.cookies().first();
        QVERIFY(cookie.expirationDate().isValid());
    } else if (!sent || epoch != 0) {
        cookie.setExpirationDate(QDateTime::fromSecsSinceEpoch(epoch, QTimeZone::utc()));
    }
    QVERIFY(manager.importCookies({cookie, QCCookie("retained", "value")}, server.url()));
    const auto exported = manager.exportCookies(server.url());
    QVERIFY(exported);
    const auto containsCookie = [](const QList<QCCookie> &cookies) {
        return std::any_of(cookies.cbegin(), cookies.cend(), [](const QCCookie &item) {
            return item.name() == "expires";
        });
    };
    QCOMPARE(containsCookie(*exported), sent);
    auto *reply        = manager.get(QCNetworkRequest(server.url()));
    const auto cleanup = qScopeGuard([reply] { delete reply; });
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait(3000));
    QCOMPARE(reply->error(), NetworkError::NoError);
    const auto request = server.requests().last();
    QVERIFY(request.contains("retained=value"));
    QCOMPARE(request.contains("expires=old"), sent);
}

void TestQCNetworkShareHandle::initTestCase()
{
    QVERIFY2(startObserveServer(), qPrintable(m_skipReason));
}

void TestQCNetworkShareHandle::cleanupTestCase()
{
    stopObserveServer();
}

bool TestQCNetworkShareHandle::waitForFinished(QCNetworkReply *reply, int timeoutMs)
{
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);

    QObject::connect(reply, &QCNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);

    timer.start(timeoutMs);
    loop.exec();

    return reply->isFinished();
}

bool TestQCNetworkShareHandle::waitForPortReady(quint16 port, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();

    while (timer.elapsed() < timeoutMs) {
        QTcpSocket socket;
        socket.connectToHost(QHostAddress::LocalHost, port);
        if (socket.waitForConnected(200)) {
            socket.disconnectFromHost();
            return true;
        }
        QTest::qWait(50);
    }
    return false;
}

bool TestQCNetworkShareHandle::startObserveServer()
{
    stopObserveServer();
    m_skipReason.clear();

    if (!m_tempDir.isValid()) {
        m_skipReason = QStringLiteral("无法创建临时目录，跳过 share handle 测试");
        return false;
    }

    const QString scriptPath = TestSourcePaths::sourcePath(
        QStringLiteral("tests/libcurl_consistency/http_observe_server.py"));
    if (!QFileInfo::exists(scriptPath)) {
        m_skipReason = QStringLiteral("未找到 http_observe_server.py，跳过 share handle 测试");
        return false;
    }

    QTcpServer portProbe;
    if (!portProbe.listen(QHostAddress::LocalHost, 0)) {
        m_skipReason = QStringLiteral("无法申请本地端口，跳过 share handle 测试");
        return false;
    }
    m_port = portProbe.serverPort();
    portProbe.close();

    const QString logPath = QDir(m_tempDir.path()).absoluteFilePath(QStringLiteral("observe.jsonl"));
    m_server.setProgram(QStringLiteral("python3"));
    m_server.setArguments({scriptPath,
                           QStringLiteral("--port"),
                           QString::number(m_port),
                           QStringLiteral("--log-file"),
                           logPath});
    m_server.setProcessChannelMode(QProcess::MergedChannels);
    m_server.start();

    if (!m_server.waitForStarted(2000)) {
        m_skipReason = QStringLiteral("无法启动本地观测服务端（python3），跳过 share handle 测试");
        return false;
    }

    if (!waitForPortReady(m_port, 3000)) {
        const QString output = QString::fromUtf8(m_server.readAll());
        if (!output.isEmpty()) {
            qWarning().noquote() << "observe server output:\n" << output;
        }

        stopObserveServer();
        m_skipReason = QStringLiteral("本地观测服务端未就绪（端口未监听），跳过 share handle 测试");
        return false;
    }

    m_baseUrl = QStringLiteral("http://localhost:%1").arg(m_port);
    return true;
}

void TestQCNetworkShareHandle::stopObserveServer()
{
    if (m_server.state() == QProcess::NotRunning) {
        return;
    }

    m_server.terminate();
    if (!m_server.waitForFinished(1500)) {
        m_server.kill();
        m_server.waitForFinished(1500);
    }
}

void TestQCNetworkShareHandle::testCookieShareDisabledByDefault()
{
    QCNetworkAccessManager manager;

    QCNetworkRequest loginReq(QUrl(m_baseUrl + QStringLiteral("/login")));
    loginReq.setFollowLocation(false);
    QCNetworkReply *loginReply = manager.get(loginReq);
    QVERIFY(waitForFinished(loginReply, 5000));
    QCOMPARE(loginReply->error(), NetworkError::NoError);
    loginReply->deleteLater();

    QCNetworkRequest homeReq(QUrl(m_baseUrl + QStringLiteral("/home")));
    homeReq.setFollowLocation(false);
    QCNetworkReply *homeReply = manager.get(homeReq);
    QVERIFY(waitForFinished(homeReply, 5000));
    QVERIFY(homeReply->error() != NetworkError::NoError);
    homeReply->deleteLater();

    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

void TestQCNetworkShareHandle::testCookieShareWithinManager()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCNetworkRequest loginReq(QUrl(m_baseUrl + QStringLiteral("/login")));
    loginReq.setFollowLocation(false);
    QCNetworkReply *loginReply = manager.get(loginReq);
    QVERIFY(waitForFinished(loginReply, 5000));
    QCOMPARE(loginReply->error(), NetworkError::NoError);
    loginReply->deleteLater();

    shareCfg.setShareSslSession(true);
    manager.setShareHandleConfig(shareCfg);
    shareCfg.setShareSslSession(false);
    manager.setShareHandleConfig(shareCfg);

    QCNetworkRequest homeReq(QUrl(m_baseUrl + QStringLiteral("/home")));
    homeReq.setFollowLocation(false);
    QCNetworkReply *homeReply = manager.get(homeReq);
    QVERIFY(waitForFinished(homeReply, 5000));
    QCOMPARE(homeReply->error(), NetworkError::NoError);
    const auto body = homeReply->readAll();
    QVERIFY(body.has_value());
    QCOMPARE(*body, QByteArray("home-ok\n"));
    homeReply->deleteLater();

    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

void TestQCNetworkShareHandle::testCookieShareIsolationAcrossManagers()
{
    QCNetworkAccessManager managerA;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    managerA.setShareHandleConfig(shareCfg);

    QCNetworkAccessManager managerB;
    managerB.setShareHandleConfig(shareCfg);

    QCNetworkRequest loginReq(QUrl(m_baseUrl + QStringLiteral("/login")));
    loginReq.setFollowLocation(false);
    QCNetworkReply *loginReply = managerA.get(loginReq);
    QVERIFY(waitForFinished(loginReply, 5000));
    QCOMPARE(loginReply->error(), NetworkError::NoError);
    loginReply->deleteLater();

    QCNetworkRequest homeReq(QUrl(m_baseUrl + QStringLiteral("/home")));
    homeReq.setFollowLocation(false);

    QCNetworkReply *homeReplyB = managerB.get(homeReq);
    QVERIFY(waitForFinished(homeReplyB, 5000));
    QVERIFY(homeReplyB->error() != NetworkError::NoError);
    homeReplyB->deleteLater();

    QCNetworkReply *homeReplyA = managerA.get(homeReq);
    QVERIFY(waitForFinished(homeReplyA, 5000));
    QCOMPARE(homeReplyA->error(), NetworkError::NoError);
    homeReplyA->deleteLater();

    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

void TestQCNetworkShareHandle::testCookieShareConcurrencySmoke()
{
    QCNetworkAccessManager manager;
    QCNetworkAccessManager::ShareHandleConfig shareCfg;
    shareCfg.setShareCookies(true);
    manager.setShareHandleConfig(shareCfg);

    QCNetworkRequest loginReq(QUrl(m_baseUrl + QStringLiteral("/login")));
    loginReq.setFollowLocation(false);
    QCNetworkReply *loginReply = manager.get(loginReq);
    QVERIFY(waitForFinished(loginReply, 5000));
    QCOMPARE(loginReply->error(), NetworkError::NoError);
    loginReply->deleteLater();

    constexpr int kConcurrency = 64;
    QVector<QPointer<QCNetworkReply>> replies;
    replies.reserve(kConcurrency);

    int finishedCount = 0;
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);

    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(15000);

    for (int i = 0; i < kConcurrency; ++i) {
        QUrl url(m_baseUrl + QStringLiteral("/home"));
        QUrlQuery query(url);
        query.addQueryItem(QStringLiteral("id"), QString::number(i));
        url.setQuery(query);

        QCNetworkRequest req(url);
        req.setFollowLocation(false);
        QCNetworkReply *reply = manager.get(req);
        replies.append(reply);

        QObject::connect(reply, &QCNetworkReply::finished, this, [&finishedCount, &loop]() {
            finishedCount += 1;
            if (finishedCount >= kConcurrency) {
                loop.quit();
            }
        });
    }

    loop.exec();
    QCOMPARE(finishedCount, kConcurrency);

    for (const auto &r : replies) {
        QVERIFY(r);
        QVERIFY(r->isFinished());
        QCOMPARE(r->error(), NetworkError::NoError);
        r->deleteLater();
    }

    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

QTEST_MAIN(TestQCNetworkShareHandle)
