#include "QCNetworkError.h"
#include "private/QCBlockingCurlAdapter_p.h"
#include "private/QCBlockingCurlMethodSetup_p.h"
#include "private/QCBlockingCurlRequestSetup_p.h"
#include "private/QCBlockingHandleBridge_p.h"
#include "private/QCBlockingResponseSink_p.h"
#include "private/QCCurlOptionAdapter_p.h"

#include <QIODevice>

#include <curl/curl.h>
#include <optional>
#include <utility>

namespace QCurl::Internal {
namespace {

int progressCallback(
    void *userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    return invokeBlockingProgress(userdata,
                                  static_cast<qint64>(dltotal),
                                  static_cast<qint64>(dlnow),
                                  static_cast<qint64>(ultotal),
                                  static_cast<qint64>(ulnow));
}

/// 保存一次阻塞请求执行累计的响应数据和 libcurl 结果。
struct BlockingExecution
{
    QByteArray responseBody;
    QCBlockingNetworkResult::HeaderList responseHeaders;
    qint64 bytesReceived = 0;
    long httpStatus      = 0;
    CURLcode code        = CURLE_OK;
};

struct BlockingRequestContext
{
    BlockingRequestContext(RequestPolicy policy,
                           QCBlockingRequestBody body,
                           const QCBlockingRequestOptions &options,
                           QIODevice *output,
                           qint64 abortAfterBytes)
        : responseSink{&execution.responseBody,
                       output,
                       output ? -1 : options.maxInMemoryBodyBytes(),
                       0,
                       abortAfterBytes,
                       QString(),
                       false}
        , headerSink{&execution.responseHeaders, QString()}
        , progressState{options.progressCallback(), options.progressCallbackUserData(), QString()}
        , readState{std::move(body), 0, QString()}
        , downloadOutput(output)
    {
        storage.policy = std::move(policy);
    }

    ~BlockingRequestContext()
    {
        if (requestHeaders) {
            curl_slist_free_all(requestHeaders);
        }
    }

    CURL *handle = nullptr;
    RequestOptionStorage storage;
    curl_slist *requestHeaders = nullptr;
    BlockingExecution execution;
    QCBlockingResponseSink responseSink;
    QCBlockingHeaderSink headerSink;
    QCBlockingProgressState progressState;
    QCBlockingRequestBodyReadState readState;
    QIODevice *downloadOutput = nullptr;

private:
    Q_DISABLE_COPY_MOVE(BlockingRequestContext)
};

QCBlockingNetworkResult finishBlockingResult(const BlockingExecution &execution)
{
    if (execution.httpStatus >= 400) {
        return QCBlockingNetworkResult::failure(fromHttpCode(execution.httpStatus),
                                                QStringLiteral("HTTP error %1")
                                                    .arg(execution.httpStatus),
                                                static_cast<int>(execution.httpStatus),
                                                execution.responseBody,
                                                execution.responseHeaders,
                                                execution.bytesReceived);
    }

    return QCBlockingNetworkResult::success(static_cast<int>(execution.httpStatus),
                                            execution.responseBody,
                                            execution.responseHeaders,
                                            extractCookieDelta(execution.responseHeaders),
                                            execution.bytesReceived);
}

template<typename T>
bool setRequiredOption(BlockingRequestContext *context,
                       QCurl::Internal::CurlOptions::Option option,
                       T value)
{
    const CURLcode code = CurlOptions::setWithTestHook(context->handle, option, value);
    if (code == CURLE_OK) {
        return true;
    }
    context->storage.failureMessage = QStringLiteral("Blocking Extras failed to set %1: %2")
                                          .arg(QString::fromUtf8(option.name))
                                          .arg(QString::fromUtf8(curl_easy_strerror(code)));
    return false;
}

QCBlockingNetworkResult optionFailure(const BlockingRequestContext &context)
{
    return QCBlockingNetworkResult::failure(NetworkError::InvalidRequest,
                                            context.storage.failureMessage);
}

std::optional<QCBlockingNetworkResult> configureRequestAndHeaders(BlockingRequestContext *context,
                                                                  const QCNetworkRequest &request)
{
    if (configureRequestOptions(context->handle, request, &context->storage)
        && appendRequestHeaders(context->handle,
                                request,
                                &context->requestHeaders,
                                context->storage.failureMessage)) {
        return std::nullopt;
    }

    const QString errorMessage = context->storage.failureMessage.isEmpty()
                                     ? QStringLiteral(
                                           "Blocking Extras request option configuration failed")
                                     : context->storage.failureMessage;
    return QCBlockingNetworkResult::failure(context->storage.unsupportedCapability
                                                ? NetworkError::UnsupportedCapability
                                                : NetworkError::InvalidRequest,
                                            errorMessage);
}

std::optional<QCBlockingNetworkResult> configureResponseCallbacks(BlockingRequestContext *context,
                                                                  const QCCookieSnapshot &cookies)
{
    const QByteArray cookieHeader = cookieHeaderValue(cookies);
    if (!cookieHeader.isEmpty()
        && !setRequiredOption(context, QCURL_CURL_OPTION(CURLOPT_COOKIE), cookieHeader.constData())) {
        return optionFailure(*context);
    }

    if (!setRequiredOption(context,
                           QCURL_CURL_OPTION(CURLOPT_WRITEFUNCTION),
                           writeBlockingResponseBody)
        || !setRequiredOption(context, QCURL_CURL_OPTION(CURLOPT_WRITEDATA), &context->responseSink)
        || !setRequiredOption(context,
                              QCURL_CURL_OPTION(CURLOPT_HEADERFUNCTION),
                              writeBlockingResponseHeader)
        || !setRequiredOption(context, QCURL_CURL_OPTION(CURLOPT_HEADERDATA), &context->headerSink)) {
        return optionFailure(*context);
    }
    return std::nullopt;
}

std::optional<QCBlockingNetworkResult> configureProgressCallback(BlockingRequestContext *context)
{
    if (!context->progressState.callback) {
        return std::nullopt;
    }
    if (!setRequiredOption(context, QCURL_CURL_OPTION(CURLOPT_XFERINFOFUNCTION), progressCallback)
        || !setRequiredOption(context,
                              QCURL_CURL_OPTION(CURLOPT_XFERINFODATA),
                              &context->progressState)) {
        return optionFailure(*context);
    }
    if (CurlOptions::setEnabled(context->handle, CURLOPT_NOPROGRESS, false) != CURLE_OK) {
        return QCBlockingNetworkResult::failure(
            NetworkError::InvalidRequest,
            QStringLiteral("Blocking Extras failed to set CURLOPT_NOPROGRESS"));
    }
    return std::nullopt;
}

QCBlockingNetworkResult curlExecutionFailure(const BlockingRequestContext &context)
{
    const int httpStatus = static_cast<int>(context.execution.httpStatus);
    NetworkError error   = NetworkError::Unknown;
    QString message;
    if (context.readState.failureError != NetworkError::NoError) {
        error   = context.readState.failureError;
        message = context.readState.failureMessage;
    } else if (context.responseSink.cancelledByProgress) {
        error   = NetworkError::OperationCancelled;
        message = QStringLiteral(
            "Blocking Extras download cancelled after writing requested byte limit");
    } else if (!context.responseSink.failureMessage.isEmpty()) {
        error   = context.downloadOutput ? NetworkError::OutputDeviceError
                                         : NetworkError::BodyTooLarge;
        message = context.responseSink.failureMessage;
    } else if (!context.headerSink.failureMessage.isEmpty()) {
        error   = NetworkError::CallbackError;
        message = context.headerSink.failureMessage;
    } else if (!context.progressState.failureMessage.isEmpty()) {
        error   = NetworkError::OperationCancelled;
        message = context.progressState.failureMessage;
    } else {
        error   = fromCurlCode(static_cast<int>(context.execution.code));
        message = QString::fromUtf8(curl_easy_strerror(context.execution.code));
    }

    return QCBlockingNetworkResult::failure(error,
                                            message,
                                            httpStatus,
                                            context.execution.responseBody,
                                            context.execution.responseHeaders,
                                            context.execution.bytesReceived);
}

std::optional<QCBlockingNetworkResult> configureBlockingRequest(BlockingRequestContext &context,
                                                                const QCNetworkRequest &request,
                                                                HttpMethod method,
                                                                const QByteArray &customMethod,
                                                                const QCCookieSnapshot &cookies)
{
    if (const auto failure = configureRequestAndHeaders(&context, request)) {
        return failure;
    }
    if (const auto failure = configureResponseCallbacks(&context, cookies)) {
        return failure;
    }
    if (const auto failure = configureProgressCallback(&context)) {
        return failure;
    }
    if (!configureBlockingCurlMethod(context.handle, method, customMethod, &context.readState)) {
        return QCBlockingNetworkResult::failure(NetworkError::InvalidRequest,
                                                context.readState.failureMessage);
    }
    return std::nullopt;
}

void performBlockingTransfer(BlockingRequestContext &context)
{
    context.execution.code = curl_easy_perform(context.handle);
    curl_easy_getinfo(context.handle, CURLINFO_RESPONSE_CODE, &context.execution.httpStatus);
    long connectCode = 0;
    if (context.execution.httpStatus == 0
        && curl_easy_getinfo(context.handle, CURLINFO_HTTP_CONNECTCODE, &connectCode) == CURLE_OK
        && connectCode > 0) {
        // CONNECT 响应不是目标服务器响应；隧道拒绝或握手失败不能暴露代理字段。
        context.execution.responseHeaders.clear();
    }
    curl_off_t downloaded           = -1;
    context.execution.bytesReceived = curl_easy_getinfo(context.handle,
                                                        CURLINFO_SIZE_DOWNLOAD_T,
                                                        &downloaded)
                                              == CURLE_OK
                                          ? static_cast<qint64>(downloaded)
                                          : -1;
}

} // namespace

class Q_DECL_HIDDEN QCBlockingCurlAdapter final
{
public:
    [[nodiscard]] static QCBlockingNetworkResult execute(const QCNetworkRequest &request,
                                                         HttpMethod method,
                                                         const QByteArray &customMethod,
                                                         QCBlockingRequestBody body,
                                                         const QCCookieSnapshot &cookies,
                                                         const QCBlockingRequestOptions &options,
                                                         QIODevice *downloadOutput,
                                                         qint64 abortAfterBytes = -1);
};

QCBlockingNetworkResult QCBlockingCurlAdapter::execute(const QCNetworkRequest &request,
                                                       HttpMethod method,
                                                       const QByteArray &customMethod,
                                                       QCBlockingRequestBody body,
                                                       const QCCookieSnapshot &cookies,
                                                       const QCBlockingRequestOptions &options,
                                                       QIODevice *downloadOutput,
                                                       qint64 abortAfterBytes)
{
    auto compiled = compileRequestPolicy(request);
    if (!compiled.policy) {
        return QCBlockingNetworkResult::failure(NetworkError::InvalidRequest, compiled.failure);
    }

    if (compiled.policy->timeout.receiveIdleTimeout) {
        return QCBlockingNetworkResult::failure(
            NetworkError::UnsupportedCapability,
            QStringLiteral(
                "Blocking Extras does not support receiveIdleTimeout; use an asynchronous reply"));
    }

    const auto availability = blockingRuntimeAvailability();
    if (!availability.supported) {
        return QCBlockingNetworkResult::failure(NetworkError::UnsupportedCapability,
                                                availability.reason);
    }

    // 借用存储先构造、后析构，使 easy cleanup 仍可访问列表、凭据和 callbacks。
    BlockingRequestContext context(std::move(*compiled.policy),
                                   std::move(body),
                                   options,
                                   downloadOutput,
                                   abortAfterBytes);
    QCBlockingHandleBridge curlManager;
    CURL *handle = curlManager.handle();
    if (!handle) {
        return QCBlockingNetworkResult::failure(NetworkError::InvalidRequest,
                                                curlManager.initializationError());
    }

    context.handle = handle;
    if (const auto failure
        = configureBlockingRequest(context, request, method, customMethod, cookies)) {
        return *failure;
    }

    performBlockingTransfer(context);
    auto result = context.execution.code != CURLE_OK ? curlExecutionFailure(context)
                                                     : finishBlockingResult(context.execution);
    result.recordDiagnosticCurlCode(static_cast<int>(context.execution.code));
    return result;
}

QCBlockingNetworkResult performBlockingRequest(const QCNetworkRequest &request,
                                               HttpMethod method,
                                               QCBlockingRequestBody body,
                                               const QCCookieSnapshot &cookies,
                                               const QCBlockingRequestOptions &options)
{
    return QCBlockingCurlAdapter::execute(request,
                                          method,
                                          QByteArray(),
                                          std::move(body),
                                          cookies,
                                          options,
                                          nullptr);
}

QCBlockingNetworkResult performBlockingCustomRequest(const QCNetworkRequest &request,
                                                     QByteArrayView method,
                                                     QCBlockingRequestBody body,
                                                     const QCCookieSnapshot &cookies,
                                                     const QCBlockingRequestOptions &options)
{
    return QCBlockingCurlAdapter::execute(request,
                                          HttpMethod::Custom,
                                          method.toByteArray(),
                                          std::move(body),
                                          cookies,
                                          options,
                                          nullptr);
}

QCBlockingNetworkResult performBlockingDownloadToDevice(const QCNetworkRequest &request,
                                                        HttpMethod method,
                                                        QCBlockingRequestBody body,
                                                        QIODevice *output,
                                                        const QCBlockingRequestOptions &options,
                                                        qint64 abortAfterBytes)
{
    return QCBlockingCurlAdapter::execute(request,
                                          method,
                                          QByteArray(),
                                          std::move(body),
                                          options.cookieSnapshot(),
                                          options,
                                          output,
                                          abortAfterBytes);
}

} // namespace QCurl::Internal
