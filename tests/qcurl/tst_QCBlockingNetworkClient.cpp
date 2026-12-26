/**
 * @file
 * @brief Blocking Extras 同步客户端 raw QIODevice 上传合同测试。
 */

#include "QCBlockingCookieStore.h"
#include "QCBlockingNetworkClient.h"
#include "QCNetworkError.h"
#include "QCNetworkRequest.h"
#include "private/QCBlockingRequestBody_p.h"
#include "qcblocking_upload_echo_server.h"
#include "qcurl_http_script_server.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryFile>
#include <QThread>
#include <QtTest/QtTest>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <future>
#include <utility>

using namespace QCurl;

namespace {

enum class UploadFailure {
    Read,
    NotReady,
    SizeChange,
    PrematureEnd,
    Seek,
};

class FailingUploadDevice final : public QIODevice
{
    Q_OBJECT

public:
    explicit FailingUploadDevice(UploadFailure failure)
        : m_failure(failure)
    {}

    qint64 size() const override { return 128 * 1024 + (m_sizeChanged ? 1 : 0); }
    bool atEnd() const override
    {
        return m_failure == UploadFailure::PrematureEnd || QIODevice::atEnd();
    }
    bool seek(qint64 position) override
    {
        return m_failure != UploadFailure::Seek && QIODevice::seek(position);
    }

protected:
    qint64 readData(char *data, qint64 maxSize) override
    {
        if (m_failure == UploadFailure::Read) {
            setErrorString(QStringLiteral("输入读取失败"));
            return -1;
        }
        if (m_failure == UploadFailure::NotReady || m_failure == UploadFailure::PrematureEnd) {
            return 0;
        }
        const qint64 amount = qMin<qint64>(maxSize, 4096);
        std::memset(data, 'x', static_cast<size_t>(amount));
        m_sizeChanged = m_failure == UploadFailure::SizeChange;
        return amount;
    }

    qint64 writeData(const char *, qint64) override { return -1; }

private:
    Q_DISABLE_COPY_MOVE(FailingUploadDevice)

    UploadFailure m_failure;
    bool m_sizeChanged = false;
};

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
        setErrorString(QStringLiteral("synthetic output failure: 输出写入失败"));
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
    void postSequentialDeviceWithoutSize();
    void postSequentialRedirectRejectsReplay();
    void bytesReceivedUsesCompressedTransferSize();
    void putDeviceWithInferredSeekableSize();
    void uploadReadFailures_data();
    void uploadReadFailures();
    void requestBodyReadFailures_data();
    void requestBodyReadFailures();
    void requestBodySeekFailures_data();
    void requestBodySeekFailures();
    void appliesCookieSnapshotAndReturnsCookieDelta_data();
    void appliesCookieSnapshotAndReturnsCookieDelta();
    void downloadUsesCookieSnapshot_data();
    void downloadUsesCookieSnapshot();
    void streamPostRedirect_data();
    void streamPostRedirect();
    void finalResponseHeaders_data();
    void finalResponseHeaders();
    void trailerDoesNotBecomeBlockingHeader();
    void syntheticResultsHaveNoNativeCode_data();
    void syntheticResultsHaveNoNativeCode();
    void httpStatusMapping_data();
    void httpStatusMapping();
    void rejectsInvalidDevice_data();
    void rejectsInvalidDevice();
    void rejectsCrossThreadDevice();
    void rejectsSequentialNonPostDeviceWithoutExplicitSize();
    void getRejectsBodyOverMemoryLimit_data();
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

void tst_QCBlockingNetworkClient::postSequentialDeviceWithoutSize()
{
    UploadEchoServer server;
    QVERIFY(server.start());
    const QByteArray payload(4096, 'p');
    const QUrl url = server.url(QStringLiteral("/unknown-length-post"));
    auto pending   = std::async(std::launch::async, [url, payload]() {
        SequentialDevice source(payload);
        source.open(QIODevice::ReadOnly);
        return makeClient().post(makeRequest(url), &source);
    });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(result.statusCode(), 200);
    const auto received = server.lastRequest();
    QCOMPARE(result.body().size(), payload.size());
    QCOMPARE(result.body(), payload);
    QCOMPARE(received.method, QByteArrayLiteral("POST"));
    QCOMPARE(received.body, payload);
    QVERIFY(std::none_of(received.headers.cbegin(), received.headers.cend(), [](const auto &header) {
        return header.first.compare(QByteArrayLiteral("Content-Length"), Qt::CaseInsensitive) == 0;
    }));
    QVERIFY(std::any_of(received.headers.cbegin(), received.headers.cend(), [](const auto &header) {
        return header.first.compare(QByteArrayLiteral("Transfer-Encoding"), Qt::CaseInsensitive)
                   == 0
               && header.second.compare(QByteArrayLiteral("chunked"), Qt::CaseInsensitive) == 0;
    }));
}

void tst_QCBlockingNetworkClient::postSequentialRedirectRejectsReplay()
{
    HttpScriptServer target({HttpScriptServer::response(200, QByteArrayLiteral("should-not-run"))});
    QVERIFY(target.start());
    UploadEchoServer::ResponsePlan plan;
    plan.statusLine = QByteArrayLiteral("HTTP/1.1 307 Temporary Redirect");
    plan.body       = QByteArrayLiteral("redirect");
    plan.extraHeaders.append("Location: " + target.url().toEncoded());
    UploadEchoServer origin(plan);
    QVERIFY(origin.start());

    const QByteArray payload(4096, 'r');
    auto request = makeRequest(origin.url(QStringLiteral("/redirect")));
    request.setFollowLocation(true);
    request.setTimeout(std::chrono::milliseconds(2000));
    auto pending = std::async(std::launch::async, [request, payload]() {
        SequentialDevice source(payload);
        source.open(QIODevice::ReadOnly);
        return makeClient().post(request, &source);
    });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::ReplayNotSupported);
    QCOMPARE(result.statusCode(), 307);
    QCOMPARE(result.diagnosticCurlCode(), 65);
    QCOMPARE(origin.requestCount(), 1);
    const auto received = origin.lastRequest();
    QCOMPARE(received.method, QByteArrayLiteral("POST"));
    QCOMPARE(received.path, QByteArrayLiteral("/redirect"));
    QCOMPARE(received.body.size(), 4096);
    QCOMPARE(received.body, payload);
    QVERIFY(target.requests().isEmpty());
}

void tst_QCBlockingNetworkClient::bytesReceivedUsesCompressedTransferSize()
{
    const QByteArray compressed = QByteArray::fromHex(
        "1f8b08000000000002ffedc181000000008020d6fd2516a90a0000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000006aff"
        "9120c300000100");
    UploadEchoServer::ResponsePlan plan;
    plan.body = compressed;
    plan.extraHeaders.append(QByteArrayLiteral("Content-Encoding: gzip"));
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    auto request = makeRequest(server.url(QStringLiteral("/gzip")));
    request.setAutoDecompressionEnabled(true);
    request.setAcceptedEncodings({QStringLiteral("gzip")});
    const auto result = makeClient().get(request);
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(result.body(), QByteArray(65536, 'a'));
    QCOMPARE(result.bytesReceived(), static_cast<qint64>(compressed.size()));
    QCOMPARE(result.bytesReceived(), 97);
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

void tst_QCBlockingNetworkClient::uploadReadFailures_data()
{
    QTest::addColumn<int>("failure");
    QTest::newRow("read-error") << static_cast<int>(UploadFailure::Read);
    QTest::newRow("not-ready") << static_cast<int>(UploadFailure::NotReady);
    QTest::newRow("size-change") << static_cast<int>(UploadFailure::SizeChange);
    QTest::newRow("premature-end") << static_cast<int>(UploadFailure::PrematureEnd);
}

void tst_QCBlockingNetworkClient::uploadReadFailures()
{
    QFETCH(int, failure);
    HttpScriptServer server({HttpScriptServer::response(200, "ok")});
    QVERIFY(server.start());
    auto request = makeRequest(server.url());
    request.setTimeout(std::chrono::milliseconds(2000));
    auto pending = std::async(std::launch::async, [request, failure] {
        FailingUploadDevice device(static_cast<UploadFailure>(failure));
        if (!device.open(QIODevice::ReadOnly | QIODevice::Unbuffered)) {
            return QCBlockingNetworkResult::failure(NetworkError::Unknown,
                                                    QStringLiteral("测试设备打开失败"));
        }
        return QCBlockingNetworkClient().post(request, &device);
    });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::InputDeviceError);
    QVERIFY(result.diagnosticCurlCode() != static_cast<int>(CURLE_OK));
    QVERIFY(!result.errorMessage().isEmpty());
    if (static_cast<UploadFailure>(failure) == UploadFailure::Read) {
        QCOMPARE(result.errorMessage(),
                 QStringLiteral("Blocking Extras raw body device read failed during upload"));
    }
}

void tst_QCBlockingNetworkClient::requestBodyReadFailures_data()
{
    QTest::addColumn<QByteArray>("scenario");
    for (const auto *scenario : {"null-state",
                                 "null-buffer",
                                 "missing-bytes",
                                 "missing-device",
                                 "read-error",
                                 "not-ready",
                                 "size-change",
                                 "premature-end"}) {
        QTest::newRow(scenario) << QByteArray(scenario);
    }
}

void tst_QCBlockingNetworkClient::requestBodyReadFailures()
{
    QFETCH(QByteArray, scenario);
    const auto failure = scenario == "not-ready"       ? UploadFailure::NotReady
                         : scenario == "size-change"   ? UploadFailure::SizeChange
                         : scenario == "premature-end" ? UploadFailure::PrematureEnd
                                                       : UploadFailure::Read;
    FailingUploadDevice device(failure);
    QVERIFY(device.open(QIODevice::ReadOnly | QIODevice::Unbuffered));
    Internal::QCBlockingRequestBodyReadState state;
    state.body = Internal::makeBlockingDeviceBody(&device, device.size(), false);
    if (scenario == "missing-bytes") {
        state.body.kind = Internal::QCBlockingRequestBody::Kind::Bytes;
    } else if (scenario == "missing-device") {
        state.body.device = nullptr;
    }
    char buffer[8] = {};
    if (scenario == "size-change") {
        QCOMPARE(Internal::readBlockingRequestBodyCallback(buffer, 1, sizeof(buffer), &state),
                 sizeof(buffer));
        QCOMPARE(state.failureError, NetworkError::NoError);
    }
    const auto oldOffset = state.offset;
    const auto result
        = Internal::readBlockingRequestBodyCallback(scenario == "null-buffer" ? nullptr : buffer,
                                                    1,
                                                    sizeof(buffer),
                                                    scenario == "null-state" ? nullptr : &state);
    QCOMPARE(result, static_cast<size_t>(CURL_READFUNC_ABORT));
    if (scenario != "null-state") {
        QCOMPARE(state.failureError, NetworkError::InputDeviceError);
        QVERIFY(!state.failureMessage.isEmpty());
    }
    QCOMPARE(state.offset, oldOffset);
}

void tst_QCBlockingNetworkClient::requestBodySeekFailures_data()
{
    QTest::addColumn<QByteArray>("scenario");
    QTest::addColumn<int>("expected");
    for (const auto *scenario : {"null-state",
                                 "bytes-negative",
                                 "bytes-past-end",
                                 "bytes-origin",
                                 "device-negative",
                                 "device-past-end",
                                 "device-origin",
                                 "seek-fails"}) {
        QTest::newRow(scenario) << QByteArray(scenario) << CURL_SEEKFUNC_FAIL;
    }
    QTest::newRow("missing-device") << QByteArray("missing-device") << CURL_SEEKFUNC_CANTSEEK;
    QTest::newRow("sequential-device") << QByteArray("sequential-device") << CURL_SEEKFUNC_CANTSEEK;
}

void tst_QCBlockingNetworkClient::requestBodySeekFailures()
{
    QFETCH(QByteArray, scenario);
    QFETCH(int, expected);
    FailingUploadDevice device(UploadFailure::Seek);
    QVERIFY(device.open(QIODevice::ReadOnly));
    const QByteArray bytes("payload");
    Internal::QCBlockingRequestBodyReadState state;
    state.body   = scenario.startsWith("bytes-")
                       ? Internal::makeBlockingBytesBody(bytes)
                       : Internal::makeBlockingDeviceBody(&device, bytes.size(), true);
    state.offset = 1;
    if (scenario == "missing-device") {
        state.body.device = nullptr;
    } else if (scenario == "sequential-device") {
        state.body.seekable = false;
    }
    const curl_off_t offset = scenario.endsWith("negative")   ? -1
                              : scenario.endsWith("past-end") ? bytes.size() + 1
                                                              : 0;
    const int origin        = scenario.endsWith("origin") ? -1 : SEEK_SET;
    QCOMPARE(Internal::seekBlockingRequestBodyCallback(scenario == "null-state" ? nullptr : &state,
                                                       offset,
                                                       origin),
             expected);
    if (scenario != "null-state") {
        QCOMPARE(state.failureError, NetworkError::ReplayNotSupported);
        QVERIFY(!state.failureMessage.isEmpty());
    }
    QCOMPARE(state.offset, qint64(1));
}

void tst_QCBlockingNetworkClient::appliesCookieSnapshotAndReturnsCookieDelta_data()
{
    QTest::addColumn<bool>("clearCopies");
    QTest::newRow("shared-write") << false;
    QTest::newRow("shared-clear") << true;
}

void tst_QCBlockingNetworkClient::appliesCookieSnapshotAndReturnsCookieDelta()
{
    QFETCH(bool, clearCopies);
    UploadEchoServer server;
    QVERIFY(server.start(3));

    QCCookieSnapshot snapshot({QCCookie("session", "input")});
    QCBlockingRequestOptions requestOptions;
    requestOptions.setCookieSnapshot(snapshot);
    const QList<QCCookie> replacement = clearCopies ? QList<QCCookie>{}
                                                    : QList<QCCookie>{QCCookie("other", "changed")};
    snapshot.setCookies(replacement);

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

    auto deltaCopy = result.cookieDelta();
    deltaCopy.setCookies(replacement);
    requestOptions.setCookieSnapshot(QCCookieSnapshot(result.cookieDelta().cookies()));
    const auto replay = makeClient().get(makeRequest(server.url(QStringLiteral("/cookies"))),
                                         requestOptions);
    QVERIFY2(replay.isSuccess(), qPrintable(replay.errorMessage()));
    QCOMPARE(server.lastRequest().cookie, QByteArrayLiteral("session=updated"));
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
    request.setFollowLocation(true);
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

void tst_QCBlockingNetworkClient::trailerDoesNotBecomeBlockingHeader()
{
    HttpScriptServer::Response response;
    response.headers = QByteArrayLiteral("HTTP/1.1 200 Test\r\n"
                                         "X-Scope: initial\r\n"
                                         "Transfer-Encoding: chunked\r\n"
                                         "Trailer: X-Scope, X-End\r\n"
                                         "Connection: close\r\n\r\n");
    response.body = QByteArrayLiteral("3\r\nabc\r\n0\r\nX-Scope: trailer\r\nX-End: tail\r\n\r\n");
    HttpScriptServer server({response});
    QVERIFY(server.start());

    auto request = makeRequest(server.url());
    request.setTimeout(std::chrono::milliseconds(3000));
    auto pending = std::async(std::launch::async,
                              [request] { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));
    QCOMPARE(result.body(), QByteArrayLiteral("abc"));
    QCOMPARE(result.rawHeaders().value(QByteArrayLiteral("X-Scope")), QByteArrayLiteral("initial"));
    QVERIFY(!result.rawHeaders().contains(QByteArrayLiteral("X-End")));
}

void tst_QCBlockingNetworkClient::syntheticResultsHaveNoNativeCode_data()
{
    QTest::addColumn<QCBlockingNetworkResult>("result");
    QTest::newRow("default") << QCBlockingNetworkResult();
    QTest::newRow("success") << QCBlockingNetworkResult::success(200, "ok");
    QTest::newRow("success-headers")
        << QCBlockingNetworkResult::success(200, "ok", {{"X-Test", "synthetic"}});
    QTest::newRow("success-cookies")
        << QCBlockingNetworkResult::success(200, "ok", {}, QCCookieDelta());
    QTest::newRow("success-received")
        << QCBlockingNetworkResult::success(200, "ok", {}, QCCookieDelta(), 2);
    QTest::newRow("failure") << QCBlockingNetworkResult::failure(NetworkError::InvalidRequest,
                                                                 QStringLiteral("本地校验"));
    QTest::newRow("failure-response")
        << QCBlockingNetworkResult::failure(NetworkError::HttpNotFound,
                                            QStringLiteral("人工响应"),
                                            404,
                                            "missing",
                                            {{"X-Test", "synthetic"}},
                                            7);
}

void tst_QCBlockingNetworkClient::syntheticResultsHaveNoNativeCode()
{
    QFETCH(QCBlockingNetworkResult, result);
    const std::optional<int> code = result.diagnosticCurlCode();
    QVERIFY(!code.has_value());
}

void tst_QCBlockingNetworkClient::httpStatusMapping_data()
{
    QTest::addColumn<int>("status");
    QTest::addColumn<bool>("truncated");
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<NetworkError>("expected");
    QTest::addColumn<int>("expectedCurlCode");
    QTest::newRow("success") << 200 << false << QByteArrayLiteral("body") << NetworkError::NoError
                             << int(CURLE_OK);
    QTest::newRow("complete-not-found") << 404 << false << QByteArray("not\0found", 9)
                                        << NetworkError::HttpNotFound << int(CURLE_OK);
    QTest::newRow("last-server-error") << 599 << false << QByteArrayLiteral("body")
                                       << static_cast<NetworkError>(599) << int(CURLE_OK);
    QTest::newRow("out-of-range") << 600 << false << QByteArrayLiteral("body")
                                  << NetworkError::Unknown << int(CURLE_OK);
    QTest::newRow("truncated") << 200 << true << QByteArrayLiteral("body")
                               << fromCurlCode(CURLE_PARTIAL_FILE) << int(CURLE_PARTIAL_FILE);
}

void tst_QCBlockingNetworkClient::httpStatusMapping()
{
    QFETCH(int, status);
    QFETCH(bool, truncated);
    QFETCH(QByteArray, body);
    QFETCH(NetworkError, expected);
    QFETCH(int, expectedCurlCode);
    auto response = HttpScriptServer::response(status, body, "X-Result: captured\r\n");
    if (truncated) {
        response.body.chop(1);
    }
    const QByteArray expectedBody = response.body;
    HttpScriptServer server({response});
    QVERIFY(server.start());
    auto request = makeRequest(server.url());
    request.setTimeout(std::chrono::milliseconds(3000));
    auto pending = std::async(std::launch::async,
                              [request] { return QCBlockingNetworkClient().get(request); });
    QTRY_VERIFY(pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    const auto result = pending.get();
    QCOMPARE(result.statusCode(), status);
    QCOMPARE(result.error(), expected);
    QCOMPARE(result.isSuccess(), status == 200 && !truncated);
    QCOMPARE(result.body(), expectedBody);
    QCOMPARE(result.bytesReceived(), qint64(expectedBody.size()));
    QCOMPARE(result.rawHeaders().value(QByteArrayLiteral("X-Result")),
             QByteArrayLiteral("captured"));
    QCOMPARE(result.diagnosticCurlCode(), expectedCurlCode);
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
    QVERIFY(device.moveToThread(&worker));
    connect(&worker, &QThread::finished, &device, [&device, mainThread] {
        device.moveToThread(mainThread);
    });
    worker.start();
    const auto shutdown = qScopeGuard([&] {
        worker.quit();
        if (!worker.wait(30000)) {
            worker.wait();
            QFAIL("阻塞设备测试线程未按时退出");
        }
        QCOMPARE(device.thread(), mainThread);
    });

    const auto result = makeClient().put(makeRequest(
                                             QUrl(QStringLiteral("http://127.0.0.1:1/put"))),
                                         &device,
                                         qint64(4));
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::InputDeviceError);
    QVERIFY(result.errorMessage().contains(QStringLiteral("calling thread")));

}

void tst_QCBlockingNetworkClient::rejectsSequentialNonPostDeviceWithoutExplicitSize()
{
    SequentialDevice device(QByteArrayLiteral("body"));
    QVERIFY(device.open(QIODevice::ReadOnly));

    const auto result = makeClient().put(makeRequest(
                                             QUrl(QStringLiteral("http://127.0.0.1:1/put"))),
                                         &device);
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::ReplayNotSupported);
    QVERIFY(result.errorMessage().contains(QStringLiteral("requires explicit size")));
}

void tst_QCBlockingNetworkClient::getRejectsBodyOverMemoryLimit_data()
{
    QTest::addColumn<QString>("state");
    QTest::newRow("lazy-copy") << QStringLiteral("lazy");
    QTest::newRow("shared-copy") << QStringLiteral("shared");
    QTest::newRow("moved-from") << QStringLiteral("moved");
}

void tst_QCBlockingNetworkClient::getRejectsBodyOverMemoryLimit()
{
    QFETCH(QString, state);
    UploadEchoServer::ResponsePlan plan;
    plan.body = QByteArrayLiteral("larger-than-limit");
    UploadEchoServer server(plan);
    QVERIFY(server.start(2));

    QCBlockingRequestOptions requestOptions;
    if (state != QStringLiteral("lazy")) {
        requestOptions.setMaxInMemoryBodyBytes(128);
    }
    const auto original = state == QStringLiteral("moved")
                              ? QCBlockingRequestOptions(std::move(requestOptions))
                              : requestOptions;
    requestOptions.setMaxInMemoryBodyBytes(4);

    const auto result = makeClient().get(makeRequest(server.url(QStringLiteral("/large"))),
                                         requestOptions);
    QVERIFY(!result.isSuccess());
    QCOMPARE(result.error(), NetworkError::BodyTooLarge);
    QVERIFY(result.errorMessage().contains(QStringLiteral("maxInMemoryBodyBytes")));

    const auto unchanged = makeClient().get(makeRequest(server.url(QStringLiteral("/original"))),
                                            original);
    QVERIFY2(unchanged.isSuccess(), qPrintable(unchanged.errorMessage()));
    QCOMPARE(unchanged.body(), plan.body);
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
        QByteArrayLiteral("Set-Cookie: name = value ; Path=/"),
    };
    UploadEchoServer server(plan);
    QVERIFY(server.start());

    const auto result = makeClient().get(makeRequest(server.url(QStringLiteral("/cookies"))));
    QVERIFY2(result.isSuccess(), qPrintable(result.errorMessage()));

    const auto cookies = result.cookieDelta().cookies();
    QCOMPARE(cookies.size(), 3);
    QCOMPARE(cookies.at(0).name(), QByteArrayLiteral("maxage-first"));
    QVERIFY(cookies.at(0).expirationDate().isValid());
    QVERIFY(cookies.at(0).expirationDate() <= QDateTime::currentDateTimeUtc());
    QCOMPARE(cookies.at(1).name(), QByteArrayLiteral("expires-first"));
    QVERIFY(cookies.at(1).expirationDate().isValid());
    QVERIFY(cookies.at(1).expirationDate() <= QDateTime::currentDateTimeUtc());
    QCOMPARE(cookies.at(2).name(), QByteArrayLiteral("name"));
    QCOMPARE(cookies.at(2).value(), QByteArrayLiteral("value"));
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
    QCOMPARE(result.errorMessage(),
             QStringLiteral("Blocking Extras output device write failed: "
                            "synthetic output failure: 输出写入失败"));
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
