#include "QCNetworkAccessManager.h"
#include "QCNetworkAccessManager_p.h"
#include "QCNetworkBody.h"
#include "QCNetworkHttpHeaders.h"
#include "QCNetworkMiddleware.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "private/QCNetworkProtocolPolicy_p.h"
#include "private/QCRequestPipeline_p.h"
#include "private/QCThreading_p.h"

#include <QIODevice>
#include <QThread>

namespace {

bool hasContentTypeHeader(const QCurl::QCNetworkRequest &request)
{
    const auto headers = request.rawHeaders();
    for (const auto &header : headers) {
        if (QByteArrayView(header.first)
                .trimmed()
                .compare(QCurl::httpheaders::kContentType, Qt::CaseInsensitive)
            == 0) {
            return true;
        }
    }
    return false;
}

QCurl::QCNetworkRequest requestWithBodyContentType(const QCurl::QCNetworkRequest &request,
                                                   const QCurl::QCNetworkBody &body)
{
    if (body.contentType().isEmpty() || hasContentTypeHeader(request)) {
        return request;
    }

    QCurl::QCNetworkRequest prepared(request);
    prepared.setRawHeader(QCurl::httpheaders::kContentType.toByteArray(), body.contentType());
    return prepared;
}

QString rawBodyOwnerThreadErrorMessage(const char *apiName)
{
    return QStringLiteral("%1: the manager-level raw-body QIODevice overload must be called in the "
                          "owner thread")
        .arg(QString::fromUtf8(apiName));
}

QString sendOwnerThreadErrorMessage(const char *apiName)
{
    return QStringLiteral("%1: Core asynchronous send APIs must be called in the manager owner "
                          "thread; queue cross-thread calls to the "
                          "owner thread, or use Blocking Extras")
        .arg(QString::fromUtf8(apiName));
}

QString invalidCustomMethodMessage(QByteArrayView method)
{
    return QStringLiteral(
               "QCNetworkAccessManager::sendCustomRequest: invalid HTTP method token: %1")
        .arg(QString::fromUtf8(method.toByteArray()));
}

} // namespace

namespace QCurl {

QCNetworkReply *QCNetworkAccessManagerPrivate::dispatchManagedSendRequest(
    const QCNetworkRequest &request,
    HttpMethod method,
    const Internal::RequestBody &requestBodySource,
    const char *apiName)
{
    return dispatchSendRequest(
        request, method, requestBodySource, apiName, [this, request, method, requestBodySource]() {
            const auto middlewaresSnapshot = middlewares;
            const auto modifiedRequest     = prepareManagedRequest(request,
                                                                   middlewaresSnapshot,
                                                                   q_func());
            if (!modifiedRequest) {
                return static_cast<QCNetworkReply *>(nullptr);
            }
            return createManagedReply(*modifiedRequest,
                                      method,
                                      requestBodySource,
                                      middlewaresSnapshot);
        });
}

QCNetworkReply *QCNetworkAccessManagerPrivate::dispatchSendRequest(
    const QCNetworkRequest &request,
    HttpMethod method,
    const Internal::RequestBody &requestBodySource,
    const char *apiName,
    const ReplyFactory &impl)
{
    if (QThread::currentThread() != q_func()->thread()) {
        return createInvalidRequestReply(request, method, sendOwnerThreadErrorMessage(apiName));
    }

    QString protocolError;
    if (!Internal::QCNetworkProtocolPolicy::validateCoreUrl(request.url(), &protocolError)) {
        return createInvalidRequestReply(request, method, protocolError);
    }

    if (!Internal::hasEventDispatcher(q_func()->thread())) {
        return createNoEventLoopErrorReply(request, method, requestBodySource, q_func(), apiName);
    }

    return impl();
}

QCNetworkReply *QCNetworkAccessManager::head(const QCNetworkRequest &request)
{
    return d_func()->dispatchManagedSendRequest(request,
                                                HttpMethod::Head,
                                                Internal::makeEmptyRequestBody(),
                                                "QCNetworkAccessManager::head");
}

QCNetworkReply *QCNetworkAccessManager::get(const QCNetworkRequest &request)
{
    return d_func()->dispatchManagedSendRequest(request,
                                                HttpMethod::Get,
                                                Internal::makeEmptyRequestBody(),
                                                "QCNetworkAccessManager::get");
}

QCNetworkReply *QCNetworkAccessManager::post(const QCNetworkRequest &request, const QByteArray &data)
{
    return d_func()->dispatchManagedSendRequest(request,
                                                HttpMethod::Post,
                                                Internal::makeInlineRequestBody(data),
                                                "QCNetworkAccessManager::post");
}

QCNetworkReply *QCNetworkAccessManager::post(const QCNetworkRequest &request,
                                             const QCNetworkBody &body)
{
    return post(requestWithBodyContentType(request, body), body.data());
}

QCNetworkReply *QCNetworkAccessManager::post(const QCNetworkRequest &request,
                                             QIODevice *device,
                                             std::optional<qint64> sizeBytes)
{
    constexpr const char *apiName = "QCNetworkAccessManager::post";
    if (QThread::currentThread() != thread()) {
        return d_func()->createInvalidRequestReply(request,
                                                   HttpMethod::Post,
                                                   rawBodyOwnerThreadErrorMessage(apiName));
    }

    return d_func()->dispatchManagedSendRequest(request,
                                                HttpMethod::Post,
                                                Internal::makeDeviceRequestBody(device,
                                                                                sizeBytes,
                                                                                true),
                                                apiName);
}

QCNetworkReply *QCNetworkAccessManager::put(const QCNetworkRequest &request, const QByteArray &data)
{
    return d_func()->dispatchManagedSendRequest(request,
                                                HttpMethod::Put,
                                                Internal::makeInlineRequestBody(data),
                                                "QCNetworkAccessManager::put");
}

QCNetworkReply *QCNetworkAccessManager::put(const QCNetworkRequest &request,
                                            const QCNetworkBody &body)
{
    return put(requestWithBodyContentType(request, body), body.data());
}

QCNetworkReply *QCNetworkAccessManager::put(const QCNetworkRequest &request,
                                            QIODevice *device,
                                            std::optional<qint64> sizeBytes)
{
    constexpr const char *apiName = "QCNetworkAccessManager::put";
    if (QThread::currentThread() != thread()) {
        return d_func()->createInvalidRequestReply(request,
                                                   HttpMethod::Put,
                                                   rawBodyOwnerThreadErrorMessage(apiName));
    }

    return d_func()->dispatchManagedSendRequest(request,
                                                HttpMethod::Put,
                                                Internal::makeDeviceRequestBody(device,
                                                                                sizeBytes,
                                                                                false),
                                                apiName);
}

QCNetworkReply *QCNetworkAccessManager::deleteResource(const QCNetworkRequest &request)
{
    return d_func()->dispatchManagedSendRequest(request,
                                                HttpMethod::Delete,
                                                Internal::makeEmptyRequestBody(),
                                                "QCNetworkAccessManager::deleteResource");
}

QCNetworkReply *QCNetworkAccessManager::patch(const QCNetworkRequest &request,
                                              const QByteArray &data)
{
    return d_func()->dispatchManagedSendRequest(request,
                                                HttpMethod::Patch,
                                                Internal::makeInlineRequestBody(data),
                                                "QCNetworkAccessManager::patch");
}

QCNetworkReply *QCNetworkAccessManager::patch(const QCNetworkRequest &request,
                                              const QCNetworkBody &body)
{
    return patch(requestWithBodyContentType(request, body), body.data());
}

QCNetworkReply *QCNetworkAccessManager::sendCustomRequest(const QCNetworkRequest &request,
                                                          QByteArrayView method)
{
    if (!Internal::QCNetworkProtocolPolicy::isValidHttpMethodToken(method)) {
        return d_func()->createInvalidRequestReply(request,
                                                   HttpMethod::Custom,
                                                   invalidCustomMethodMessage(method));
    }

    const QByteArray methodToken = method.toByteArray();
    return d_func()->dispatchManagedSendRequest(request,
                                                HttpMethod::Custom,
                                                Internal::makeCustomRequestBody(methodToken),
                                                "QCNetworkAccessManager::sendCustomRequest");
}

QCNetworkReply *QCNetworkAccessManager::sendCustomRequest(const QCNetworkRequest &request,
                                                          QByteArrayView method,
                                                          const QByteArray &data)
{
    if (!Internal::QCNetworkProtocolPolicy::isValidHttpMethodToken(method)) {
        return d_func()->createInvalidRequestReply(request,
                                                   HttpMethod::Custom,
                                                   invalidCustomMethodMessage(method));
    }

    const QByteArray methodToken = method.toByteArray();
    return d_func()->dispatchManagedSendRequest(request,
                                                HttpMethod::Custom,
                                                Internal::makeCustomInlineRequestBody(methodToken,
                                                                                      data),
                                                "QCNetworkAccessManager::sendCustomRequest");
}

} // namespace QCurl
