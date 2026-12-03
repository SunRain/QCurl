/**
 * @file QCNetworkDiagnostics.cpp
 * @brief 异步 DNS 诊断实现。
 */

#include "QCNetworkDiagnostics.h"

#include "private/QCNetworkDiagnosticKeys_p.h"
#include "private/QCNetworkDiagnosticsOperation_p.h"

#include <QAbstractEventDispatcher>
#include <QHostAddress>
#include <QHostInfo>
#include <QThread>

#include <utility>

namespace QCurl {

namespace {

using Internal::DiagnosticsOperation;

QFuture<DiagResult> dispatchFailure(const QString &operation, const QString &target)
{
    DiagResult result;
    result.setSuccess(false);
    result.setSummary(QStringLiteral("%1 无法调度: %2").arg(operation, target));
    result.setErrorString(QStringLiteral("DispatchFailed"));
    result.setDetail(QCurl::Internal::diagnostickeys::kTarget, target);
    return Internal::finishedDiagnosticsFuture(std::move(result));
}

QFuture<DiagResult> startHostLookup(const QString &target,
                                    const QCNetworkDiagnosticsOptions &options,
                                    QCNetworkCancelToken *cancelToken,
                                    bool reverse)
{
    const QString operation = reverse ? QStringLiteral("反向 DNS 解析")
                                      : QStringLiteral("DNS 解析");
    if (!QAbstractEventDispatcher::instance(QThread::currentThread())) {
        return dispatchFailure(operation, target);
    }

    auto *state = new DiagnosticsOperation(operation,
                                           target,
                                           Internal::diagnosticsTimeoutMs(options),
                                           cancelToken);
    const QFuture<DiagResult> future = state->future();

    const int lookupId
        = QHostInfo::lookupHost(target, state, [state, target, reverse](const QHostInfo &info) {
              if (!state->isFinished()) {
                  auto result = Internal::dnsLookupResult(target, info, reverse);
                  if (result.success()) {
                      result.setDetail(QStringLiteral("resolveDuration"), state->elapsedMs());
                  }
                  state->finish(std::move(result));
              }
          });

    state->setCancelHandler([lookupId]() { QHostInfo::abortHostLookup(lookupId); });
    return future;
}

} // namespace

DiagResult Internal::dnsLookupResult(const QString &target, const QHostInfo &info, bool reverse)
{
    DiagResult result;
    result.setDetail(reverse ? QStringLiteral("ip") : QStringLiteral("hostname"), target);
    const QString name = info.hostName();
    // Qt 的反向查询在没有名称时也可能成功，并以数字地址作为结果。
    const bool missingName = reverse && (name.isEmpty() || !QHostAddress(name).isNull());
    if (info.error() != QHostInfo::NoError || missingName) {
        result.setSuccess(false);
        result.setSummary(
            (reverse ? QStringLiteral("反向 DNS 解析失败: %1") : QStringLiteral("DNS 解析失败: %1"))
                .arg(target));
        if (info.error() != QHostInfo::NoError && !info.errorString().isEmpty()) {
            result.setErrorString(info.errorString());
        } else {
            result.setErrorString(reverse ? QStringLiteral("No host name available for IP address")
                                          : QStringLiteral("No host name"));
        }
        return result;
    }

    result.setSuccess(true);
    if (reverse) {
        result.setSummary(QStringLiteral("反向 DNS 解析成功: %1 -> %2").arg(target, name));
        result.setDetail(QStringLiteral("hostname"), name);
    } else {
        QStringList ipv4;
        QStringList ipv6;
        for (const QHostAddress &address : info.addresses()) {
            if (address.protocol() == QAbstractSocket::IPv4Protocol) {
                ipv4.append(address.toString());
            } else if (address.protocol() == QAbstractSocket::IPv6Protocol) {
                ipv6.append(address.toString());
            }
        }
        result.setSummary(QStringLiteral("DNS 解析成功: %1").arg(target));
        result.setDetail(QStringLiteral("ipv4"), ipv4);
        result.setDetail(QStringLiteral("ipv6"), ipv6);
    }
    return result;
}

QFuture<DiagResult> QCNetworkDiagnostics::resolveDNS(const QString &hostname,
                                                     const QCNetworkDiagnosticsOptions &options,
                                                     QCNetworkCancelToken *cancelToken)
{
    return startHostLookup(hostname, options, cancelToken, false);
}

QFuture<DiagResult> QCNetworkDiagnostics::reverseDNS(const QString &ip,
                                                     const QCNetworkDiagnosticsOptions &options,
                                                     QCNetworkCancelToken *cancelToken)
{
    QHostAddress address;
    if (!address.setAddress(ip)) {
        DiagResult result;
        result.setSuccess(false);
        result.setSummary(QStringLiteral("反向 DNS 解析失败: %1").arg(ip));
        result.setErrorString(QStringLiteral("Invalid IP address"));
        result.setDetail(QStringLiteral("ip"), ip);
        return Internal::finishedDiagnosticsFuture(std::move(result));
    }
    return startHostLookup(ip, options, cancelToken, true);
}

} // namespace QCurl
