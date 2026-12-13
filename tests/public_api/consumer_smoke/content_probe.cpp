#include "smoke_probes.h"

#include <QBuffer>
#include <QCMultipartFormData.h>
#include <QCNetworkBody.h>
#include <QCNetworkCache.h>
#include <QCNetworkCacheRequestKey.h>
#include <QCNetworkDiskCache.h>
#include <QCNetworkDownloadToDeviceJob.h>
#include <QCNetworkMemoryCache.h>
#include <QCNetworkMultipartBody.h>
#include <QCNetworkRequest.h>
#include <QCNetworkResumableDownloadJob.h>
#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QPair>

namespace {

int multipartFormContract(QCurl::QCMultipartFormData &formData)
{
    if (!formData.setBoundary(QStringLiteral("----QCurlConsumerSmokeBoundary"))) {
        return 10;
    }
    formData.addTextField(QStringLiteral("name"), QStringLiteral("core"));
    formData.addFileField(QStringLiteral("file"),
                          QStringLiteral("payload.txt"),
                          QByteArrayLiteral("payload"),
                          QStringLiteral("text/plain"));
    if (formData.fieldCount() != 2
        || !formData.contentType().contains(QStringLiteral("----QCurlConsumerSmokeBoundary"))
        || formData.size() <= 0 || !formData.toByteArray().contains(QByteArrayLiteral("payload"))) {
        return 10;
    }
    return 0;
}

int bodyContentContract(const QCurl::QCMultipartFormData &formData,
                        const QCurl::QCNetworkBody &jsonBody,
                        const QCurl::QCNetworkBody &formBody,
                        const QCurl::QCNetworkMultipartBody &multipartBody,
                        const QCurl::QCNetworkMultipartBody &singleFileMultipart)
{
    const bool bodyOverloadValid = jsonBody.contentType() == QByteArrayLiteral("application/json")
                                   && jsonBody.data().contains(QByteArrayLiteral("core"))
                                   && formBody.contentType()
                                          == QByteArrayLiteral("application/x-www-form-urlencoded")
                                   && formBody.data().contains(QByteArrayLiteral("core%20value"))
                                   && formBody.data().contains(
                                       QByteArrayLiteral("name=second%20value"));
    if (jsonBody.contentType() != QByteArrayLiteral("application/json")
        || !jsonBody.data().contains(QByteArrayLiteral("core"))
        || formBody.contentType() != QByteArrayLiteral("application/x-www-form-urlencoded")
        || !formBody.data().contains(QByteArrayLiteral("core%20value"))
        || !formBody.data().contains(QByteArrayLiteral("name=second%20value")) || !bodyOverloadValid
        || multipartBody.contentType() != formData.contentType().toUtf8()
        || multipartBody.data() != formData.toByteArray()
        || !singleFileMultipart.contentType().contains("multipart/form-data")
        || !singleFileMultipart.sizeBytes().has_value()) {
        return 10;
    }
    return 0;
}

} // namespace

int runCacheProbe(const QCurl::QCNetworkRequest &request)
{
    QCurl::QCNetworkMemoryCache memoryCache;
    QCurl::QCNetworkCache *cacheInterface = &memoryCache;
    QCurl::QCNetworkCacheMetadata cacheMetadata;
    cacheMetadata.setUrl(request.url());
    cacheMetadata.setExpirationDate(QDateTime::currentDateTimeUtc().addSecs(60));
    cacheMetadata.setHeader(QByteArrayLiteral("Content-Type"), QByteArrayLiteral("text/plain"));
    const QByteArray cacheBody = QByteArrayLiteral("consumer-smoke-cache");
    QCurl::QCNetworkCacheRequestKey cacheKey(QCurl::HttpMethod::Get, request.url());
    cacheInterface->insert(cacheKey, cacheBody, cacheMetadata);

    const auto cacheLookup = cacheInterface->lookup(cacheKey,
                                                    QCurl::QCNetworkCacheReadMode::FreshOnly);
    if (cacheLookup.status() != QCurl::QCNetworkCacheLookupStatus::FreshHit
        || cacheLookup.metadata().url() != request.url() || cacheLookup.body() != cacheBody) {
        return 9;
    }
    const QCurl::QCNetworkCacheClearResult cacheClear = cacheInterface->clear();
    if (cacheClear.status() != QCurl::QCNetworkCacheClearResult::Status::Success
        || cacheClear.removedCount() != 1 || cacheClear.failedCount() != 0
        || cacheClear.remainingBytes() != 0
        || cacheClear.errorCode() != QCurl::QCNetworkCacheClearResult::ErrorCode::None
        || !cacheClear.errorMessage().isEmpty()) {
        return 9;
    }

    QCurl::QCNetworkDiskCache *diskCacheTypeProbe = nullptr;
    Q_UNUSED(diskCacheTypeProbe);
    return 0;
}

int runPayloadProbe(QObject &app,
                    QCurl::QCNetworkAccessManager &manager,
                    QCurl::QCNetworkRequest &request,
                    QCurl::QCNetworkProxyConfig &proxyConfig)
{
    QCurl::QCMultipartFormData formData;
    if (const int result = multipartFormContract(formData); result != 0) {
        return result;
    }
    const QCurl::QCNetworkBody jsonBody = QCurl::QCNetworkBody::fromJson(
        QJsonObject{{QStringLiteral("name"), QStringLiteral("core")}});
    const QCurl::QCNetworkBody formBody = QCurl::QCNetworkBody::fromFormUrlEncoded(
        QList<QPair<QString, QString>>{{QStringLiteral("name"), QStringLiteral("core value")},
                                       {QStringLiteral("name"), QStringLiteral("second value")}});
    const auto multipartBody   = QCurl::QCNetworkMultipartBody::fromFormData(formData);
    QByteArray singleFileBytes = QByteArrayLiteral("single-file-payload");
    QBuffer singleFileDevice(&singleFileBytes);
    singleFileDevice.open(QIODevice::ReadOnly);
    QString multipartError;
    auto singleFileMultipart
        = QCurl::QCNetworkMultipartBody::fromSingleFileDevice(&singleFileDevice,
                                                              QStringLiteral("file"),
                                                              QStringLiteral("payload.bin"),
                                                              QStringLiteral(
                                                                  "application/octet-stream"),
                                                              singleFileBytes.size(),
                                                              &multipartError);
    if (!singleFileMultipart.has_value()) {
        return 10;
    }
    QIODevice *singleFileWrapper = singleFileMultipart->takeDevice(&app, &multipartError);
    if (singleFileWrapper == nullptr) {
        return 10;
    }
    QBuffer downloadProbeDevice;
    downloadProbeDevice.open(QIODevice::WriteOnly);
    QCurl::QCNetworkDownloadToDeviceJob downloadJobTypeProbe(&manager,
                                                             request,
                                                             &downloadProbeDevice);
    downloadJobTypeProbe.start();
    QCurl::QCNetworkResumableDownloadJob
        resumableJobTypeProbe(&manager,
                              request,
                              QStringLiteral("/tmp/qcurl-consumer-smoke-resumable.bin"));
    resumableJobTypeProbe.start();
    if (const int result
        = bodyContentContract(formData, jsonBody, formBody, multipartBody, *singleFileMultipart);
        result != 0) {
        return result;
    }
    // 下载任务与借用设备继续保活到后续 manager 契约执行完毕。
    return runManagerControlProbe(manager, request, proxyConfig);
}
