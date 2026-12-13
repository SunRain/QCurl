/**
 * @file
 * @brief 验证应用级 QCurlRuntime 的单向关闭合同。
 */

#include "QCCurlHandleManager.h"
#include "QCCurlMultiManager.h"
#include "QCurlRuntime.h"
#include "private/QCCurlMultiDomain_p.h"
#include "private/QCCurlMultiManagerTestAccess_p.h"
#include "private/QCCurlMultiTransferRecord_p.h"
#include "private/QCurlRuntimeState_p.h"

#include <QAbstractEventDispatcher>
#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QSemaphore>
#include <QThread>
#include <QtTest/QtTest>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <dlfcn.h>
#include <future>
#include <memory>

using namespace QCurl;

namespace {

constexpr auto kScenarioEnvironment = "QCURL_RUNTIME_TEST_SCENARIO";

QCurlRuntime *s_registrationRuntime             = nullptr;
QCurlShutdownStartResult s_registrationShutdown = QCurlShutdownStartResult::InternalFailure;
bool s_failMultiCleanup                         = false;

#ifdef __GLIBC__
// 仅当前线程在隔离提交期间拒绝分配；其它用例仍使用同一 glibc heap。
thread_local bool s_refuseAllocation      = false;
thread_local int s_refusedAllocationCount = 0;
#endif

QCurlShutdownResult waitForShutdown(QCurlRuntime *runtime, qint64 timeoutMilliseconds)
{
    return std::async(std::launch::async,
                      [runtime, timeoutMilliseconds]() {
                          return runtime->shutdownAndWait(QDeadlineTimer(timeoutMilliseconds));
                      })
        .get();
}

/**
 * @brief 模拟具有独立 affinity thread 的 runtime participant。
 *
 * participant callback 故意捕获 `this`，用于验证 registration 注销后，已经排入 owner
 * thread 的旧 shutdown token 不会再调用对象。
 */
class RuntimeParticipantHarness final : public QObject
{
    Q_OBJECT

public:
    RuntimeParticipantHarness() = default;

    ~RuntimeParticipantHarness() override
    {
        Internal::unregisterRuntimeShutdownParticipant(m_registrationId);
        m_runtimeLease.reset();
    }

    /**
     * @brief 在当前 owner thread 注册 participant 并持有 runtime lease。
     * @param callbackCount shutdown callback 的调用计数器。
     * @return 有效 registration id；注册失败时返回 0。
     */
    [[nodiscard]] quint64 registerParticipant(std::atomic<int> *callbackCount)
    {
        Q_ASSERT(QThread::currentThread() == thread());
        m_runtimeLease = Internal::acquireRuntimeLease();
        if (!m_runtimeLease.isValid()) {
            return 0;
        }

        m_registrationId
            = Internal::registerRuntimeShutdownParticipant(this, [this, callbackCount]() {
                  callbackCount->fetch_add(1, std::memory_order_relaxed);
                  m_runtimeLease.reset();
              });
        return m_registrationId;
    }

private:
    Q_DISABLE_COPY_MOVE(RuntimeParticipantHarness)

    Internal::RuntimeLease m_runtimeLease;
    quint64 m_registrationId = 0;
};

} // namespace

// 在原生创建边界关闭 admission；不依赖日志过滤、定时器或线程调度。
extern "C" CURLM *curl_multi_init()
{
    if (auto *runtime = std::exchange(s_registrationRuntime, nullptr)) {
        s_registrationShutdown = runtime->beginShutdown();
    }
    using Init = CURLM *(*)();
    // 只转发到已链接的实现；按库名加载会混用 bundled 与系统 libcurl 的不透明句柄。
    static const auto init = reinterpret_cast<Init>(dlsym(RTLD_NEXT, "curl_multi_init"));
    if (!init) {
        qFatal("无法解析已链接的 curl_multi_init，原生生命周期夹具不可用");
    }
    return init();
}

// 链接级夹具只替换 cleanup 的失败结果，其余调用必须与创建句柄使用同一 libcurl。
extern "C" CURLMcode curl_multi_cleanup(CURLM *multi)
{
    if (s_failMultiCleanup) {
        return CURLM_INTERNAL_ERROR;
    }
    using Cleanup             = CURLMcode (*)(CURLM *);
    static const auto cleanup = reinterpret_cast<Cleanup>(dlsym(RTLD_NEXT, "curl_multi_cleanup"));
    if (!cleanup) {
        qFatal("无法解析已链接的 curl_multi_cleanup，原生生命周期夹具不可用");
    }
    return cleanup(multi);
}

#ifdef __GLIBC__
extern "C" void *__libc_malloc(size_t size) noexcept;
extern "C" void *__libc_calloc(size_t count, size_t size) noexcept;
extern "C" void *__libc_realloc(void *pointer, size_t size) noexcept;

extern "C" void *malloc(size_t size) noexcept
{
    if (s_refuseAllocation) {
        ++s_refusedAllocationCount;
        return nullptr;
    }
    return __libc_malloc(size);
}

extern "C" void *calloc(size_t count, size_t size) noexcept
{
    if (s_refuseAllocation) {
        ++s_refusedAllocationCount;
        return nullptr;
    }
    return __libc_calloc(count, size);
}

extern "C" void *realloc(void *pointer, size_t size) noexcept
{
    if (s_refuseAllocation) {
        ++s_refusedAllocationCount;
        return nullptr;
    }
    return __libc_realloc(pointer, size);
}
#endif

class tst_QCurlRuntime : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void runtimeShutdownContract_data();
    void runtimeShutdownContract();

private:
    void runInstanceTeardownScenario();
    void runControllerReplacementScenario();
    void runExternalUsersUnverifiedScenario(bool latePoison);
    void runWrongThreadScenario();
    void runTimeoutAndConcurrentShutdownScenario();
    void runParticipantFenceScenario();
    void runDomainInitFailureScenario(const QByteArray &failurePoint);
    void runPoisonScenario();
    void runRegistrationFailureScenario(bool poison);
    void runAllocationFreeQuarantineScenario();
};

void tst_QCurlRuntime::runRegistrationFailureScenario(bool poison)
{
    using Access = QCCurlMultiManagerTestAccess;
    QCurlRuntime runtime;
    QVERIFY(runtime.confirmExternalUsersStopped());
    s_registrationRuntime = &runtime;
    s_failMultiCleanup    = poison;
    const auto restore    = qScopeGuard([] {
        s_registrationRuntime = nullptr;
        s_failMultiCleanup    = false;
    });
    auto *engine          = Access::createManager();
    const auto destroy    = qScopeGuard([engine] { Access::destroyManager(engine); });
    QCOMPARE(s_registrationShutdown, QCurlShutdownStartResult::Started);
    QVERIFY(!engine->isReady());
    QVERIFY(!engine->initializationError().isEmpty());
    QCOMPARE(engine->isPoisonedForTest(), poison);
    QCOMPARE(Access::hasRuntimeLease(engine), poison);
    QVERIFY(!Access::domainReaperIsActive(engine));
    const auto domain = Access::baseDomain(engine);
    QCOMPARE(domain.expired(), !poison);
    if (poison) {
        QVERIFY(domain.lock()->multi);
        QCOMPARE(runtime.state(), QCurlRuntimeState::Failed);
        QCOMPARE(Internal::runtimeCleanupCountForTest(), 0);
    } else {
        QCOMPARE(waitForShutdown(&runtime, 1000), QCurlShutdownResult::Succeeded);
        QCOMPARE(Internal::runtimeCleanupCountForTest(), 1);
    }
}

void tst_QCurlRuntime::runAllocationFreeQuarantineScenario()
{
#ifdef __GLIBC__
    using Access = QCCurlMultiManagerTestAccess;
    QCurlRuntime runtime;
    auto *engine       = Access::createManager();
    const auto destroy = qScopeGuard([engine] { Access::destroyManager(engine); });
    QVERIFY(engine->isReady());
    QCCurlMultiManager::TransferToken token = 0;
    QString error;
    QVERIFY2(engine->addTransferForTest(&token, &error), qPrintable(error));
    auto unregistered = QSharedPointer<QCCurlMultiTransferRecord>::create(QCCurlHandleManager{});
    const auto domain = Access::baseDomain(engine);
    const auto store  = Access::shareStore(engine);
    engine->processUnknownDoneForTest();
    QVERIFY(engine->isPoisonedForTest());
    const int cleanupCount = QCCurlHandleManager::cleanupCountForTest();
    Internal::QCCurlShareCookieStore detachedStore(QThread::currentThread());
    s_refusedAllocationCount = 0;
    s_refuseAllocation       = true;
    detachedStore.makeNonCallable();
    Access::quarantineUnregisteredTransfer(engine, std::move(unregistered));
    Access::retainPoisonedGraph(engine);
    s_refuseAllocation = false;
    QCOMPARE(s_refusedAllocationCount, 0);
    const auto rejected = detachedStore.shutdownScopes();
    QCOMPARE(rejected.state, Internal::ShareCallState::NonCallable);
    QVERIFY(!rejected.message.isEmpty());
    QVERIFY(!unregistered);
    QCOMPARE(QCCurlMultiManager::quarantinedGraphCountForTest(), 2);
    QCOMPARE(QCCurlMultiManager::quarantinedPendingTransfersForTest(), 1);
    QVERIFY(QCCurlMultiManager::quarantineIsNonCallableForTest());
    QVERIFY(!domain.expired());
    QVERIFY(!store.isNull());
    QCOMPARE(QCCurlHandleManager::cleanupCountForTest(), cleanupCount);
    QCOMPARE(runtime.state(), QCurlRuntimeState::Failed);
    QCOMPARE(Internal::runtimeCleanupCountForTest(), 0);
#endif
}

void tst_QCurlRuntime::runtimeShutdownContract_data()
{
    QTest::addColumn<QByteArray>("scenario");
    const char *scenarios[] = {
        "instance-teardown",
        "controller-replacement",
        "external-users-unverified",
        "failure-is-terminal",
        "wrong-thread",
        "timeout-and-concurrent-shutdown",
        "participant-fence",
        "multi-init",
        "multi-callbacks",
        "poison",
        "registration-cleanup",
        "registration-poison",
#ifdef __GLIBC__
        "quarantine-no-allocation",
#endif
    };
    for (const char *scenario : scenarios) {
        QTest::newRow(scenario) << QByteArray(scenario);
    }
}

void tst_QCurlRuntime::runtimeShutdownContract()
{
    QFETCH(QByteArray, scenario);
    if (qgetenv(kScenarioEnvironment).isEmpty()) {
        QProcess process;
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QString::fromLatin1(kScenarioEnvironment), QString::fromLatin1(scenario));
        process.setProcessEnvironment(environment);
        process.start(QCoreApplication::applicationFilePath(),
                      {QStringLiteral("runtimeShutdownContract:") + QString::fromLatin1(scenario)});
        QVERIFY2(process.waitForFinished(30000), qPrintable(process.errorString()));
        const auto output = process.readAllStandardOutput() + process.readAllStandardError();
        QVERIFY2(process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0,
                 output.constData());
    } else if (scenario == QByteArrayLiteral("instance-teardown")) {
        runInstanceTeardownScenario();
    } else if (scenario == QByteArrayLiteral("controller-replacement")) {
        runControllerReplacementScenario();
    } else if (scenario == "external-users-unverified" || scenario == "failure-is-terminal") {
        runExternalUsersUnverifiedScenario(scenario == "failure-is-terminal");
    } else if (scenario == QByteArrayLiteral("wrong-thread")) {
        runWrongThreadScenario();
    } else if (scenario == QByteArrayLiteral("timeout-and-concurrent-shutdown")) {
        runTimeoutAndConcurrentShutdownScenario();
    } else if (scenario == QByteArrayLiteral("participant-fence")) {
        runParticipantFenceScenario();
    } else if (scenario == "multi-init" || scenario == "multi-callbacks") {
        runDomainInitFailureScenario(scenario == "multi-init" ? "init" : "callbacks");
    } else if (scenario == QByteArrayLiteral("poison")) {
        runPoisonScenario();
    } else if (scenario == "quarantine-no-allocation") {
        runAllocationFreeQuarantineScenario();
    } else if (scenario == "registration-cleanup" || scenario == "registration-poison") {
        runRegistrationFailureScenario(scenario == "registration-poison");
    } else {
        QFAIL("未知 QCurlRuntime 子进程场景");
    }
}

void tst_QCurlRuntime::runInstanceTeardownScenario()
{
    QCurlRuntime runtime;
    QVERIFY(runtime.isProcessOwner());
    QCOMPARE(runtime.state(), QCurlRuntimeState::Uninitialized);

    {
        QCCurlHandleManager first;
        QVERIFY2(first.isValid(), qPrintable(first.initializationError()));
    }

    QCOMPARE(Internal::runtimeCleanupCountForTest(), 0);
    QCCurlHandleManager second;
    QVERIFY2(second.isValid(), qPrintable(second.initializationError()));
    QCOMPARE(runtime.state(), QCurlRuntimeState::Running);
}

void tst_QCurlRuntime::runControllerReplacementScenario()
{
    {
        QCurlRuntime firstController;
        QVERIFY(firstController.isProcessOwner());
        QVERIFY(firstController.confirmExternalUsersStopped());
    }

    QCurlRuntime replacementController;
    QVERIFY(replacementController.isProcessOwner());
    QCOMPARE(replacementController.beginShutdown(),
             QCurlShutdownStartResult::ExternalUsersUnverified);
    QCOMPARE(replacementController.state(), QCurlRuntimeState::Failed);
    QCOMPARE(Internal::runtimeCleanupCountForTest(), 0);
}

void tst_QCurlRuntime::runExternalUsersUnverifiedScenario(bool latePoison)
{
    QCurlRuntime runtime;
    QCOMPARE(runtime.beginShutdown(), QCurlShutdownStartResult::ExternalUsersUnverified);
    QCOMPARE(runtime.state(), QCurlRuntimeState::Failed);
    if (latePoison) {
        const QString diagnostic = runtime.diagnostic();
        QVERIFY(!diagnostic.isEmpty());
        Internal::markRuntimePoisonedForTest(QStringLiteral("late poison"));
        QCOMPARE(runtime.state(), QCurlRuntimeState::Failed);
        QCOMPARE(runtime.diagnostic(), diagnostic);
    }
    QCOMPARE(waitForShutdown(&runtime, 1000), QCurlShutdownResult::ExternalUsersUnverified);
    QCOMPARE(Internal::runtimeCleanupCountForTest(), 0);
}

void tst_QCurlRuntime::runWrongThreadScenario()
{
    QCurlRuntime runtime;
    QVERIFY(runtime.confirmExternalUsersStopped());
    QCOMPARE(runtime.beginShutdown(), QCurlShutdownStartResult::Started);
    QCOMPARE(runtime.shutdownAndWait(QDeadlineTimer(1000)), QCurlShutdownResult::WrongThread);
    QCOMPARE(runtime.state(), QCurlRuntimeState::Stopping);
    QCOMPARE(waitForShutdown(&runtime, 1000), QCurlShutdownResult::Succeeded);
    QCOMPARE(Internal::runtimeCleanupCountForTest(), 1);
}

void tst_QCurlRuntime::runTimeoutAndConcurrentShutdownScenario()
{
    QCurlRuntime runtime;
    auto activeHandle = std::make_unique<QCCurlHandleManager>();
    QVERIFY2(activeHandle->isValid(), qPrintable(activeHandle->initializationError()));
    QVERIFY(runtime.confirmExternalUsersStopped());
    QCOMPARE(runtime.beginShutdown(), QCurlShutdownStartResult::Started);

    QCCurlHandleManager rejectedHandle;
    QVERIFY(!rejectedHandle.isValid());
    QVERIFY(rejectedHandle.initializationError().contains(QStringLiteral("Stopping")));
    QCOMPARE(waitForShutdown(&runtime, 10), QCurlShutdownResult::TimedOut);
    QCOMPARE(runtime.state(), QCurlRuntimeState::Stopping);

    activeHandle.reset();
    auto first = std::async(std::launch::async,
                            [&runtime]() { return runtime.shutdownAndWait(QDeadlineTimer(1000)); });
    auto second                        = std::async(std::launch::async, [&runtime]() {
        return runtime.shutdownAndWait(QDeadlineTimer(1000));
    });
    QList<QCurlShutdownResult> results = {first.get(), second.get()};
    std::sort(results.begin(), results.end());
    QCOMPARE(results.at(0), QCurlShutdownResult::Succeeded);
    QCOMPARE(results.at(1), QCurlShutdownResult::AlreadyStopped);
    QCOMPARE(Internal::runtimeCleanupCountForTest(), 1);
    QCOMPARE(runtime.state(), QCurlRuntimeState::Stopped);

    QCCurlHandleManager stoppedHandle;
    QVERIFY(!stoppedHandle.isValid());
    QVERIFY(stoppedHandle.initializationError().contains(QStringLiteral("Stopped")));
}

void tst_QCurlRuntime::runParticipantFenceScenario()
{
    QCurlRuntime runtime;
    QThread participantThread;
    auto *participant = new RuntimeParticipantHarness;
    participant->moveToThread(&participantThread);
    participantThread.start();

    std::atomic<int> callbackCount{0};
    quint64 registrationId = 0;
    QVERIFY(QMetaObject::invokeMethod(
        participant,
        [&]() { registrationId = participant->registerParticipant(&callbackCount); },
        Qt::BlockingQueuedConnection));
    QVERIFY(registrationId != 0);

    QSemaphore blockerEntered;
    QSemaphore releaseBlocker;
    QSemaphore participantDestroyed;
    QVERIFY(QMetaObject::invokeMethod(
        participant,
        [&]() {
            blockerEntered.release();
            releaseBlocker.acquire();
            delete participant;
            participantDestroyed.release();
        },
        Qt::QueuedConnection));
    blockerEntered.acquire();

    QVERIFY(runtime.confirmExternalUsersStopped());
    QCOMPARE(runtime.beginShutdown(), QCurlShutdownStartResult::Started);

    // beginShutdown() 已经排入旧 token；owner-thread 注销后，该 token 必须安全丢弃。
    releaseBlocker.release();
    participantDestroyed.acquire();

    QAbstractEventDispatcher *endpoint = participantThread.eventDispatcher();
    QVERIFY(endpoint);
    QVERIFY(QMetaObject::invokeMethod(endpoint, []() {}, Qt::BlockingQueuedConnection));
    QCOMPARE(callbackCount.load(std::memory_order_relaxed), 0);
    QCOMPARE(waitForShutdown(&runtime, 1000), QCurlShutdownResult::Succeeded);
    QCOMPARE(Internal::runtimeCleanupCountForTest(), 1);

    participantThread.quit();
    QVERIFY(participantThread.wait(1000));
}

void tst_QCurlRuntime::runDomainInitFailureScenario(const QByteArray &failurePoint)
{
    QCurlRuntime runtime;
    QVERIFY(qputenv("QCURL_TEST_FORCE_MULTI_FAILURE", failurePoint));
    auto *engine = QCCurlMultiManager::instance();
    QVERIFY(!engine->isReady());
    QVERIFY(!engine->initializationError().isEmpty());
    QCOMPARE(runtime.state(), QCurlRuntimeState::Running);
    QVERIFY(runtime.confirmExternalUsersStopped());
    QCOMPARE(runtime.beginShutdown(), QCurlShutdownStartResult::Started);

    // 等待在协调线程执行，owner thread 继续处理事件且其 thread_local manager 仍存活。
    auto waiter = std::async(std::launch::async, [&runtime]() {
        return runtime.shutdownAndWait(QDeadlineTimer(2000));
    });
    QTRY_VERIFY_WITH_TIMEOUT(waiter.wait_for(std::chrono::milliseconds(0))
                                 == std::future_status::ready,
                             3000);
    QCOMPARE(waiter.get(), QCurlShutdownResult::Succeeded);
    QCOMPARE(Internal::runtimeCleanupCountForTest(), 1);
}

void tst_QCurlRuntime::runPoisonScenario()
{
    QCurlRuntime runtime;
    QCCurlHandleManager activeHandle;
    QVERIFY(activeHandle.isValid());
    Internal::markRuntimePoisonedForTest(QStringLiteral("forced poison"));
    QCOMPARE(runtime.state(), QCurlRuntimeState::Failed);
    QCOMPARE(waitForShutdown(&runtime, 1000), QCurlShutdownResult::Poison);
    QCOMPARE(Internal::runtimeCleanupCountForTest(), 0);
}

QTEST_GUILESS_MAIN(tst_QCurlRuntime)
#include "tst_QCurlRuntime.moc"
