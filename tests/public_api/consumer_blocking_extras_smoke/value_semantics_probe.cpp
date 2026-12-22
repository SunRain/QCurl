#include "../shared_value_contract.h"

#include <QCBlockingCookieStore.h>
#include <QCBlockingNetworkClient.h>
#include <QCBlockingNetworkResult.h>

#include <optional>
#include <tuple>
#include <type_traits>

namespace {

using namespace QCurl;
using PublicApiTest::checkSharedValue;
using PublicApiTest::kSharedValueContract;

static_assert(kSharedValueContract<QCBlockingNetworkClient>);
static_assert(kSharedValueContract<QCBlockingNetworkClient::Options>);
static_assert(kSharedValueContract<QCBlockingRequestOptions>);
static_assert(kSharedValueContract<QCBlockingNetworkResult>);
static_assert(
    std::is_same_v<decltype(std::declval<const QCBlockingNetworkResult &>().diagnosticCurlCode()),
                   std::optional<int>>);
static_assert(noexcept(std::declval<const QCBlockingNetworkResult &>().diagnosticCurlCode()));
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

auto blockingResultSnapshot(const QCBlockingNetworkResult &value)
{
    return std::make_tuple(value.isSuccess(),
                           value.error(),
                           value.errorMessage(),
                           value.statusCode(),
                           value.body(),
                           value.headers(),
                           value.rawHeaders(),
                           value.bytesReceived(),
                           value.cookieDelta().cookies().size(),
                           value.diagnosticCurlCode());
}

bool syntheticResultMoves()
{
    const auto prepareSuccess = [](auto &value, int seed) {
        value = QCBlockingNetworkResult::success(200 + seed,
                                                 QByteArray::number(seed),
                                                 {{QByteArrayLiteral("X-Value"),
                                                   QByteArray::number(seed)}});
        return !value.diagnosticCurlCode().has_value();
    };
    const auto prepareFailure = [](auto &value, int seed) {
        value = QCBlockingNetworkResult::failure(NetworkError::InvalidRequest,
                                                 QStringLiteral("人工失败"),
                                                 400 + seed,
                                                 QByteArray::number(seed),
                                                 {{QByteArrayLiteral("X-Value"),
                                                   QByteArray::number(seed)}},
                                                 seed + 3);
        return !value.diagnosticCurlCode().has_value();
    };
    return checkSharedValue<QCBlockingNetworkResult>(prepareSuccess, blockingResultSnapshot)
           && checkSharedValue<QCBlockingNetworkResult>(prepareFailure, blockingResultSnapshot);
}

bool executedResultMoves(const QCBlockingNetworkResult &initial,
                         const QCBlockingNetworkResult &replacement)
{
    const auto prepare = [&initial, &replacement](auto &value, int seed) {
        const auto &expected = seed == 1 ? initial : replacement;
        // 赋值前固定期望，避免错误的共享状态写入同时污染对照值。
        const auto expectedSnapshot = blockingResultSnapshot(expected);
        value                       = expected;
        return blockingResultSnapshot(value) == expectedSnapshot;
    };
    return checkSharedValue<QCBlockingNetworkResult>(prepare, blockingResultSnapshot);
}

bool blockingResultMoves(const QCBlockingNetworkResult &success,
                         const QCBlockingNetworkResult &failure)
{
    const auto successCode = success.diagnosticCurlCode();
    const auto failureCode = failure.diagnosticCurlCode();
    if (!successCode || *successCode != 0 || !failureCode || *failureCode == 0
        || success.error() != NetworkError::NoError || failure.isSuccess()) {
        return false;
    }

    // 两次准备使用不同真实结果，确认替换后共享副本仍保持原生快照。
    return syntheticResultMoves() && executedResultMoves(success, failure)
           && executedResultMoves(failure, success)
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

/** 验证安装公共值对象的移动、交换和真实诊断快照，失败返回非零。 */
int runBlockingValueSemanticsProbe(const QCBlockingNetworkResult &success,
                                   const QCBlockingNetworkResult &failure)
{
    return blockingConfigMoves() && blockingResultMoves(success, failure) && blockingCookieMoves()
               ? 0
               : 20;
}
