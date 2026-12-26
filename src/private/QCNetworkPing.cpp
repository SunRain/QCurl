#include "QCNetworkPing_p.h"

#include <QRegularExpression>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>

namespace QCurl::Internal {
namespace {

std::optional<QPair<int, int>> pingPacketCounts(const QString &output)
{
    static const std::array<QRegularExpression, 3> kPacketCountExpressions{
        QRegularExpression(QStringLiteral(
                               "(\\d+) packets transmitted, (\\d+) (?:packets )?received"),
                           QRegularExpression::CaseInsensitiveOption),
        QRegularExpression(QStringLiteral("Sent\\s*=\\s*(\\d+),\\s*Received\\s*=\\s*(\\d+)"),
                           QRegularExpression::CaseInsensitiveOption),
        QRegularExpression(QStringLiteral("已发送\\s*=\\s*(\\d+)[,，]\\s*已接收\\s*=\\s*(\\d+)"),
                           QRegularExpression::CaseInsensitiveOption)};
    for (const auto &expression : kPacketCountExpressions) {
        const auto match = expression.match(output);
        if (!match.hasMatch()) {
            continue;
        }
        bool sentOk        = false;
        bool receivedOk    = false;
        const int sent     = match.captured(1).toInt(&sentOk);
        const int received = match.captured(2).toInt(&receivedOk);
        if (sentOk && receivedOk && sent > 0 && received >= 0 && received <= sent) {
            return QPair<int, int>{sent, received};
        }
    }
    return std::nullopt;
}

QList<qint64> pingRoundTripTimes(const QString &output)
{
    static const QRegularExpression kRttExpression(QStringLiteral(
                                                       "(?:time|时间)[=<](\\d+(?:\\.\\d+)?)\\s*ms"),
                                                   QRegularExpression::CaseInsensitiveOption);
    // qint64 最大值转为 double 会向上舍入；2^63 必须作为排他的转换上界。
    constexpr double kRttUpperBound = -static_cast<double>(std::numeric_limits<qint64>::min());
    QList<qint64> roundTripTimes;
    auto matches = kRttExpression.globalMatch(output);
    while (matches.hasNext()) {
        bool ok          = false;
        const double rtt = matches.next().captured(1).toDouble(&ok);
        if (!ok || !std::isfinite(rtt) || rtt < 0.0 || rtt >= kRttUpperBound) {
            return {};
        }
        roundTripTimes.append(static_cast<qint64>(rtt));
    }
    return roundTripTimes;
}

qint64 averageRoundTripTime(const QList<qint64> &roundTripTimes)
{
    const qint64 count = roundTripTimes.size();
    qint64 average     = 0;
    qint64 remainder   = 0;
    // 输入非空且均为非负整数；先分商余数，避免合法 RTT 的总和溢出。
    for (const qint64 rtt : roundTripTimes) {
        average += rtt / count;
        const qint64 sampleRemainder = rtt % count;
        if (remainder >= count - sampleRemainder) {
            ++average;
            remainder -= count - sampleRemainder;
        } else {
            remainder += sampleRemainder;
        }
    }
    return average;
}

void parsePingOutput(DiagResult *result,
                     const QString &host,
                     const QString &resolvedIp,
                     const QString &output)
{
    const auto counts = pingPacketCounts(output);
    if (!counts) {
        result->setSuccess(false);
        result->setSummary(QStringLiteral("Ping failed: %1").arg(host));
        result->setErrorString(QStringLiteral("Failed to parse Ping packet statistics"));
        return;
    }
    const auto roundTripTimes = pingRoundTripTimes(output);

    const int received    = counts->second;
    const int lost        = counts->first - received;
    const double lossRate = (lost * 100.0) / counts->first;
    result->setDetail(QStringLiteral("packetsSent"), counts->first);
    result->setDetail(QStringLiteral("packetsReceived"), received);
    result->setDetail(QStringLiteral("packetsLost"), lost);
    result->setDetail(QStringLiteral("lossRate"), lossRate);

    if (received == 0 || roundTripTimes.isEmpty()) {
        result->setSuccess(false);
        result->setSummary(received == 0
                               ? QStringLiteral("Ping failed: %1, 100% packet loss").arg(host)
                               : QStringLiteral("Ping failed: %1").arg(host));
        result->setErrorString(received == 0 ? QStringLiteral("All ICMP packets were lost")
                                             : QStringLiteral("Failed to parse Ping RTT"));
        return;
    }

    const qint64 minimum = *std::min_element(roundTripTimes.cbegin(), roundTripTimes.cend());
    const qint64 maximum = *std::max_element(roundTripTimes.cbegin(), roundTripTimes.cend());
    const qint64 average = averageRoundTripTime(roundTripTimes);
    result->setDetail(QStringLiteral("minRTT"), minimum);
    result->setDetail(QStringLiteral("maxRTT"), maximum);
    result->setDetail(QStringLiteral("avgRTT"), average);
    result->setDetail(QStringLiteral("rttList"), QVariant::fromValue(roundTripTimes));
    result->setSuccess(true);
    result->setSummary(QStringLiteral("Ping succeeded: %1 (%2), average %3ms, packet loss %4%")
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
        result.setSummary(QStringLiteral("Ping command failed: %1").arg(host));
        result.setErrorString(QStringLiteral("Ping exit code %1").arg(exitCode));
    } else {
        parsePingOutput(&result, host, resolvedIp, output);
    }
    return result;
}

} // namespace QCurl::Internal
