#include "../shared_value_contract.h"

#include <QCBlockingCookieStore.h>
#include <QCBlockingNetworkClient.h>
#include <QCBlockingNetworkResult.h>

namespace {

using namespace QCurl;
using PublicApiTest::checkSharedValue;
using PublicApiTest::kSharedValueContract;

static_assert(kSharedValueContract<QCBlockingNetworkClient>);
static_assert(kSharedValueContract<QCBlockingNetworkClient::Options>);
static_assert(kSharedValueContract<QCBlockingRequestOptions>);
static_assert(kSharedValueContract<QCBlockingNetworkResult>);
static_assert(kSharedValueContract<QCTransferProgress>);
static_assert(kSharedValueContract<QCCookieSnapshot>);
static_assert(kSharedValueContract<QCCookieDelta>);

bool blockingConfigMoves()
{
    using Policy = QCBlockingNetworkClient::ApplicationThreadPolicy;
    return checkSharedValue<QCBlockingNetworkClient::Options>(
               [](auto &value, int seed) {
                   value.setApplicationThreadPolicy(seed == 1 ? Policy::AllowForCliOrTests
                                                              : Policy::Reject);
                   return true;
               },
               [](const auto &value) { return value.applicationThreadPolicy(); })
           && checkSharedValue<QCBlockingNetworkClient>(
               [](auto &value, int seed) {
                   QCBlockingNetworkClient::Options options;
                   options.setApplicationThreadPolicy(seed == 1 ? Policy::AllowForCliOrTests
                                                                : Policy::Reject);
                   value.setOptions(options);
                   return true;
               },
               [](const auto &value) { return value.options().applicationThreadPolicy(); })
           && checkSharedValue<QCBlockingRequestOptions>(
               [](auto &value, int seed) {
                   value.setMaxInMemoryBodyBytes(seed);
                   return true;
               },
               [](const auto &value) { return value.maxInMemoryBodyBytes(); });
}

bool blockingResultMoves()
{
    return checkSharedValue<QCBlockingNetworkResult>(
               [](auto &value, int seed) {
                   value.setDiagnosticCurlCode(seed);
                   return true;
               },
               [](const auto &value) { return value.diagnosticCurlCode(); })
           && checkSharedValue<QCTransferProgress>(
               [](auto &value, int seed) {
                   value = QCTransferProgress(seed, 10, 0, 0);
                   return true;
               },
               [](const auto &value) { return value.bytesReceived(); });
}

bool blockingCookieMoves()
{
    const auto prepare = [](auto &value, int seed) {
        value.setCookies({QCCookie("field", QByteArray::number(seed))});
        return true;
    };
    const auto read = [](const auto &value) { return value.cookies().constFirst().value(); };
    return checkSharedValue<QCCookieSnapshot>(prepare, read)
           && checkSharedValue<QCCookieDelta>(prepare, read);
}

} // namespace

int runBlockingValueSemanticsProbe()
{
    return blockingConfigMoves() && blockingResultMoves() && blockingCookieMoves() ? 0 : 20;
}
