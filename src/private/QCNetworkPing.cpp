#include "QCNetworkPing_p.h"

#include <QRegularExpression>

#include <algorithm>
#include <numeric>
#include <optional>

namespace QCurl::Internal {
namespace {

std::optional<QPair<int, int>> pingPacketCounts(const QString &output)
{
    const QStringList patterns{QStringLiteral(
                                   "(\\d+) packets transmitted, (\\d+) (?:packets )?received"),
                               QStringLiteral("Sent\\s*=\\s*(\\d+),\\s*Received\\s*=\\s*(\\d+)"),
                               QStringLiteral(
                                   "已发送\\s*=\\s*(\\d+)[,，]\\s*已接收\\s*=\\s*(\\d+)")};
    for (const auto &pattern : patterns) {
        const auto match = QRegularExpression(pattern, QRegularExpression::CaseInsensitiveOption)
                               .match(output);
        if (!match.hasMatch())
            continue;
        bool sentOk = false, receivedOk = false;
        const int sent     = match.captured(1).toInt(&sentOk);
        const int received = match.captured(2).toInt(&receivedOk);
        if (sentOk && receivedOk && sent > 0 && received >= 0 && received <= sent) {
            return QPair<int, int>{sent, received};
        }
    }
    return std::nullopt;
}

void parsePingOutput(DiagResult *result,
                     const QString &host,
                     const QString &resolvedIp,
                     const QString &output)
{
    const auto counts = pingPacketCounts(output);
    if (!counts) {
        result->setSuccess(false);
        result->setSummary(QStringLiteral("Ping 失败: %1").arg(host));
        result->setErrorString(QStringLiteral("无法解析 Ping 包统计"));
        return;
    }
    QList<qint64> roundTripTimes;
    const QRegularExpression expression(QStringLiteral("(?:time|时间)[=<]([0-9.]+)\\s*ms"),
                                        QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatchIterator matches = expression.globalMatch(output);
    while (matches.hasNext()) {
        const QRegularExpressionMatch match = matches.next();
        roundTripTimes.append(static_cast<qint64>(match.captured(1).toDouble()));
    }

    const int received    = counts->second;
    const int lost        = counts->first - received;
    const double lossRate = (lost * 100.0) / counts->first;
    result->setDetail(QStringLiteral("packetsSent"), counts->first);
    result->setDetail(QStringLiteral("packetsReceived"), received);
    result->setDetail(QStringLiteral("packetsLost"), lost);
    result->setDetail(QStringLiteral("lossRate"), lossRate);

    if (received == 0 || roundTripTimes.isEmpty()) {
        result->setSuccess(false);
        result->setSummary(received == 0 ? QStringLiteral("Ping 失败: %1, 100% 丢包").arg(host)
                                         : QStringLiteral("Ping 失败: %1").arg(host));
        result->setErrorString(received == 0 ? QStringLiteral("所有 ICMP 包均丢失")
                                             : QStringLiteral("无法解析 Ping RTT"));
        return;
    }

    const qint64 minimum = *std::min_element(roundTripTimes.cbegin(), roundTripTimes.cend());
    const qint64 maximum = *std::max_element(roundTripTimes.cbegin(), roundTripTimes.cend());
    const qint64 average = std::accumulate(roundTripTimes.cbegin(), roundTripTimes.cend(), 0LL)
                           / roundTripTimes.size();
    result->setDetail(QStringLiteral("minRTT"), minimum);
    result->setDetail(QStringLiteral("maxRTT"), maximum);
    result->setDetail(QStringLiteral("avgRTT"), average);
    result->setDetail(QStringLiteral("rttList"), QVariant::fromValue(roundTripTimes));
    result->setSuccess(true);
    result->setSummary(QStringLiteral("Ping 成功: %1 (%2), 平均 %3ms, 丢包率 %4%")
                           .arg(host, resolvedIp)
                           .arg(average)
                           .arg(lossRate, 0, 'f', 1));
}

} // namespace

DiagResult pingProcessResult(const QString &host,
                             const QString &resolvedIp,
                             const QString &output,
                             int exitCode)
{
    DiagResult result;
    result.setDetail(QStringLiteral("processExitCode"), exitCode);
    if (exitCode != 0 && exitCode != 1) {
        result.setSuccess(false);
        result.setSummary(QStringLiteral("Ping 命令失败: %1").arg(host));
        result.setErrorString(QStringLiteral("Ping 退出码 %1").arg(exitCode));
    } else {
        parsePingOutput(&result, host, resolvedIp, output);
    }
    return result;
}

} // namespace QCurl::Internal
