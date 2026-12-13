#include "../shared_value_contract.h"

#include <QCNetworkDiagnostics.h>

#ifdef QCURL_WEBSOCKET_SUPPORT
#include <QCWebSocket.h>
#include <QCWebSocketCommandResult.h>
#include <QCWebSocketPool.h>
#include <QCWebSocketPoolResults.h>
#include <QCWebSocketReconnectPolicy.h>
#endif

#include <tuple>

namespace {

using namespace QCurl;
using PublicApiTest::checkSharedValue;
using PublicApiTest::kSharedValueContract;

static_assert(kSharedValueContract<DiagResult>);
static_assert(kSharedValueContract<QCNetworkDiagnosticsOptions>);

bool diagnosticValueMoves()
{
    return checkSharedValue<DiagResult>(
               [](auto &value, int seed) {
                   value.setDurationMs(seed);
                   return true;
               },
               [](const auto &value) { return value.durationMs(); })
           && checkSharedValue<QCNetworkDiagnosticsOptions>(
               [](auto &value, int seed) { return value.setPingCount(seed); },
               [](const auto &value) { return value.pingCount(); });
}

#ifdef QCURL_WEBSOCKET_SUPPORT

static_assert(kSharedValueContract<QCWebSocketOptions>);
static_assert(kSharedValueContract<QCWebSocketPoolConfig>);
static_assert(kSharedValueContract<QCWebSocketPoolStats>);
static_assert(kSharedValueContract<QCWebSocketReconnectPolicy>);
static_assert(kSharedValueContract<QCWebSocketCommandResult>);
static_assert(kSharedValueContract<QCWebSocketAcquireResult>);
static_assert(kSharedValueContract<QCWebSocketPreWarmResult>);

bool webSocketConfigMoves()
{
    return checkSharedValue<QCWebSocketOptions>(
               [](auto &value, int seed) {
                   value.setAutoPongEnabled(seed == 1);
                   return true;
               },
               [](const auto &value) { return value.autoPongEnabled(); })
           && checkSharedValue<QCWebSocketPoolConfig>(
               [](auto &value, int seed) {
                   value.setMaxPoolSize(seed);
                   return true;
               },
               [](const auto &value) { return value.maxPoolSize(); })
           && checkSharedValue<QCWebSocketReconnectPolicy>(
               [](auto &value, int seed) {
                   return value.setMaxRetries(seed)
                          == QCWebSocketReconnectPolicy::UpdateResult::Applied;
               },
               [](const auto &value) { return value.maxRetries(); });
}

bool webSocketResultMoves()
{
    return checkSharedValue<QCWebSocketPoolStats>(
               [](auto &value, int seed) {
                   value.setTotalConnections(seed);
                   return true;
               },
               [](const auto &value) { return value.totalConnections(); })
           && checkSharedValue<QCWebSocketAcquireResult>(
               [](auto &value, int seed) {
                   value = QCWebSocketAcquireResult::failure(
                       QCWebSocketAcquireResult::Status::Cancelled, QString::number(seed));
                   return true;
               },
               [](const auto &value) { return value.error(); })
           && checkSharedValue<QCWebSocketPreWarmResult>(
               [](auto &value, int seed) {
                   value = QCWebSocketPreWarmResult::failure(
                       QCWebSocketPreWarmResult::Status::Cancelled, seed, 0);
                   return true;
               },
               [](const auto &value) { return value.requestedCount(); });
}

bool webSocketCommandResultMoves()
{
    using CommandResult = QCWebSocketCommandResult;
    const CommandResult defaultResult;
    const auto emptyRejection = CommandResult::rejected(CommandResult::Status::InvalidArgument);
    if (defaultResult.status() != CommandResult::Status::Accepted || !defaultResult.isAccepted()
        || defaultResult.acceptedBytes() != 0 || !defaultResult.error().isEmpty()
        || emptyRejection.status() != CommandResult::Status::InvalidArgument
        || emptyRejection.isAccepted() || emptyRejection.acceptedBytes() != 0
        || !emptyRejection.error().isEmpty()) {
        return false;
    }
    return checkSharedValue<CommandResult>(
        [](auto &value, int seed) {
            const bool accepted          = seed == 1;
            const auto expectedStatus    = accepted ? CommandResult::Status::Accepted
                                                    : CommandResult::Status::InvalidArgument;
            const qint64 expectedBytes   = accepted ? seed : 0;
            const QString expectedError  = accepted ? QString{} : QString::number(seed);
            const CommandResult prepared = accepted ? CommandResult::accepted(expectedBytes)
                                                    : CommandResult::rejected(expectedStatus,
                                                                              expectedError);
            value                        = prepared;
            return value.status() == expectedStatus && value.isAccepted() == accepted
                   && value.acceptedBytes() == expectedBytes && value.error() == expectedError;
        },
        [](const auto &value) {
            return std::make_tuple(value.status(),
                                   value.isAccepted(),
                                   value.acceptedBytes(),
                                   value.error());
        });
}

#endif

} // namespace

int runOtherValueSemanticsProbe()
{
    if (!diagnosticValueMoves()) {
        return 20;
    }
#ifdef QCURL_WEBSOCKET_SUPPORT
    if (!webSocketConfigMoves() || !webSocketResultMoves() || !webSocketCommandResultMoves()) {
        return 21;
    }
#endif
    return 0;
}
