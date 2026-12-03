/**
 * @file QCNetworkDiagnosticsProcess.cpp
 * @brief 异步外部进程网络诊断实现。
 */

#include "QCNetworkDiagnostics.h"
#include "private/QCNetworkDiagnosticKeys_p.h"
#include "private/QCNetworkDiagnosticsOperation_p.h"
#include "private/QCNetworkPing_p.h"

#include <QAbstractEventDispatcher>
#include <QHostAddress>
#include <QHostInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QThread>

#include <limits>
#include <utility>

namespace QCurl {

namespace {

using Internal::DiagnosticsOperation;

constexpr int kProcessGraceTimeoutMs           = 5000;
constexpr int kTracerouteProcessGraceTimeoutMs = 10000;

bool derivedTimeout(int timeoutMs, int multiplier, int graceMs, int *result)
{
    const qint64 value = (static_cast<qint64>(timeoutMs) * multiplier) + graceMs;
    if (value > std::numeric_limits<int>::max()) {
        return false;
    }
    *result = static_cast<int>(value);
    return true;
}

QFuture<DiagResult> configurationFailure(const QString &operation, const QString &host)
{
    DiagResult result;
    result.setSuccess(false);
    result.setSummary(QStringLiteral("%1 配置无效: %2").arg(operation, host));
    result.setErrorString(QStringLiteral("派生进程 deadline 超过 int 表达范围"));
    return Internal::finishedDiagnosticsFuture(std::move(result));
}

QFuture<DiagResult> dispatchFailure(const QString &operation, const QString &host)
{
    DiagResult result;
    result.setSuccess(false);
    result.setSummary(QStringLiteral("%1 无法调度: %2").arg(operation, host));
    result.setErrorString(QStringLiteral("DispatchFailed"));
    return Internal::finishedDiagnosticsFuture(std::move(result));
}

QList<QVariantMap> parseTracerouteOutput(const QString &output,
                                         const QString &resolvedIp,
                                         bool *reachedDestination)
{
    QList<QVariantMap> hops;
#ifdef Q_OS_WIN
    const QRegularExpression hopExpression(
        QStringLiteral("^\\s*(\\d+)\\s+((?:<1 ms|[*]|\\d+ ms)\\s+){3}\\s*([\\d.]+|\\*)"));
#else
    const QRegularExpression hopExpression(
        QStringLiteral("^\\s*(\\d+)\\s+(?:([^\\s()]+)\\s+)?\\(([^()]+)\\)"));
#endif
    const QHostAddress destination(resolvedIp);
    for (const QString &line : output.split(QLatin1Char('\n'))) {
        const QRegularExpressionMatch match = hopExpression.match(line);
        if (!match.hasMatch()) {
            continue;
        }

        const QString ip = match.captured(3).trimmed();
        const QHostAddress hopAddress(ip);
        QVariantMap hop;
        hop.insert(QStringLiteral("hopNumber"), match.captured(1).toInt());
#ifdef Q_OS_WIN
        hop.insert(QStringLiteral("ip"), ip == QStringLiteral("*") ? QStringLiteral("timeout") : ip);
        hop.insert(QStringLiteral("timeout"), ip == QStringLiteral("*"));
#else
        if (hopAddress.isNull()) {
            continue;
        }
        hop.insert(QStringLiteral("hostname"), match.captured(2));
        hop.insert(QStringLiteral("ip"), ip);
        hop.insert(QStringLiteral("timeout"), false);
        const QRegularExpression rttExpression(QStringLiteral("([0-9.]+)\\s*ms"));
        QRegularExpressionMatchIterator rttMatches = rttExpression.globalMatch(line);
        QList<qint64> roundTripTimes;
        while (rttMatches.hasNext()) {
            roundTripTimes.append(static_cast<qint64>(rttMatches.next().captured(1).toDouble()));
        }
        if (roundTripTimes.size() >= 3) {
            hop.insert(QStringLiteral("rtt1"), roundTripTimes.at(0));
            hop.insert(QStringLiteral("rtt2"), roundTripTimes.at(1));
            hop.insert(QStringLiteral("rtt3"), roundTripTimes.at(2));
            hop.insert(QStringLiteral("avgRTT"),
                       (roundTripTimes.at(0) + roundTripTimes.at(1) + roundTripTimes.at(2)) / 3);
        }
#endif
        *reachedDestination = *reachedDestination || hopAddress == destination;
        hops.append(std::move(hop));
    }
    return hops;
}

class ProcessDiagnostics final : public QObject
{
    Q_OBJECT

public:
    ProcessDiagnostics(DiagnosticsOperation *state,
                       QString operation,
                       QString host,
                       QCNetworkDiagnosticsOptions options,
                       bool traceroute)
        : QObject(state)
        , m_state(state)
        , m_operation(std::move(operation))
        , m_host(std::move(host))
        , m_options(std::move(options))
        , m_traceroute(traceroute)
    {}

    void start()
    {
        m_lookupId = QHostInfo::lookupHost(m_host, this, [this](const QHostInfo &info) {
            m_lookupId = -1;
            if (m_state->isFinished()) {
                return;
            }
            if (info.error() != QHostInfo::NoError || info.addresses().isEmpty()) {
                m_state->fail(QStringLiteral("%1 失败: 无法解析主机 %2").arg(m_operation, m_host),
                              info.errorString());
                return;
            }
            m_resolvedIp = info.addresses().first().toString();
            startProcess();
        });
    }

    void stop()
    {
        if (m_lookupId >= 0) {
            QHostInfo::abortHostLookup(m_lookupId);
            m_lookupId = -1;
        }
        if (m_process && m_process->state() != QProcess::NotRunning) {
            m_process->kill();
        }
    }

private:
    Q_DISABLE_COPY_MOVE(ProcessDiagnostics)

    void startProcess()
    {
        m_process = new QProcess(this);
#ifdef Q_OS_LINUX
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
        m_process->setProcessEnvironment(environment);
#endif
        QObject::connect(m_process,
                         &QProcess::errorOccurred,
                         this,
                         [this](QProcess::ProcessError error) {
                             if (m_state->isFinished() || error != QProcess::FailedToStart) {
                                 return;
                             }
                             m_state->fail(QStringLiteral("%1 失败: %2").arg(m_operation, m_host),
                                           m_process->errorString());
                         });
        QObject::connect(m_process,
                         qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
                         this,
                         [this](int exitCode, QProcess::ExitStatus exitStatus) {
                             if (m_state->isFinished()) {
                                 return;
                             }
                             finishProcess(exitCode, exitStatus);
                         });

        QString program;
        QStringList arguments;
        buildCommand(&program, &arguments);
        m_process->start(program, arguments);
    }

    void buildCommand(QString *program, QStringList *arguments) const
    {
        const int timeoutMs = Internal::diagnosticsTimeoutMs(m_options);
#ifdef Q_OS_WIN
        *program = m_traceroute ? QStringLiteral("tracert") : QStringLiteral("ping");
        if (m_traceroute) {
            *arguments << QStringLiteral("-h") << QString::number(m_options.tracerouteMaxHops());
        } else {
            *arguments << QStringLiteral("-n") << QString::number(m_options.pingCount());
        }
        *arguments << QStringLiteral("-w") << QString::number(timeoutMs) << m_resolvedIp;
#else
        *program = m_traceroute ? QStringLiteral("traceroute") : QStringLiteral("ping");
        if (m_traceroute) {
            *arguments << QStringLiteral("-m") << QString::number(m_options.tracerouteMaxHops());
        } else {
            *arguments << QStringLiteral("-c") << QString::number(m_options.pingCount());
        }
        *arguments << (m_traceroute ? QStringLiteral("-w") : QStringLiteral("-W"))
                   << QString::number(timeoutMs / 1000.0, 'f', 3) << m_resolvedIp;
#endif
    }

    void finishProcess(int exitCode, QProcess::ExitStatus exitStatus)
    {
        const QString output        = QString::fromLocal8Bit(m_process->readAllStandardOutput());
        const QString standardError = QString::fromLocal8Bit(m_process->readAllStandardError());
        DiagResult result;
        if (!m_traceroute && exitStatus == QProcess::NormalExit) {
            result = Internal::pingProcessResult(m_host, m_resolvedIp, output, exitCode);
        }
        result.setDetail(QCurl::Internal::diagnostickeys::kHost, m_host);
        result.setDetail(QCurl::Internal::diagnostickeys::kResolvedIp, m_resolvedIp);
        result.setDetail(QStringLiteral("processExitCode"), exitCode);
        result.setDetail(QStringLiteral("processExitStatus"), int(exitStatus));
        result.setDetail(QStringLiteral("arguments"), m_process->arguments());
        if (!standardError.isEmpty()) {
            result.setDetail(QStringLiteral("standardError"), standardError);
        }
        if (exitStatus != QProcess::NormalExit) {
            result.setSuccess(false);
            result.setSummary(QStringLiteral("%1 失败: %2").arg(m_operation, m_host));
            result.setErrorString(QStringLiteral("诊断进程异常退出"));
        } else if (m_traceroute && exitCode != 0) {
            result.setSuccess(false);
            result.setSummary(QStringLiteral("%1 失败: %2").arg(m_operation, m_host));
            result.setErrorString(
                QStringLiteral("Traceroute 命令执行失败（退出码 %1）").arg(exitCode));
        } else if (m_traceroute) {
            finishTraceroute(&result, output);
        }
        m_state->finish(std::move(result));
    }

    void finishTraceroute(DiagResult *result, const QString &output) const
    {
        bool reachedDestination       = false;
        const QList<QVariantMap> hops = parseTracerouteOutput(output,
                                                              m_resolvedIp,
                                                              &reachedDestination);
        result->setDetail(QStringLiteral("hops"), QVariant::fromValue(hops));
        result->setDetail(QStringLiteral("totalHops"), hops.size());
        result->setDetail(QStringLiteral("reachedDestination"), reachedDestination);
        result->setSuccess(!hops.isEmpty());
        result->setSummary(!hops.isEmpty() ? QStringLiteral("Traceroute 完成: %1 (%2), 共 %3 跳")
                                                 .arg(m_host, m_resolvedIp)
                                                 .arg(hops.size())
                                           : QStringLiteral("Traceroute 失败: %1").arg(m_host));
        if (hops.isEmpty()) {
            result->setErrorString(QStringLiteral("无法解析路由信息"));
        }
    }

    DiagnosticsOperation *m_state;
    QString m_operation;
    QString m_host;
    QCNetworkDiagnosticsOptions m_options;
    bool m_traceroute = false;
    int m_lookupId    = -1;
    QString m_resolvedIp;
    QProcess *m_process = nullptr;
};

QFuture<DiagResult> startProcessDiagnostics(const QString &operation,
                                            const QString &host,
                                            const QCNetworkDiagnosticsOptions &options,
                                            QCNetworkCancelToken *cancelToken,
                                            bool traceroute)
{
    if (!QAbstractEventDispatcher::instance(QThread::currentThread())) {
        return dispatchFailure(operation, host);
    }

    const int multiplier = traceroute ? options.tracerouteMaxHops() : options.pingCount();
    const int grace      = traceroute ? kTracerouteProcessGraceTimeoutMs : kProcessGraceTimeoutMs;
    int deadline         = 0;
    const int timeout    = traceroute ? Internal::diagnosticsTimeoutMs(options)
                                      : qMax(1000, Internal::diagnosticsTimeoutMs(options));
    if (!derivedTimeout(timeout, multiplier, grace, &deadline)) {
        return configurationFailure(operation, host);
    }

    auto *state = new DiagnosticsOperation(operation, host, deadline, cancelToken);
    const QFuture<DiagResult> future = state->future();
    auto *sequence = new ProcessDiagnostics(state, operation, host, options, traceroute);
    state->setCancelHandler([sequence]() { sequence->stop(); });
    sequence->start();
    return future;
}

} // namespace

QFuture<DiagResult> QCNetworkDiagnostics::ping(const QString &host,
                                               const QCNetworkDiagnosticsOptions &options,
                                               QCNetworkCancelToken *cancelToken)
{
    return startProcessDiagnostics(QStringLiteral("Ping"), host, options, cancelToken, false);
}

QFuture<DiagResult> QCNetworkDiagnostics::traceroute(const QString &host,
                                                     const QCNetworkDiagnosticsOptions &options,
                                                     QCNetworkCancelToken *cancelToken)
{
    return startProcessDiagnostics(QStringLiteral("Traceroute"), host, options, cancelToken, true);
}

} // namespace QCurl

#include "QCNetworkDiagnosticsProcess.moc"
