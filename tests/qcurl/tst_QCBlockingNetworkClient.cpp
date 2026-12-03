/**
 * @file
 * @brief Blocking Extras 同步客户端 raw QIODevice 上传合同测试。
 */

#include "QCBlockingCookieStore.h"
#include "QCBlockingNetworkClient.h"
#include "QCNetworkError.h"
#include "QCNetworkRequest.h"
#include "qcblocking_upload_echo_server.h"
#include "qcurl_http_script_server.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QTemporaryFile>
#include <QThread>
#include <QtTest/QtTest>

#include <cstring>
#include <curl/curl.h>
#include <future>
#include <utility>

using namespace QCurl;

namespace {

class SequentialDevice final : public QIODevice
{
public:
    explicit SequentialDevice(QByteArray data, QObject *parent = nullptr)
        : QIODevice(parent)
        , m_data(std::move(data))
    {}

    bool isSequential() const override { return true; }

protected:
    qint64 readData(char *data, qint64 maxSize) override
    {
        const qint64 remaining = m_data.size() - m_offset;
        const qint64 amount    = qMin(maxSize, remaining);
        if (amount <= 0) {
            return 0;
        }
        std::memcpy(data, m_data.constData() + m_offset, static_cast<size_t>(amount));
        m_offset += amount;
        return amount;
    }

    qint64 writeData(const char *, qint64) override { return -1; }

private:
    QByteArray m_data;
    qint64 m_offset = 0;
};

class ShortWriteDevice final : public QIODevice
{
public:
    explicit ShortWriteDevice(qint64 maxChunkBytes, QObject *parent = nullptr)
        : QIODevice(parent)
        , m_maxChunkBytes(maxChunkBytes)
    {}

    bool isSequential() const override { return true; }
    [[nodiscard]] QByteArray data() const { return m_data; }

protected:
    qint64 readData(char *, qint64) override { return -1; }

    qint64 writeData(const char *data, qint64 maxSize) override
    {
        const qint64 amount = qMin(maxSize, m_maxChunkBytes);
        m_data.append(data, static_cast<qsizetype>(amount));
        return amount;
    }

private:
    qint64 m_maxChunkBytes;
    QByteArray m_data;
};

class ZeroWriteDevice final : public QIODevice
{
public:
    bool isSequential() const override { return true; }

protected:
    qint64 readData(char *, qint64) override { return -1; }
    qint64 writeData(const char *, qint64) override { return 0; }
};

class FailingWriteDevice final : public QIODevice
{
public:
    bool isSequential() const override { return true; }

protected:
    qint64 readData(char *, qint64) override { return -1; }

    qint64 writeData(const char *, qint64) override
    {
        setErrorString(QStringLiteral("synthetic output failure"));
        return -1;
    }
};

QCBlockingNetworkClient makeClient()
{
    QCBlockingNetworkClient::Options options;
    options.setApplicationThreadPolicy(
        QCBlockingNetworkClient::ApplicationThreadPolicy::AllowForCliOrTests);
    return QCBlockingNetworkClient(options);
}

QCNetworkRequest makeRequest(const QUrl &url)
{
    QCNetworkRequest request(url);
    request.setRawHeader(QByteArrayLiteral("Expect"), QByteArray());
    return request;
}

struct ProgressProbe
{
    int calls                             = 0;
    qint64 maxBytesReceived               = 0;
    bool cancelAfterFirstDownloadProgress = false;
};

bool recordProgress(const QCTransferProgress &progress, void *userData)
{
    auto *probe = static_cast<ProgressProbe *>(userData);
    if (!probe) {
        return false;
    }

    ++probe->calls;
    probe->maxBytesReceived = qMax(probe->maxBytesReceived, progress.bytesReceived());
    return !probe->cancelAfterFirstDownloadProgress || progress.bytesReceived() <= 0;
}

} // namespace

class tst_QCBlockingNetworkClient : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void postDeviceWithExplicitSize();
    void putDeviceWithInferredSeekableSize();
    void appliesCookieSnapshotAndReturnsCookieDelta();
    void downloadUsesCookieSnapshot_data();
    void downloadUsesCookieSnapshot();
    void streamPostRedirect_data();
    void streamPostRedirect();
    void finalResponseHeaders_data();
    void finalResponseHeaders();
    void rejectsInvalidDevice_data();
    void rejectsInvalidDevice();
    void rejectsCrossThreadDevice();
    void rejectsSequentialDeviceWithoutExplicitSize();
    void getRejectsBodyOverMemoryLimit();
    void getReportsProgress();
    void getCanBeCancelledFromProgressCallback();
    void headersPreserveDuplicateSetCookieOrder();
    void setCookieMaxAgeZeroReturnsExpiredCookieDelta();
    void setCookieMaxAgeOverridesExpiresRegardlessOfOrder();
    void setCookieExpiresGmtReturnsPersistentDelta();
    void downloadToDeviceWritesLargeResponse();
    void downloadToDeviceCompletesShortWrites();
    void downloadToDeviceRejectsZeroProgressWrite();
    void downloadToDevicePreservesNegativeWriteDiagnostic();
    void downloadToDeviceRejectsInvalidOutput_data();
    void downloadToDeviceRejectsInvalidOutput();
    void customRequestRejectsInvalidMethod_data();
    void customRequestRejectsInvalidMethod();
    void customDeleteWithBodySendsExplicitMethod();
};

void tst_QCBlockingNetworkClient::postDeviceWithExplicitSize()
{
    UploadEchoServer server;
    QVERIFY(server.start());

    const QByteArray payload = QByteArrayLiteral("post body from device");
    QBuffer device;
    device.setData(payload);
    QVERIFY(device.open(QIODevice::ReadOnly));

    const auto result = makeClient().post(makeRequest(server.url(QStringLiteral("/post"))),
                                          &device,
                                          payload.size());
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(result.statusCode(), 200);
    QCOMPARE(result.body(), payload);
    QCOMPARE(server.lastRequest().method, QByteArrayLiteral("POST"));
    QCOMPARE(server.lastRequest().body, payload);
}

void tst_QCBlockingNetworkClient::putDeviceWithInferredSeekableSize()
{
    UploadEchoServer server;
    QVERIFY(server.start());

    const QByteArray payload = QByteArrayLiteral("prefix:put body from device");
    QBuffer device;
    device.setData(payload);
    QVERIFY(device.open(QIODevice::ReadOnly));
    QVERIFY(device.seek(7));

    const QByteArray expected = payload.mid(7);
    const auto result = makeClient().put(makeRequest(server.url(QStringLiteral("/put"))), &device);
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(result.statusCode(), 200);
    QCOMPARE(result.body(), expected);
    QCOMPARE(server.lastRequest().method, QByteArrayLiteral("PUT"));
    QCOMPARE(server.lastRequest().body, expected);
}

void tst_QCBlockingNetworkClient::appliesCookieSnapshotAndReturnsCookieDelta()
{
    UploadEchoServer server;
    QVERIFY(server.start(2));

    QCBlockingRequestOptions requestOptions;
    requestOptions.setCookieSnapshot(
        QCCookieSnapshot({QCCookie(QByteArrayLiteral("session"), QByteArrayLiteral("input"))}));

    const auto result = makeClient().post(makeRequest(server.url(QStringLiteral("/cookies"))),
                                          QByteArrayLiteral("body"),
                                          requestOptions);
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(server.lastRequest().cookie, QByteArrayLiteral("session=input"));
    QVERIFY(!result.cookieDelta().isEmpty());
    QCOMPARE(result.cookieDelta().cookies().constFirst().name(), QByteArrayLiteral("session"));
    QCOMPARE(result.cookieDelta().cookies().constFirst().value(), QByteArrayLiteral("updated"));
    QCOMPARE(result.rawHeaders().value(QByteArrayLiteral("Set-Cookie")),
             QByteArrayLiteral("session=updated; Path=/"));
    QCOMPARE(result.bytesReceived(), qint64(4));

    const auto getResult = makeClient().get(makeRequest(server.url(QStringLiteral("/cookies"))),
                                            requestOptions);
    QVERIFY2(getResult.isSuccess(), qPrintable(getResult.errorMessage()));
    QCOMPARE(server.lastRequest().cookie, QByteArrayLiteral("session=input"));
}

void tst_QCBlockingNetworkClient::downloadUsesCookieSnapshot_data()
{
    QTest::addColumn<bool>("withCookie");
    QTest::newRow("snapshot") << true;
    QTest::newRow("empty") << false;
}

void tst_QCBlockingNetworkClient::downloadUsesCookieSnapshot()
{
    QFETCH(bool, withCookie);
    UploadEchoServer::ResponsePlan plan;
    plan.body = "download-body";
    UploadEchoServer server(plan);
    QVERIFY(server.start(2));
    QCBlockingRequestOptions options;
    if (withCookie) {
        options.setCookieSnapshot(QCCookieSnapshot({QCCookie("test-cookie", "input")}));
    }
    const auto cookieFields = [](const UploadEchoServer::RequestRecord &record) {
        QList<QByteArray> values;
        for (const auto &header : record.headers) {
            if (header.first.compare("Cookie", Qt::CaseInsensitive) == 0) {
                values.append(header.second);
            }
        }
        return values;
    };
    const QList<QByteArray> expected = withCookie ? QList<QByteArray>{"test-cookie=input"}
                                                  : QList<QByteArray>{};
    const auto request = makeRequest(server.url("/cookies"));
    const auto get     = makeClient().get(request, options);
    QVERIFY(get.isSuccess());
    QCOMPARE(cookieFields(server.lastRequest()), expected);
    QBuffer output;
    QVERIFY(output.open(QIODevice::ReadWrite));
    const auto download = makeClient().downloadToDevice(request, &output, options);
    QVERIFY(download.isSuccess());
    QCOMPARE(cookieFields(server.lastRequest()), expected);
    QCOMPARE(output.data(), get.body());
    QCOMPARE(download.bytesReceived(), get.bytesReceived());
}

void tst_QCBlockingNetworkClient::streamPostRedirect_data()
{
    QTest::addColumn<int>("status");
    QTest::addColumn<bool>("keepPost");
    QTest::addColumn<bool>("sequential");
    for (const int status : {301, 302, 303, 307, 308}) {
        for (const bool sequential : {false, true}) {
            const auto row = QByteArray::number(status)
                             + (sequential ? "-sequential" : "-seekable");
            QTest::newRow(row) << status << false << sequential;
        }
    }
    QTest::newRow("keep-post-302") << 302 << true << false;
}

void tst_QCBlockingNetworkClient::streamPostRedirect()
{
    QFETCH(int, status);
    QFETCH(bool, keepPost);
    QFETCH(bool, sequential);
    HttpScriptServer target({HttpScriptServer::response(200, "ok")});
    QVERIFY(target.start());
    HttpScriptServer origin(
        {HttpScriptServer::response(status, "", "Location: " + target.url().toEncoded() + "\r\n")});
    QVERIFY(origin.start());
    auto request = makeRequest(origin.url());
    request.setTimeout(std::chrono::milliseconds(2000));
    if (keepPost) {
        request.setPostRedirectPolicy(QCNetworkPostRedirectPolicy::KeepPost302);
    }
    const QByteArray payload("stream-post");
    auto buffered = std::async(std::launch::async,
                               [=] { return QCBlockingNetworkClient().post(request, payload); });
    QTRY_VERIFY(buffered.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    QVERIFY(buffered.get().isSuccess());
    auto streamed = std::async(std::launch::async, [=] {
        QBuffer buffer;
        buffer.setData(payload);
        buffer.open(QIODevice::ReadOnly);
        SequentialDevice source(payload);
        source.open(QIODevice::ReadOnly);
        return QCBlockingNetworkClient().post(request,
                                              sequential ? static_cast<QIODevice *>(&source)
                                                         : &buffer,
                                              payload.size());
    });
    QTRY_VERIFY(streamed.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result   = streamed.get();
    const bool preserve = keepPost || status >= 307;
    if (sequential && preserve) {
        QCOMPARE(result.error(), NetworkError::ReplayNotSupported);
    } else {
        QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
        QCOMPARE(target.requests().size(), 2);
        QCOMPARE(target.requests()[1].split(' ').first(), target.requests()[0].split(' ').first());
        QCOMPARE(target.requests()[1].mid(target.requests()[1].indexOf("\r\n\r\n") + 4),
                 preserve ? payload : QByteArray());
    }
}

void tst_QCBlockingNetworkClient::finalResponseHeaders_data()
{
    QTest::addColumn<bool>("follow");
    QTest::newRow("follow") << true;
    QTest::newRow("stop-at-redirect") << false;
}

void tst_QCBlockingNetworkClient::finalResponseHeaders()
{
    QFETCH(bool, follow);
    HttpScriptServer target({HttpScriptServer::response(
        200, "ok", "X-Final: one\r\nX-Final: two\r\nSet-Cookie: final=yes; Path=/\r\n")});
    QVERIFY(target.start());
    auto response = HttpScriptServer::response(
        302,
        "",
        "Location: " + target.url().toEncoded()
            + "\r\nX-Redirect: only\r\nSet-Cookie: intermediate=yes; Path=/\r\n");
    response.headers.prepend("HTTP/1.1 103 Early Hints\r\nX-Early: only\r\n\r\n");
    HttpScriptServer origin({response});
    QVERIFY(origin.start());
    auto request = makeRequest(origin.url());
    request.setFollowLocation(follow);
    auto pending = std::async(std::launch::async,
                              [=] { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QVERIFY(result.isSuccess());
    QVERIFY(!result.rawHeaders().contains("X-Early"));
    QCOMPARE(result.rawHeaders().contains("X-Redirect"), !follow);
    QList<QByteArray> duplicates;
    for (const auto &header : result.headers()) {
        if (header.first == "X-Final")
            duplicates.append(header.second);
    }
    QCOMPARE(duplicates, follow ? QList<QByteArray>({"one", "two"}) : QList<QByteArray>());
    QCOMPARE(result.cookieDelta().cookies().size(), 1);
    QCOMPARE(result.cookieDelta().cookies()[0].name(),
             follow ? QByteArray("final") : QByteArray("intermediate"));
}

void tst_QCBlockingNetworkClient::rejectsInvalidDevice_data()
{
    QTest::addColumn<bool>("useNullDevice");
    QTest::addColumn<bool>("openDevice");
    QTest::addColumn<int>("openMode");
    QTest::addColumn<QString>("messageNeedle");

    QTest::newRow("null") << true << false << int(QIODevice::NotOpen)
                          << QStringLiteral("must not be null");
    QTest::newRow("unopened") << false << false << int(QIODevice::NotOpen)
                              << QStringLiteral("open and readable");
    QTest::newRow("write-only") << false << true << int(QIODevice::WriteOnly)
                                << QStringLiteral("open and readable");
}

void tst_QCBlockingNetworkClient::rejectsInvalidDevice()
{
    QFETCH(bool, useNullDevice);
    QFETCH(bool, openDevice);
    QFETCH(int, openMode);
    QFETCH(QString, messageNeedle);

    QBuffer device;
    device.setData(QByteArrayLiteral("body"));
    if (openDevice) {
        QVERIFY(device.open(QIODevice::OpenMode(openMode)));
    }

    const auto result = makeClient().post(makeRequest(
                                              QUrl(QStringLiteral("http://127.0.0.1:1/post"))),
                                          useNullDevice ? nullptr : &device,
                                          qint64(4));
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::InputDeviceError);
    QVERIFY2(result.errorMessage().contains(messageNeedle), qPrintable(result.errorMessage()));
}

void tst_QCBlockingNetworkClient::rejectsCrossThreadDevice()
{
    QThread worker;
    QThread *mainThread = QThread::currentThread();
    QBuffer device;
    device.setData(QByteArrayLiteral("body"));
    QVERIFY(device.open(QIODevice::ReadOnly));
    device.moveToThread(&worker);
    worker.start();

    const auto result = makeClient().put(makeRequest(
                                             QUrl(QStringLiteral("http://127.0.0.1:1/put"))),
                                         &device,
                                         qint64(4));
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::InputDeviceError);
    QVERIFY(result.errorMessage().contains(QStringLiteral("calling thread")));

    QMetaObject::invokeMethod(
        &device,
        [&device, mainThread]() { device.moveToThread(mainThread); },
        Qt::BlockingQueuedConnection);
    worker.quit();
    QVERIFY(worker.wait(30000));
}

void tst_QCBlockingNetworkClient::rejectsSequentialDeviceWithoutExplicitSize()
{
    SequentialDevice device(QByteArrayLiteral("body"));
    QVERIFY(device.open(QIODevice::ReadOnly));

    const auto result = makeClient().post(makeRequest(
                                              QUrl(QStringLiteral("http://127.0.0.1:1/post"))),
                                          &device);
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::ReplayNotSupported);
    QVERIFY(result.errorMessage().contains(QStringLiteral("requires explicit size")));
}

void tst_QCBlockingNetworkClient::getRejectsBodyOverMemoryLimit()
{
    UploadEchoServer::ResponsePlan plan;
    plan.body = QByteArrayLiteral("larger-than-limit");
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    QCBlockingRequestOptions requestOptions;
    requestOptions.setMaxInMemoryBodyBytes(4);

    const auto result = makeClient().get(makeRequest(server.url(QStringLiteral("/large"))),
                                         requestOptions);
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::BodyTooLarge);
    QVERIFY(result.errorMessage().contains(QStringLiteral("maxInMemoryBodyBytes")));
}

void tst_QCBlockingNetworkClient::getReportsProgress()
{
    UploadEchoServer::ResponsePlan plan;
    plan.body = QByteArray(64 * 1024, 'p');
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    ProgressProbe probe;
    QCBlockingRequestOptions requestOptions;
    requestOptions.setProgressCallback(recordProgress, &probe);

    const auto result = makeClient().get(makeRequest(server.url(QStringLiteral("/progress"))),
                                         requestOptions);
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QVERIFY(probe.calls > 0);
    QCOMPARE(probe.maxBytesReceived, qint64(plan.body.size()));
}

void tst_QCBlockingNetworkClient::getCanBeCancelledFromProgressCallback()
{
    UploadEchoServer::ResponsePlan plan;
    plan.body = QByteArray(64 * 1024, 'c');
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    ProgressProbe probe;
    probe.cancelAfterFirstDownloadProgress = true;
    QCBlockingRequestOptions requestOptions;
    requestOptions.setProgressCallback(recordProgress, &probe);

    const auto result = makeClient().get(makeRequest(server.url(QStringLiteral("/cancel"))),
                                         requestOptions);
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::OperationCancelled);
    QCOMPARE(result.diagnosticCurlCode(), int(CURLE_ABORTED_BY_CALLBACK));
    QVERIFY(result.errorMessage().contains(QStringLiteral("progress callback")));
    QVERIFY(probe.calls > 0);
    QVERIFY(probe.maxBytesReceived > 0);
}

void tst_QCBlockingNetworkClient::headersPreserveDuplicateSetCookieOrder()
{
    UploadEchoServer::ResponsePlan plan;
    plan.extraHeaders = {
        QByteArrayLiteral("Set-Cookie: first=1; Path=/"),
        QByteArrayLiteral("X-Trace: a"),
        QByteArrayLiteral("Set-Cookie: second=2; Path=/"),
    };
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    const auto result = makeClient().get(makeRequest(server.url(QStringLiteral("/cookies"))));
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));

    const auto headers = result.headers();
    QList<QByteArray> setCookies;
    for (const auto &header : headers) {
        if (header.first.compare(QByteArrayLiteral("Set-Cookie"), Qt::CaseInsensitive) == 0) {
            setCookies.append(header.second);
        }
    }
    QCOMPARE(setCookies.size(), 2);
    QCOMPARE(setCookies.at(0), QByteArrayLiteral("first=1; Path=/"));
    QCOMPARE(setCookies.at(1), QByteArrayLiteral("second=2; Path=/"));
    QCOMPARE(result.cookieDelta().cookies().size(), 2);
    QCOMPARE(result.cookieDelta().cookies().at(0).name(), QByteArrayLiteral("first"));
    QCOMPARE(result.cookieDelta().cookies().at(1).name(), QByteArrayLiteral("second"));
}

void tst_QCBlockingNetworkClient::setCookieMaxAgeZeroReturnsExpiredCookieDelta()
{
    UploadEchoServer::ResponsePlan plan;
    plan.extraHeaders = {
        QByteArrayLiteral("Set-Cookie: expired=gone; Max-Age=0; Path=/; HttpOnly; Secure"),
    };
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    const auto result = makeClient().get(makeRequest(server.url(QStringLiteral("/cookies"))));
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));

    const auto cookies = result.cookieDelta().cookies();
    QCOMPARE(cookies.size(), 1);

    const QCCookie cookie = cookies.constFirst();
    QCOMPARE(cookie.name(), QByteArrayLiteral("expired"));
    QCOMPARE(cookie.value(), QByteArrayLiteral("gone"));
    QCOMPARE(cookie.path(), QStringLiteral("/"));
    QVERIFY(cookie.isHttpOnly());
    QVERIFY(cookie.isSecure());
    QVERIFY(cookie.expirationDate().isValid());
    QVERIFY(cookie.expirationDate() <= QDateTime::currentDateTimeUtc());
}

void tst_QCBlockingNetworkClient::setCookieMaxAgeOverridesExpiresRegardlessOfOrder()
{
    UploadEchoServer::ResponsePlan plan;
    plan.extraHeaders = {
        QByteArrayLiteral("Set-Cookie: maxage-first=gone; Max-Age=0; "
                          "Expires=Tue, 09 Jun 2099 10:18:14 +0000; Path=/"),
        QByteArrayLiteral("Set-Cookie: expires-first=gone; "
                          "Expires=Tue, 09 Jun 2099 10:18:14 GMT; Max-Age=0; Path=/"),
    };
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    const auto result = makeClient().get(makeRequest(server.url(QStringLiteral("/cookies"))));
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));

    const auto cookies = result.cookieDelta().cookies();
    QCOMPARE(cookies.size(), 2);
    QCOMPARE(cookies.at(0).name(), QByteArrayLiteral("maxage-first"));
    QVERIFY(cookies.at(0).expirationDate().isValid());
    QVERIFY(cookies.at(0).expirationDate() <= QDateTime::currentDateTimeUtc());
    QCOMPARE(cookies.at(1).name(), QByteArrayLiteral("expires-first"));
    QVERIFY(cookies.at(1).expirationDate().isValid());
    QVERIFY(cookies.at(1).expirationDate() <= QDateTime::currentDateTimeUtc());
}

void tst_QCBlockingNetworkClient::setCookieExpiresGmtReturnsPersistentDelta()
{
    UploadEchoServer::ResponsePlan plan;
    plan.extraHeaders = {
        QByteArrayLiteral("Set-Cookie: future=alive; "
                          "Expires=Tue, 09 Jun 2099 10:18:14 GMT; Path=/"),
    };
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    const auto result = makeClient().get(makeRequest(server.url(QStringLiteral("/cookies"))));
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));

    const auto cookies = result.cookieDelta().cookies();
    QCOMPARE(cookies.size(), 1);
    QCOMPARE(cookies.constFirst().name(), QByteArrayLiteral("future"));
    QVERIFY(cookies.constFirst().expirationDate().isValid());
    QVERIFY(cookies.constFirst().expirationDate() > QDateTime::currentDateTimeUtc());
}

void tst_QCBlockingNetworkClient::downloadToDeviceWritesLargeResponse()
{
    UploadEchoServer::ResponsePlan plan;
    plan.body = QByteArray(64 * 1024, 'x');
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    QTemporaryFile output;
    QVERIFY(output.open());

    QCBlockingRequestOptions requestOptions;
    requestOptions.setMaxInMemoryBodyBytes(4);
    const auto result = makeClient().downloadToDevice(makeRequest(
                                                          server.url(QStringLiteral("/download"))),
                                                      &output,
                                                      requestOptions);

    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(result.statusCode(), 200);
    QVERIFY(result.body().isEmpty());
    QCOMPARE(result.bytesReceived(), qint64(plan.body.size()));
    QCOMPARE(output.size(), qint64(plan.body.size()));
    QVERIFY(output.seek(0));
    QCOMPARE(output.readAll(), plan.body);
}

void tst_QCBlockingNetworkClient::downloadToDeviceCompletesShortWrites()
{
    UploadEchoServer::ResponsePlan plan;
    plan.body = QByteArray(16 * 1024, 's');
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    ShortWriteDevice output(7);
    QVERIFY(output.open(QIODevice::WriteOnly));

    const auto result = makeClient().downloadToDevice(makeRequest(server.url(
                                                          QStringLiteral("/short-write"))),
                                                      &output);

    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(result.bytesReceived(), qint64(plan.body.size()));
    QCOMPARE(output.data(), plan.body);
}

void tst_QCBlockingNetworkClient::downloadToDeviceRejectsZeroProgressWrite()
{
    UploadEchoServer::ResponsePlan plan;
    plan.body = QByteArrayLiteral("zero-progress");
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    ZeroWriteDevice output;
    QVERIFY(output.open(QIODevice::WriteOnly));

    const auto result = makeClient().downloadToDevice(makeRequest(server.url(
                                                          QStringLiteral("/zero-write"))),
                                                      &output);

    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::OutputDeviceError);
    QCOMPARE(result.diagnosticCurlCode(), int(CURLE_WRITE_ERROR));
    QVERIFY2(result.errorMessage().contains(QStringLiteral("no progress")),
             qPrintable(result.errorMessage()));
}

void tst_QCBlockingNetworkClient::downloadToDevicePreservesNegativeWriteDiagnostic()
{
    UploadEchoServer::ResponsePlan plan;
    plan.body = QByteArrayLiteral("write-failure");
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    FailingWriteDevice output;
    QVERIFY(output.open(QIODevice::WriteOnly));

    const auto result = makeClient().downloadToDevice(makeRequest(server.url(
                                                          QStringLiteral("/negative-write"))),
                                                      &output);

    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::OutputDeviceError);
    QCOMPARE(result.diagnosticCurlCode(), int(CURLE_WRITE_ERROR));
    QVERIFY2(result.errorMessage().contains(QStringLiteral("synthetic output failure")),
             qPrintable(result.errorMessage()));
}

void tst_QCBlockingNetworkClient::downloadToDeviceRejectsInvalidOutput_data()
{
    QTest::addColumn<bool>("useNullDevice");
    QTest::addColumn<bool>("openDevice");
    QTest::addColumn<int>("openMode");
    QTest::addColumn<QString>("messageNeedle");

    QTest::newRow("null") << true << false << int(QIODevice::NotOpen)
                          << QStringLiteral("must not be null");
    QTest::newRow("unopened") << false << false << int(QIODevice::NotOpen)
                              << QStringLiteral("open and writable");
    QTest::newRow("read-only") << false << true << int(QIODevice::ReadOnly)
                               << QStringLiteral("open and writable");
}

void tst_QCBlockingNetworkClient::downloadToDeviceRejectsInvalidOutput()
{
    QFETCH(bool, useNullDevice);
    QFETCH(bool, openDevice);
    QFETCH(int, openMode);
    QFETCH(QString, messageNeedle);

    QBuffer output;
    if (openDevice) {
        QVERIFY(output.open(QIODevice::OpenMode(openMode)));
    }

    const auto result = makeClient().downloadToDevice(makeRequest(QUrl(QStringLiteral(
                                                          "http://127.0.0.1:1/download"))),
                                                      useNullDevice ? nullptr : &output);
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::OutputDeviceError);
    QVERIFY2(result.errorMessage().contains(messageNeedle), qPrintable(result.errorMessage()));
}

void tst_QCBlockingNetworkClient::customRequestRejectsInvalidMethod_data()
{
    QTest::addColumn<QByteArray>("method");

    QTest::newRow("empty") << QByteArray();
    QTest::newRow("space") << QByteArrayLiteral("DE LETE");
    QTest::newRow("tab") << QByteArrayLiteral("DE\tLETE");
    QTest::newRow("crlf") << QByteArray("DELETE\r\nInjected: yes");
    QTest::newRow("separator") << QByteArrayLiteral("BAD/VERB");
}

void tst_QCBlockingNetworkClient::customRequestRejectsInvalidMethod()
{
    QFETCH(QByteArray, method);

    const auto result = makeClient().sendCustomRequest(makeRequest(QUrl(QStringLiteral(
                                                           "http://127.0.0.1:1/custom"))),
                                                       method,
                                                       QByteArrayLiteral("payload"));

    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::InvalidRequest);
    QVERIFY2(result.errorMessage().contains(QStringLiteral("HTTP method token")),
             qPrintable(result.errorMessage()));
}

void tst_QCBlockingNetworkClient::customDeleteWithBodySendsExplicitMethod()
{
    UploadEchoServer server;
    QVERIFY(server.start());

    const QByteArray payload = QByteArrayLiteral("custom delete body");
    const auto result = makeClient().sendCustomRequest(makeRequest(server.url(
                                                           QStringLiteral("/custom-delete"))),
                                                       QByteArrayLiteral("delete"),
                                                       payload);

    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(result.statusCode(), 200);
    QCOMPARE(result.body(), payload);
    QCOMPARE(server.lastRequest().method, QByteArrayLiteral("delete"));
    QCOMPARE(server.lastRequest().body, payload);
}

QTEST_MAIN(tst_QCBlockingNetworkClient)
#include "tst_QCBlockingNetworkClient.moc"
