#include "../shared_value_contract.h"
#include "contract_probes.h"

#include <QCMultipartFormData.h>
#include <QCNetworkAccessManager.h>
#include <QCNetworkCache.h>
#include <QCNetworkCacheRequestKey.h>
#include <QCNetworkConnectionPoolManager.h>
#include <QCNetworkLogger.h>

namespace {

using namespace QCurl;
using PublicApiTest::checkSharedValue;
using PublicApiTest::kSharedValueContract;

static_assert(kSharedValueContract<QCNetworkAccessManager::ShareHandleConfig>);
static_assert(kSharedValueContract<QCNetworkAccessManager::HstsAltSvcCacheConfig>);
static_assert(kSharedValueContract<NetworkLogEntry>);
static_assert(kSharedValueContract<QCNetworkLogResult>);
static_assert(kSharedValueContract<QCNetworkConnectionPoolStatistics>);
static_assert(kSharedValueContract<QCNetworkCacheMetadata>);
static_assert(kSharedValueContract<QCNetworkCacheRequestKey>);
static_assert(kSharedValueContract<QCNetworkCacheLookupResult>);
static_assert(kSharedValueContract<QCNetworkCacheClearResult>);
static_assert(kSharedValueContract<QCMultipartFormData>);

bool managerValueMoves()
{
    return checkSharedValue<QCNetworkAccessManager::ShareHandleConfig>(
               [](auto &value, int seed) {
                   value.setShareCookies(seed == 1);
                   return true;
               },
               [](const auto &value) { return value.shareCookies(); })
           && checkSharedValue<QCNetworkAccessManager::HstsAltSvcCacheConfig>(
               [](auto &value, int seed) {
                   value.setHstsFilePath(QString::number(seed));
                   return true;
               },
               [](const auto &value) { return value.hstsFilePath(); });
}

bool logValueMoves()
{
    return checkSharedValue<NetworkLogEntry>(
               [](auto &value, int seed) {
                   value.setMessage(QString::number(seed));
                   return true;
               },
               [](const auto &value) { return value.message(); })
           && checkSharedValue<QCNetworkLogResult>(
               [](auto &value, int seed) {
                   value = QCNetworkLogResult::fromStatus(QCNetworkLogResult::Status::WriteFailed,
                                                          QString::number(seed));
                   return true;
               },
               [](const auto &value) { return value.error(); });
}

bool cacheValueMoves()
{
    return checkSharedValue<QCNetworkCacheMetadata>(
               [](auto &value, int seed) {
                   value.setCorrectedInitialAgeSeconds(seed);
                   return true;
               },
               [](const auto &value) { return value.correctedInitialAgeSeconds(); })
           && checkSharedValue<QCNetworkCacheRequestKey>(
               [](auto &value, int seed) {
                   value.setAuthenticationContext(seed == 1);
                   return true;
               },
               [](const auto &value) { return value.hasAuthenticationContext(); })
           && checkSharedValue<QCNetworkCacheLookupResult>(
               [](auto &value, int seed) {
                   value.setBody(QByteArray::number(seed));
                   return true;
               },
               [](const auto &value) { return value.body(); })
           && checkSharedValue<QCNetworkCacheClearResult>(
               [](auto &value, int seed) {
                   value = QCNetworkCacheClearResult::success(seed, 0);
                   return true;
               },
               [](const auto &value) { return value.removedCount(); });
}

bool immutableStatisticsMoves()
{
    auto source         = QCNetworkConnectionPoolManager::instance()->statistics();
    const auto expected = source.totalRequests();
    QCNetworkConnectionPoolStatistics moved(std::move(source));
    source = QCNetworkConnectionPoolStatistics{};
    source = std::move(moved);
    moved  = QCNetworkConnectionPoolStatistics{};
    moved.swap(source);
    swap(source, moved);
    auto &self = source;
    source     = std::move(self);
    QList<QCNetworkConnectionPoolStatistics> values{source};
    values.reserve(values.capacity() + 32);
    return source.totalRequests() == expected && values.constFirst().totalRequests() == expected;
}

bool multipartValueMoves()
{
    return checkSharedValue<QCMultipartFormData>(
        [](auto &value, int seed) {
            value.addTextField(QStringLiteral("field"), QString::number(seed));
            return true;
        },
        [](const auto &value) { return value.toByteArray(); });
}

} // namespace

int runValueSemanticsProbe()
{
    return managerValueMoves() && logValueMoves() && cacheValueMoves() && immutableStatisticsMoves()
                   && multipartValueMoves()
               ? 0
               : 40;
}
