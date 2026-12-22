#include "contract_probes.h"
#include "smoke_probes.h"

#include <QCNetworkAccessManager.h>
#include <QCNetworkProxyConfig.h>
#include <QCNetworkReply.h>
#include <QCNetworkRequest.h>
#include <QCoreApplication>
#include <QUrl>

#include <type_traits>
#include <utility>

static_assert(std::is_constructible_v<QCurl::QCNetworkRequest, const QUrl &>);
static_assert(!std::is_convertible_v<QUrl, QCurl::QCNetworkRequest>);
static_assert(
    std::is_same_v<decltype(std::declval<const QCurl::QCNetworkReply &>().diagnosticCurlCode()),
                   std::optional<int>>);
static_assert(noexcept(std::declval<const QCurl::QCNetworkReply &>().diagnosticCurlCode()));
static_assert(
    std::is_same_v<decltype(std::declval<const QCurl::QCNetworkReply &>().finalResponseRetryAfter()),
                   std::optional<std::chrono::milliseconds>>);
static_assert(
    std::is_same_v<decltype(std::declval<const QCurl::QCNetworkReply &>().libcurlRetryAfterSeconds()),
                   std::optional<std::chrono::seconds>>);

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    if (const int result = runSchedulerProbe(); result != 0) {
        return result;
    }
    if (const int result = runValueSemanticsProbe(); result != 0) {
        return result;
    }

    QCurl::QCNetworkAccessManager manager;
    if (!nativeDiagnosticContract(manager)) {
        return 30;
    }
    QCurl::QCNetworkRequest request(QUrl(QStringLiteral("https://example.invalid")));
    QCurl::QCNetworkProxyConfig proxyConfig;
    if (const int result = runRequestSetupProbe(manager, request, proxyConfig); result != 0) {
        return result;
    }
    const int requestConfigStatus = runRequestConfigProbe(request);
    if (requestConfigStatus != 0) {
        return requestConfigStatus;
    }

    if (const int result = runCacheProbe(request); result != 0) {
        return result;
    }
    return runPayloadProbe(app, manager, request, proxyConfig);
}
