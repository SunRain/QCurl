#include <QBuffer>
#include <QCBlockingNetworkClient.h>
#include <QCBlockingNetworkResult.h>
#include <QCNetworkRequest.h>
#include <QCoreApplication>
#include <QFile>
#include <QHostAddress>
#include <QSemaphore>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QUrl>

#include <memory>
#include <optional>

int runBlockingValueSemanticsProbe(const QCurl::QCBlockingNetworkResult &success,
                                   const QCurl::QCBlockingNetworkResult &failure);

namespace {

struct ProgressProbe
{
    int calls = 0;
};

bool recordProgress(const QCurl::QCTransferProgress &, void *userData)
{
    auto *probe = static_cast<ProgressProbe *>(userData);
    if (!probe) {
        return false;
    }

    ++probe->calls;
    return true;
}

QByteArray httpResponse(int statusCode, const QByteArray &reason, const QByteArray &body)
{
    QByteArray response = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(statusCode)
                          + QByteArrayLiteral(" ") + reason
                          + QByteArrayLiteral("\r\nContent-Length: ")
                          + QByteArray::number(body.size())
                          + QByteArrayLiteral("\r\nX-Result: captured\r\n"
                                              "Connection: close\r\n\r\n");
    response += body;
    return response;
}

void serveHttpResponse(QSemaphore &listening,
                       quint16 &port,
                       const QByteArray &response,
                       bool sendResponse)
{
    QTcpServer server;
    if (!server.listen(QHostAddress::LocalHost, 0)) {
        listening.release();
        return;
    }

    port = server.serverPort();
    listening.release();
    // 接受连接的守护期限长于客户端总超时，避免监听后的短暂调度延迟误报失败。
    if (!server.waitForNewConnection(10000)) {
        return;
    }

    auto *socket = server.nextPendingConnection();
    if (!socket || (!socket->waitForReadyRead(3000) && socket->bytesAvailable() == 0)) {
        return;
    }
    socket->readAll();

    if (sendResponse && socket->write(response) != response.size()) {
        socket->abort();
        return;
    }

    socket->disconnectFromHost();
    if (socket->state() != QAbstractSocket::UnconnectedState) {
        socket->waitForDisconnected(3000);
    }
}

bool blockingHttpResult(const QCurl::QCBlockingNetworkClient &client,
                        const QCurl::QCBlockingRequestOptions &options,
                        const QByteArray &response,
                        bool sendResponse,
                        QCurl::QCBlockingNetworkResult *result)
{
    if (!result) {
        return false;
    }

    QSemaphore listening;
    quint16 port            = 0;
    const auto serverThread = std::unique_ptr<QThread>(
        QThread::create([&listening, &port, response, sendResponse]() {
            serveHttpResponse(listening, port, response, sendResponse);
        }));
    serverThread->start();
    listening.acquire();

    if (port == 0) {
        serverThread->wait();
        return false;
    }

    QCurl::QCNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:%1/result").arg(port)));
    request.setTimeout(std::chrono::milliseconds{3000});
    *result = client.get(request, options);
    return serverThread->wait();
}

int syntheticResultContract()
{
    const auto success
        = QCurl::QCBlockingNetworkResult::success(200,
                                                  QByteArrayLiteral("ok"),
                                                  {{QByteArrayLiteral("content-type"),
                                                    QByteArrayLiteral("text/plain")}});
    if (!success.isSuccess() || success.statusCode() != 200
        || success.body() != QByteArrayLiteral("ok") || success.headers().size() != 1
        || success.rawHeaders().value(QByteArrayLiteral("content-type"))
               != QByteArrayLiteral("text/plain")
        || success.headers().constFirst().first != QByteArrayLiteral("content-type")
        || success.bytesReceived() != 2) {
        return 1;
    }
    return success.diagnosticCurlCode().has_value() ? 7 : 0;
}

int requestOptionsContract(QCurl::QCBlockingRequestOptions &requestOptions, ProgressProbe &probe)
{
    requestOptions.setMaxInMemoryBodyBytes(4096);
    if (requestOptions.maxInMemoryBodyBytes() != 4096) {
        return 8;
    }
    requestOptions.setProgressCallback(recordProgress, &probe);
    if (requestOptions.progressCallback() == nullptr
        || requestOptions.progressCallbackUserData() != &probe) {
        return 12;
    }
    QCurl::QCTransferProgress progress(10, 100, 4, 16);
    return progress.bytesReceived() == 10 && progress.bytesTotal() == 100
                   && progress.bytesSent() == 4 && progress.uploadTotal() == 16
               ? 0
               : 9;
}

bool httpResultMatches(const QCurl::QCBlockingNetworkResult &result,
                       QCurl::NetworkError error,
                       int statusCode,
                       const QByteArray &body)
{
    return result.error() == error && result.isSuccess() == (error == QCurl::NetworkError::NoError)
           && result.statusCode() == statusCode && result.body() == body
           && result.rawHeaders().value(QByteArrayLiteral("X-Result"))
                  == QByteArrayLiteral("captured")
           && result.bytesReceived() == body.size()
           && result.diagnosticCurlCode() == std::optional<int>{0};
}

int executedResultsContract(const QCurl::QCBlockingNetworkClient &client,
                            const QCurl::QCBlockingRequestOptions &requestOptions)
{
    QCurl::QCBlockingNetworkResult httpFailure;
    const QByteArray failureBody("not\0found", 9);
    if (!blockingHttpResult(client,
                            requestOptions,
                            httpResponse(404, QByteArrayLiteral("Not Found"), failureBody),
                            true,
                            &httpFailure)
        || !httpResultMatches(httpFailure, QCurl::NetworkError::HttpNotFound, 404, failureBody)) {
        return 14;
    }

    QCurl::QCBlockingNetworkResult httpSuccess;
    const QByteArray successBody = QByteArrayLiteral("real-ok");
    if (!blockingHttpResult(client,
                            requestOptions,
                            httpResponse(200, QByteArrayLiteral("OK"), successBody),
                            true,
                            &httpSuccess)
        || !httpResultMatches(httpSuccess, QCurl::NetworkError::NoError, 200, successBody)) {
        return 15;
    }

    QCurl::QCBlockingNetworkResult transportFailure;
    if (!blockingHttpResult(client, requestOptions, QByteArray(), false, &transportFailure)
        || transportFailure.isSuccess() || transportFailure.statusCode() != 0
        || transportFailure.error() != QCurl::fromCurlCode(52)
        || transportFailure.diagnosticCurlCode() != std::optional<int>{52}) {
        return 16;
    }
    return runBlockingValueSemanticsProbe(httpSuccess, transportFailure);
}

void instantiateDeviceUploadOverloads()
{
    static_cast<void>(
        static_cast<QCurl::QCBlockingNetworkResult (
            QCurl::QCBlockingNetworkClient::*)(const QCurl::QCNetworkRequest &,
                                               QIODevice *,
                                               std::optional<qint64>,
                                               const QCurl::QCBlockingRequestOptions &) const>(
            &QCurl::QCBlockingNetworkClient::post));
    static_cast<void>(
        static_cast<QCurl::QCBlockingNetworkResult (
            QCurl::QCBlockingNetworkClient::*)(const QCurl::QCNetworkRequest &,
                                               QIODevice *,
                                               std::optional<qint64>,
                                               const QCurl::QCBlockingRequestOptions &) const>(
            &QCurl::QCBlockingNetworkClient::put));
}

int unsupportedRequestsContract(const QCurl::QCBlockingNetworkClient &client,
                                const QCurl::QCBlockingRequestOptions &requestOptions)
{
    QCurl::QCNetworkRequest request(QUrl(QStringLiteral("ftp://example.invalid")));
    const auto result       = client.get(request, requestOptions);
    const auto deleteResult = client.deleteResource(request, requestOptions);
    const auto postResult   = client.post(request, QByteArrayLiteral("payload"), requestOptions);
    const auto putResult    = client.put(request, QByteArrayLiteral("payload"), requestOptions);
    const auto patchResult  = client.patch(request, QByteArrayLiteral("payload"), requestOptions);
    const auto customDeleteResult = client.sendCustomRequest(request,
                                                             QByteArrayLiteral("DELETE"),
                                                             QByteArrayLiteral("payload"),
                                                             requestOptions);
    QBuffer body;
    body.setData(QByteArrayLiteral("body"));
    if (!body.open(QIODevice::ReadOnly)) {
        return 5;
    }
    instantiateDeviceUploadOverloads();
    const auto uploadResult = client.post(request, &body, qint64(4));
    QBuffer output;
    if (!output.open(QIODevice::WriteOnly)) {
        return 10;
    }
    const auto downloadResult = client.downloadToDevice(request, &output, requestOptions);

    if (result.isSuccess() || result.error() != QCurl::NetworkError::InvalidRequest
        || result.errorMessage().isEmpty()
        || result.errorMessage().contains(QStringLiteral("not wired"))
        || result.diagnosticCurlCode().has_value()) {
        return 2;
    }
    if (deleteResult.isSuccess() || postResult.isSuccess() || putResult.isSuccess()
        || patchResult.isSuccess() || customDeleteResult.isSuccess()) {
        return 13;
    }
    if (uploadResult.isSuccess() || uploadResult.errorMessage().isEmpty()) {
        return 6;
    }
    return downloadResult.isSuccess() || downloadResult.errorMessage().isEmpty() ? 11 : 0;
}

int applicationThreadContract(QCurl::QCBlockingNetworkClient &client)
{
    client.setOptions(QCurl::QCBlockingNetworkClient::Options{});
    if (client.options().applicationThreadPolicy()
        != QCurl::QCBlockingNetworkClient::ApplicationThreadPolicy::Reject) {
        return 3;
    }
    QCurl::QCNetworkRequest request(QUrl(QStringLiteral("ftp://example.invalid")));
    const auto rejected = client.get(request);
    return rejected.isSuccess()
                   || !rejected.errorMessage().contains(QStringLiteral("application-thread opt-in"))
                   || rejected.diagnosticCurlCode().has_value()
               ? 4
               : 0;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (const int result = syntheticResultContract(); result != 0) {
        return result;
    }
    QCurl::QCBlockingRequestOptions requestOptions;
    ProgressProbe probe;
    if (const int result = requestOptionsContract(requestOptions, probe); result != 0) {
        return result;
    }
    QCurl::QCBlockingNetworkClient::Options options;
    options.setApplicationThreadPolicy(
        QCurl::QCBlockingNetworkClient::ApplicationThreadPolicy::AllowForCliOrTests);
    QCurl::QCBlockingNetworkClient client(options);
    if (const int result = executedResultsContract(client, requestOptions); result != 0) {
        return result;
    }
    if (const int result = unsupportedRequestsContract(client, requestOptions); result != 0) {
        return result;
    }
    return applicationThreadContract(client);
}
