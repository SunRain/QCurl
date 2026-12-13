#include "QCNetworkCancelToken.h"
#include "QCNetworkDiagnostics.h"
#include "private/QCNetworkDiagnosticsOperation_p.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QProcess>
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <functional>
#include <memory>
#include <sys/wait.h>
#include <thread>

using namespace QCurl;

namespace {

QSemaphore reaperRelease;
std::atomic<bool> reaperEntered     = false;
QCNetworkCancelToken *startingToken = nullptr;
QString startingMarker;
bool cancelledWhileStarting = false;

void blockReaper()
{
    reaperEntered.store(true);
    reaperRelease.acquire();
}

bool waitForProcessDestruction()
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (Internal::activeDiagnosticsProcessesForTest() != 0 && elapsed.elapsed() < 3000) {
        QThread::msleep(1);
    }
    return Internal::activeDiagnosticsProcessesForTest() == 0;
}

void cancelStartingProcess(QProcess *process)
{
    const auto pid = static_cast<pid_t>(process->processId());
    if (process->state() != QProcess::Starting || pid <= 0 || ::kill(pid, 0) != 0) {
        return;
    }
    QFile marker(startingMarker);
    const auto contents = QByteArray::number(pid) + '\n';
    if (!marker.open(QIODevice::WriteOnly) || marker.write(contents) != contents.size()) {
        qFatal("无法记录 Starting 进程的 native PID");
    }
    marker.close();
    cancelledWhileStarting = startingToken->cancel()
                             == QCNetworkCancelToken::CommandResult::Applied;
    QCoreApplication::quit();
}

void quitOwner(QObject *context)
{
    if (context->thread() == QCoreApplication::instance()->thread()) {
        QCoreApplication::quit();
    } else {
        context->thread()->quit();
    }
}

QFuture<DiagResult> startDiagnostics(QObject *context,
                                     const QString &marker,
                                     bool traceroute,
                                     QCNetworkCancelToken *token   = nullptr,
                                     std::function<void()> started = {})
{
    QCNetworkDiagnosticsOptions options;
    if (!options.setTimeout(std::chrono::seconds(30)) || !options.setPingCount(1)) {
        qFatal("诊断关闭夹具配置失败");
    }
    auto future = traceroute
                      ? QCNetworkDiagnostics::traceroute(QStringLiteral("127.0.0.1"), options, token)
                      : QCNetworkDiagnostics::ping(QStringLiteral("127.0.0.1"), options, token);
    auto *poll = new QTimer(context);
    QObject::connect(poll, &QTimer::timeout, context, [context, marker, poll, started] {
        if (QFile::exists(marker)) {
            poll->stop();
            if (started) {
                started();
            } else {
                quitOwner(context);
            }
        }
    });
    poll->start(10);
    QTimer::singleShot(3000, context, [context] { quitOwner(context); });
    return future;
}

bool verifyNonBlockingCancellation(const QString &marker,
                                   bool traceroute,
                                   QFuture<DiagResult> *future)
{
    QObject context;
    QCNetworkCancelToken token;
    QSemaphore completed;
    std::atomic<bool> watchdogExpired = false;
    bool heartbeat                    = false;
    QTimer heartbeatTimer;
    QObject::connect(&heartbeatTimer, &QTimer::timeout, &context, [&] {
        if (!reaperEntered.load()) {
            return;
        }
        heartbeatTimer.stop();
        heartbeat = true;
        reaperRelease.release();
        completed.release();
        QCoreApplication::quit();
    });
    Internal::setDiagnosticsProcessReaperHookForTest(&blockReaper);
    std::thread watchdog([&] {
        if (!completed.tryAcquire(1, 2000)) {
            watchdogExpired.store(true);
            reaperRelease.release();
            QCoreApplication::quit();
        }
    });
    *future = startDiagnostics(&context, marker, traceroute, &token, [&] {
        const auto result = token.cancel();
        if (result != QCNetworkCancelToken::CommandResult::Applied) {
            qFatal("诊断取消未被接受");
        }
        // 确认收割线程已经进入门闩后，owner 仍须处理事件才能解除门闩。
        heartbeatTimer.start(1);
    });
    QCoreApplication::exec();
    watchdog.join();
    const bool released = waitForProcessDestruction();
    Internal::setDiagnosticsProcessReaperHookForTest(nullptr);
    return released && heartbeat && reaperEntered.load() && !watchdogExpired.load();
}

bool verifyGlobalPoolIsolation(const QString &marker, bool traceroute, QFuture<DiagResult> *future)
{
    QObject context;
    QCNetworkCancelToken token;
    QSemaphore entered;
    QSemaphore release;
    auto *pool = QThreadPool::globalInstance();
    pool->setMaxThreadCount(1);
    bool isolated = false;
    *future       = startDiagnostics(&context, marker, traceroute, &token, [&] {
        pool->start([&] {
            entered.release();
            release.acquire();
        });
        if (!entered.tryAcquire(1, 1000)) {
            qFatal("诊断关闭夹具未能占满全局线程池");
        }
        if (token.cancel() != QCNetworkCancelToken::CommandResult::Applied) {
            qFatal("诊断取消未被接受");
        }
        // 调用方可清空自己的待执行任务，但不能丢弃诊断进程的最终回收责任。
        pool->clear();
        isolated = waitForProcessDestruction();
        release.release();
        if (!pool->waitForDone(3000)) {
            qFatal("全局线程池夹具未能退出");
        }
        QCoreApplication::quit();
    });
    QCoreApplication::exec();
    std::printf("reaped_while_global_pool_saturated=%d\n", isolated);
    return isolated;
}

bool verifyStartingCancellation(const QString &marker, bool traceroute, QFuture<DiagResult> *future)
{
    QObject context;
    QCNetworkCancelToken token;
    startingToken  = &token;
    startingMarker = marker;
    Internal::setDiagnosticsProcessStartHookForTest(&cancelStartingProcess);
    *future = startDiagnostics(&context, marker, traceroute, &token);
    QCoreApplication::exec();
    Internal::setDiagnosticsProcessStartHookForTest(nullptr);
    startingToken = nullptr;
    std::printf("cancelled_while_starting=%d\n", cancelledWhileStarting);
    return cancelledWhileStarting;
}

bool verifyWorkerApplicationShutdown(std::unique_ptr<QCoreApplication> &application,
                                     const QString &marker,
                                     bool traceroute,
                                     QFuture<DiagResult> *future)
{
    QThread ownerThread;
    auto *context = new QObject;
    context->moveToThread(&ownerThread);
    QSemaphore started;
    QSemaphore release;
    QObject::connect(&ownerThread, &QThread::finished, context, &QObject::deleteLater);
    QObject::connect(&ownerThread, &QThread::started, context, [&] {
        *future = startDiagnostics(context, marker, traceroute, nullptr, [&] {
            started.release();
            // 排队到主线程，确保先退出并析构应用，再让已有 worker 操作执行关闭。
            QMetaObject::invokeMethod(application.get(),
                                      &QCoreApplication::quit,
                                      Qt::QueuedConnection);
            release.acquire();
            ownerThread.quit();
        });
    });
    QTimer::singleShot(4000, application.get(), &QCoreApplication::quit);
    ownerThread.start();
    application->exec();
    const bool childStarted = started.tryAcquire();
    application.reset();
    release.release();
    if (!ownerThread.wait(5000)) {
        qFatal("应用退出后的诊断 owner 线程关闭超时");
    }
    return childStarted;
}

int inspectShutdown(const QFuture<DiagResult> &future, const QString &marker)
{
    // 先观察库的收割结果，再做失败兜底；测试不能抢先 waitpid 使泄漏反例变绿。
    const bool reaperFinished = waitForProcessDestruction();
    QFile file(marker);
    bool validPid          = false;
    const qint64 pid       = file.open(QIODevice::ReadOnly)
                                 ? file.readAll().trimmed().toLongLong(&validPid)
                                 : 0;
    errno                  = 0;
    const bool childReaped = validPid && pid > 0 && ::kill(static_cast<pid_t>(pid), 0) == -1
                             && errno == ESRCH;
    const int liveObjects  = Internal::activeDiagnosticsProcessesForTest();
    const bool finished    = future.isFinished();
    const int results      = finished ? future.resultCount() : 0;
    const bool cancelled   = results == 1
                             && future.result().errorString() == QStringLiteral("Cancelled")
                             && future.result().timestamp().isValid();
    std::printf("finished=%d results=%d cancelled=%d child_reaped=%d live_objects=%d\n",
                finished,
                results,
                cancelled,
                childReaped,
                liveObjects);
    if (validPid && pid > 0 && !childReaped) {
        ::kill(static_cast<pid_t>(pid), SIGKILL);
        int status = 0;
        ::waitpid(static_cast<pid_t>(pid), &status, 0);
    }
    return reaperFinished && cancelled && childReaped && liveObjects == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char **argv)
{
    auto application = std::make_unique<QCoreApplication>(argc, argv);
    if (argc != 4) {
        return 2;
    }
    const QString mode    = QString::fromLocal8Bit(argv[1]);
    const QString marker  = QString::fromLocal8Bit(argv[2]);
    const bool traceroute = QByteArray(argv[3]) == QByteArrayLiteral("traceroute");
    QFuture<DiagResult> future;
    bool responsive = true;
    if (mode == QStringLiteral("cancel")) {
        responsive = verifyNonBlockingCancellation(marker, traceroute, &future);
    } else if (mode == QStringLiteral("saturated")) {
        responsive = verifyGlobalPoolIsolation(marker, traceroute, &future);
    } else if (mode == QStringLiteral("starting")) {
        responsive = verifyStartingCancellation(marker, traceroute, &future);
    } else if (mode == QStringLiteral("application-worker")) {
        responsive = verifyWorkerApplicationShutdown(application, marker, traceroute, &future);
    } else if (mode == QStringLiteral("thread")) {
        QThread ownerThread;
        auto *context = new QObject;
        context->moveToThread(&ownerThread);
        QObject::connect(&ownerThread, &QThread::finished, context, &QObject::deleteLater);
        QObject::connect(&ownerThread, &QThread::started, context, [&] {
            future = startDiagnostics(context, marker, traceroute);
        });
        ownerThread.start();
        if (!ownerThread.wait(5000)) {
            qFatal("诊断 owner 线程关闭超时");
        }
    } else if (mode == QStringLiteral("application")) {
        QObject context;
        future = startDiagnostics(&context, marker, traceroute);
        if (application->exec() != 0) {
            return 3;
        }
        // 在应用真正析构后取证，不能靠测试显式等待某个线程池代替库的关闭责任。
        application.reset();
    } else {
        return 2;
    }
    const int result = inspectShutdown(future, marker);
    return responsive ? result : 4;
}
