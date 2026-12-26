#include "CurlFeatureProbe.h"
#include "QCNetworkAccessManager.h"
#include "QCNetworkDefaultLogger.h"
#include "QCNetworkDownloadToDeviceJob.h"
#include "QCNetworkMemoryCache.h"
#include "QCNetworkMiddleware.h"
#include "QCNetworkMockHandler.h"
#include "QCNetworkProxyConfig.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkResumableDownloadJob.h"
#include "QCNetworkTransferJob.h"
#include "middleware_lifetime_test_support.h"
#include "qcnetwork_mock_test_support.h"
#include "qcurl_http_script_server.h"

#include <QBuffer>
#include <QEventLoop>
#include <QFile>
#include <QPointer>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <curl/curl.h>
#include <memory>

using namespace QCurl;

namespace {

void prepareReturnedReply(QCNetworkAccessManager *manager,
                          QCNetworkMemoryCache *cache,
                          QCNetworkMockHandler *mock,
                          QCNetworkRequest *request,
                          int mode)
{
    if (mode == 1) {
        mock->mockResponse(HttpMethod::Get, request->url(), "ok", 200);
        TestSupport::setMockHandler(*manager, mock);
    }
    if (mode == 2) {
        manager->setCache(cache);
        auto *first = manager->get(*request);
        QSignalSpy firstDone(first, &QCNetworkReply::finished);
        QVERIFY(firstDone.wait());
        QCOMPARE(first->error(), NetworkError::NoError);
        delete first;
    }
    if (mode == 3) {
        request->setUrl(QUrl(QStringLiteral("file:///invalid")));
    }
}

void verifyReturnedReply(QCNetworkReply *reply, QCNetworkAccessManager *manager, int mode)
{
    QVERIFY(reply);
    QCOMPARE(reply->parent(), manager);
    QVERIFY(!reply->isFinished());
    QVERIFY(!reply->diagnosticCurlCode());
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    QSignalSpy failed(reply, &QCNetworkReply::errorOccurred);
    QVERIFY(finished.wait());
    const auto expectedNative = mode == 0 ? std::optional<int>(CURLE_OK) : std::optional<int>();
    QCOMPARE(finished.size(), 1);
    QCOMPARE(failed.size(), mode >= 3 ? 1 : 0);
    QCOMPARE(reply->error() == NetworkError::NoError, mode < 3);
    QCOMPARE(reply->diagnosticCurlCode(), expectedNative);
    reply->cancel();
    reply->execute();
    QCoreApplication::processEvents();
    QCOMPARE(finished.size(), 1);
    QCOMPARE(reply->diagnosticCurlCode(), expectedNative);
}

struct CreationObservation
{
    QPointer<QCNetworkReply> reply;
    std::unique_ptr<QSignalSpy> finished;
    std::unique_ptr<QSignalSpy> cancelled;
    std::unique_ptr<QSignalSpy> failed;
    int nestedReplyCompletions = -1;
    bool nestedJobFinished     = true;
};

void observeCreationReply(CreationObservation *observation, QCNetworkReply *reply)
{
    observation->reply     = reply;
    observation->finished  = std::make_unique<QSignalSpy>(reply, &QCNetworkReply::finished);
    observation->cancelled = std::make_unique<QSignalSpy>(reply, &QCNetworkReply::cancelled);
    observation->failed    = std::make_unique<QSignalSpy>(reply, &QCNetworkReply::errorOccurred);
}

void stopCreatingDownload(QCNetworkReply *reply,
                          QCNetworkTransferJob *job,
                          std::unique_ptr<QBuffer> *destination,
                          int action,
                          CreationObservation *observation)
{
    QCOMPARE(job->reply(), reply);
    if (action == 4) {
        reply->abortWithError(NetworkError::InvalidRequest, QStringLiteral("创建钩子拒绝请求"));
    }
    if (action != 1 && action != 5) {
        reply->cancel();
        QVERIFY(reply->isFinished());
        QCOMPARE(reply->error(),
                 action == 4 ? NetworkError::InvalidRequest : NetworkError::OperationCancelled);
    }
    if (action == 1 || action == 2 || action == 3) {
        (*destination)->close();
    }
    if (action == 5 || action == 6) {
        destination->reset();
    }
    QEventLoop nested;
    QTimer::singleShot(0, &nested, &QEventLoop::quit);
    nested.exec();
    observation->nestedReplyCompletions = observation->finished->size();
    observation->nestedJobFinished      = job->isFinished();
}

void installDownloadCreationHooks(QCNetworkAccessManager *manager,
                                  std::unique_ptr<QBuffer> *destination,
                                  QCNetworkTransferJob *job,
                                  int action,
                                  CreationObservation *early,
                                  CreationObservation *late,
                                  MiddlewareLifetimeTestSupport::CallbackMiddleware *stopper,
                                  MiddlewareLifetimeTestSupport::CallbackMiddleware *observer)
{
    stopper->created = [=](QCNetworkReply *reply) {
        observeCreationReply(early, reply);
        if (action != 3) {
            stopCreatingDownload(reply, job, destination, action, early);
        }
    };
    observer->created = [=](QCNetworkReply *reply) {
        QCOMPARE(job->reply(), reply);
        observeCreationReply(late, reply);
    };
    manager->addMiddleware(stopper);
    manager->addMiddleware(observer);
    if (action == 3) {
        QObject::connect(manager,
                         &QCNetworkAccessManager::schedulerRequestQueued,
                         manager,
                         [=](QCNetworkReply *reply) {
                             stopCreatingDownload(reply, job, destination, action, early);
                             QCOMPARE(late->finished->size(), 0);
                         });
    }
}

void verifyCreationObservation(const CreationObservation &observation, NetworkError error)
{
    QVERIFY(observation.reply);
    QVERIFY(observation.finished && observation.finished->isValid());
    QCOMPARE(observation.finished->size(), 1);
    QCOMPARE(observation.cancelled->size(), error == NetworkError::OperationCancelled ? 1 : 0);
    QCOMPARE(observation.failed->size(), error == NetworkError::OperationCancelled ? 0 : 1);
    QCOMPARE(observation.reply->error(), error);
    QVERIFY(!observation.reply->diagnosticCurlCode());
}

void observeCancellation(QObject *context, QCNetworkReply *reply, QStringList *notifications)
{
    QObject::connect(reply,
                     &QCNetworkReply::stateChanged,
                     context,
                     [notifications](ReplyState state) {
                         if (state == ReplyState::Cancelled) {
                             notifications->append(QStringLiteral("stateChanged"));
                         }
                     });
    QObject::connect(reply, &QCNetworkReply::cancelled, context, [notifications]() {
        notifications->append(QStringLiteral("cancelled"));
    });
    QObject::connect(reply, &QCNetworkReply::finished, context, [notifications]() {
        notifications->append(QStringLiteral("finished"));
    });
}

void cancelAndObserveCreation(QObject *context,
                              QCNetworkReply *reply,
                              QStringList *hookNotifications,
                              const QStringList *middlewareNotifications)
{
    observeCancellation(context, reply, hookNotifications);
    reply->cancel();
    QCOMPARE(reply->state(), ReplyState::Cancelled);
    QCOMPARE(reply->error(), NetworkError::OperationCancelled);
    QEventLoop nested;
    QTimer::singleShot(0, &nested, &QEventLoop::quit);
    nested.exec();
    QVERIFY(hookNotifications->isEmpty());
    QVERIFY(middlewareNotifications->isEmpty());
}

void installCreationLogging(QCNetworkAccessManager *manager,
                            QCNetworkDefaultLogger *logger,
                            MiddlewareLifetimeTestSupport::CallbackMiddleware *logging)
{
    logging->callback = [logger](int phase) {
        if (phase == 0 || phase == 2) {
            const auto category = phase == 0 ? QStringLiteral("Request")
                                             : QStringLiteral("Response");
            const auto result   = logger->log(NetworkLogLevel::Debug,
                                              category,
                                              QStringLiteral("creation cancellation"));
            QVERIFY(result.isSuccess());
        }
    };
    manager->addMiddleware(logging);
}

void verifyCreationLogs(QCNetworkDefaultLogger *logger)
{
    QStringList categories;
    for (const auto &entry : logger->entries()) {
        if (entry.category() == QStringLiteral("Request")
            || entry.category() == QStringLiteral("Response")) {
            categories.append(entry.category());
        }
    }
    QCOMPARE(categories, QStringList({QStringLiteral("Request"), QStringLiteral("Response")}));
}

void verifyDeferredCancellation(QCNetworkReply *reply,
                                const QStringList &hookNotifications,
                                const QStringList &middlewareNotifications)
{
    QVERIFY(hookNotifications.isEmpty());
    QVERIFY(middlewareNotifications.isEmpty());
    QCOMPARE(reply->state(), ReplyState::Cancelled);
    QCOMPARE(reply->error(), NetworkError::OperationCancelled);
    QVERIFY(reply->isFinished());
    QVERIFY(!reply->diagnosticCurlCode());
}

void verifySingleCreationCompletion(const QSignalSpy &done,
                                    const CreationObservation &early,
                                    const CreationObservation &late)
{
    QCoreApplication::processEvents();
    QCOMPARE(done.size(), 1);
    QCOMPARE(early.finished->size(), 1);
    QCOMPARE(late.finished->size(), 1);
}

} // namespace

class tst_QCNetworkCompletionContract : public QObject
{
    Q_OBJECT

public:
    tst_QCNetworkCompletionContract() = default;

private Q_SLOTS:
    void returnedReply_data();
    void returnedReply();
    void creationCancellation_data();
    void creationCancellation();
    void downloadJobCreationCancellation_data();
    void downloadJobCreationCancellation();
    void unconfirmedDownloadResponse_data();
    void unconfirmedDownloadResponse();
    void explicitCancellationIsSynchronous();
    void managerDestructionBeforeDispatch();
    void directDeletionOnFailure();
    void readyReadCancellationPreservesTerminal_data();
    void readyReadCancellationPreservesTerminal();
    void cacheServiceIsBorrowedAtEachCheckpoint_data();
    void cacheServiceIsBorrowedAtEachCheckpoint();
    void rejectsPreparedPolicy_data();
    void rejectsPreparedPolicy();

private:
    Q_DISABLE_COPY_MOVE(tst_QCNetworkCompletionContract)
};

void tst_QCNetworkCompletionContract::returnedReply_data()
{
    QTest::addColumn<int>("mode");
    QTest::newRow("network") << 0;
    QTest::newRow("mock") << 1;
    QTest::newRow("cache") << 2;
    QTest::newRow("invalid-url") << 3;
    QTest::newRow("invalid-method") << 4;
    QTest::newRow("capability-rejection") << 5;
}

void tst_QCNetworkCompletionContract::returnedReply()
{
    QFETCH(int, mode);
    HttpScriptServer server(
        {HttpScriptServer::response(200, "ok", "Cache-Control: max-age=300\r\n")});
    QVERIFY(server.start());
    QCNetworkMemoryCache cache;
    QCNetworkMockHandler mock;
    QCNetworkAccessManager manager;
    QCNetworkRequest request(server.url());
    prepareReturnedReply(&manager, &cache, &mock, &request, mode);
    QVERIFY(!QTest::currentTestFailed());
    const QByteArray oldVersion = qgetenv("QCURL_TEST_FORCE_RUNTIME_LIBCURL_VERSION_NUM");
    const auto restore          = qScopeGuard([oldVersion]() {
        qputenv("QCURL_TEST_FORCE_RUNTIME_LIBCURL_VERSION_NUM", oldVersion);
        CurlFeatureProbe::instance().refreshForTesting();
    });
    if (mode == 5) {
        qputenv("QCURL_TEST_FORCE_RUNTIME_LIBCURL_VERSION_NUM", "0x075400");
        CurlFeatureProbe::instance().refreshForTesting();
    }
    auto *reply = mode == 4 ? manager.sendCustomRequest(request, "bad\r\nmethod")
                            : manager.get(request);
    verifyReturnedReply(reply, &manager, mode);
    QVERIFY(!QTest::currentTestFailed());
    if (mode == 2) {
        QCOMPARE(server.requests().size(), 1);
    }
}

void tst_QCNetworkCompletionContract::creationCancellation_data()
{
    QTest::addColumn<bool>("observerFirst");
    QTest::addColumn<bool>("scheduled");
    for (bool observerFirst : {false, true}) {
        for (bool scheduled : {false, true}) {
            const auto row = QByteArray(observerFirst ? "observer-first" : "cancel-first")
                             + (scheduled ? "-scheduled" : "-direct");
            QTest::newRow(row) << observerFirst << scheduled;
        }
    }
}

void tst_QCNetworkCompletionContract::creationCancellation()
{
    QFETCH(bool, observerFirst);
    QFETCH(bool, scheduled);
    HttpScriptServer server({HttpScriptServer::response(200, "must-not-be-requested")});
    QVERIFY(server.start());

    QStringList hookNotifications;
    QStringList middlewareNotifications;
    QStringList callerNotifications;
    QStringList nestedNotifications;
    bool cancelledInCreatedHook            = false;
    QCNetworkDefaultLogger *capturedLogger = nullptr;
    const auto logger = QCNetworkLoggerHandle::createWithBorrow(&capturedLogger);
    capturedLogger->enableConsoleOutput(false);
    capturedLogger->setMinLogLevel(NetworkLogLevel::Debug);

    QCNetworkAccessManager manager;
    manager.setLogger(logger);
    manager.enableRequestScheduler(scheduled);
    MiddlewareLifetimeTestSupport::CallbackMiddleware logging;
    MiddlewareLifetimeTestSupport::CallbackMiddleware observer;
    MiddlewareLifetimeTestSupport::CallbackMiddleware canceller;
    installCreationLogging(&manager, capturedLogger, &logging);
    observer.created = [&](QCNetworkReply *reply) {
        observeCancellation(&manager, reply, &middlewareNotifications);
    };
    canceller.created = [&](QCNetworkReply *reply) {
        cancelAndObserveCreation(&manager, reply, &hookNotifications, &middlewareNotifications);
        cancelledInCreatedHook = reply->isFinished();
        nestedNotifications    = hookNotifications + middlewareNotifications;
    };
    if (observerFirst) {
        manager.addMiddleware(&observer);
        manager.addMiddleware(&canceller);
    } else {
        manager.addMiddleware(&canceller);
        manager.addMiddleware(&observer);
    }

    auto *reply = manager.get(QCNetworkRequest(server.url()));
    QVERIFY(reply);
    QVERIFY(cancelledInCreatedHook);
    QVERIFY(nestedNotifications.isEmpty());
    verifyDeferredCancellation(reply, hookNotifications, middlewareNotifications);
    QVERIFY(!QTest::currentTestFailed());
    observeCancellation(&manager, reply, &callerNotifications);
    const QStringList expected{QStringLiteral("stateChanged"),
                               QStringLiteral("cancelled"),
                               QStringLiteral("finished")};
    QTRY_COMPARE_WITH_TIMEOUT(hookNotifications, expected, 1000);
    QTRY_COMPARE_WITH_TIMEOUT(middlewareNotifications, expected, 1000);
    QTRY_COMPARE_WITH_TIMEOUT(callerNotifications, expected, 1000);
    QCOMPARE(manager.schedulerStatistics().pendingRequests(), 0);
    QCOMPARE(manager.schedulerStatistics().runningRequests(), 0);
    QCOMPARE(server.requests().size(), 0);

    verifyCreationLogs(capturedLogger);
}

void tst_QCNetworkCompletionContract::downloadJobCreationCancellation_data()
{
    QTest::addColumn<bool>("resumable");
    QTest::addColumn<bool>("scheduled");
    QTest::addColumn<int>("action");
    for (bool scheduled : {false, true}) {
        const char *start = scheduled ? "scheduled" : "direct";
        QTest::addRow("device-cancel-%s", start) << false << scheduled << 0;
        QTest::addRow("device-close-%s", start) << false << scheduled << 1;
        QTest::addRow("device-cancel-close-%s", start) << false << scheduled << 2;
        QTest::addRow("file-cancel-%s", start) << true << scheduled << 0;
        QTest::addRow("file-error-before-cancel-%s", start) << true << scheduled << 4;
    }
    QTest::newRow("device-scheduler-hook-cancel-close") << false << true << 3;
    QTest::newRow("file-scheduler-hook-cancel") << true << true << 3;
    QTest::newRow("device-destroy-in-created-hook") << false << false << 5;
    QTest::newRow("device-cancel-before-destroy") << false << false << 6;
}

void tst_QCNetworkCompletionContract::downloadJobCreationCancellation()
{
    QFETCH(bool, resumable);
    QFETCH(bool, scheduled);
    QFETCH(int, action);
    HttpScriptServer server({HttpScriptServer::response(200, "must-not-be-requested")});
    QVERIFY(server.start());
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString savePath = directory.filePath(QStringLiteral("cancelled-download.data"));
    CreationObservation early;
    CreationObservation late;
    MiddlewareLifetimeTestSupport::CallbackMiddleware stopper;
    MiddlewareLifetimeTestSupport::CallbackMiddleware observer;
    QCNetworkAccessManager manager;
    manager.enableRequestScheduler(scheduled);
    auto destination = std::make_unique<QBuffer>();
    destination->setData(QByteArrayLiteral("existing-target"));
    QVERIFY(destination->open(QIODevice::ReadWrite));
    QCNetworkDownloadToDeviceJob deviceJob(&manager, server.url(), destination.get());
    QCNetworkResumableDownloadJob resumableJob(&manager, server.url(), savePath);
    QCNetworkTransferJob *job = resumable ? static_cast<QCNetworkTransferJob *>(&resumableJob)
                                          : static_cast<QCNetworkTransferJob *>(&deviceJob);
    QSignalSpy done(job, &QCNetworkTransferJob::finished);
    QSignalSpy failed(job, &QCNetworkTransferJob::failed);
    installDownloadCreationHooks(&manager,
                                 &destination,
                                 job,
                                 action,
                                 &early,
                                 &late,
                                 &stopper,
                                 &observer);
    if (resumable) {
        resumableJob.start();
    } else {
        deviceJob.start();
    }
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 1000);
    QCOMPARE(early.nestedReplyCompletions, 0);
    QVERIFY(!early.nestedJobFinished);
    const auto expected = action == 1 || action == 4 || action == 5
                              ? NetworkError::InvalidRequest
                              : NetworkError::OperationCancelled;
    verifyCreationObservation(early, expected);
    verifyCreationObservation(late, expected);
    QVERIFY(!QTest::currentTestFailed());
    QCOMPARE(observer.calls, QList<int>({0, 1, 2}));
    QCOMPARE(stopper.calls, QList<int>({0, 1, 2}));
    QCOMPARE(failed.size(), 1);
    QCOMPARE(job->error(), expected);
    if (destination) {
        QCOMPARE(destination->data(), QByteArrayLiteral("existing-target"));
    }
    QVERIFY(!QFile::exists(savePath));
    QCOMPARE(manager.schedulerStatistics().pendingRequests(), 0);
    QCOMPARE(manager.schedulerStatistics().runningRequests(), 0);
    QCOMPARE(server.requests().size(), 0);
    verifySingleCreationCompletion(done, early, late);
}

void tst_QCNetworkCompletionContract::unconfirmedDownloadResponse_data()
{
    QTest::addColumn<bool>("resumable");
    QTest::addColumn<QByteArray>("body");
    QTest::newRow("device-unconfirmed-body") << false << QByteArrayLiteral("unassigned");
    QTest::newRow("device-unconfirmed-empty") << false << QByteArray();
    QTest::newRow("file-unconfirmed-body") << true << QByteArrayLiteral("unassigned");
    QTest::newRow("file-unconfirmed-empty") << true << QByteArray();
}

void tst_QCNetworkCompletionContract::unconfirmedDownloadResponse()
{
    QFETCH(bool, resumable);
    QFETCH(QByteArray, body);
    QCNetworkMockHandler mock;
    QCNetworkAccessManager manager;
    TestSupport::setMockHandler(manager, &mock);
    const QUrl url(QStringLiteral("http://unconfirmed-response.test/resource"));
    // 合成成功响应没有目标状态；不能凭 NoError 或空正文推断允许交付。
    mock.mockResponse(HttpMethod::Get, url, body, 0);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString savePath = directory.filePath(QStringLiteral("must-not-exist.bin"));
    QBuffer destination;
    destination.setData(QByteArrayLiteral("existing-target"));
    QVERIFY(destination.open(QIODevice::ReadWrite));
    QCNetworkDownloadToDeviceJob deviceJob(&manager, url, &destination);
    QCNetworkResumableDownloadJob fileJob(&manager, url, savePath);
    auto *job = resumable ? static_cast<QCNetworkTransferJob *>(&fileJob)
                          : static_cast<QCNetworkTransferJob *>(&deviceJob);
    if (resumable) {
        fileJob.start();
    } else {
        deviceJob.start();
    }
    QTRY_VERIFY_WITH_TIMEOUT(job->isFinished(), 1000);
    QCOMPARE(job->error(), NetworkError::InvalidRequest);
    QVERIFY(job->reply());
    QCOMPARE(job->reply()->error(), NetworkError::NoError);
    QCOMPARE(job->reply()->httpStatusCode(), 0);
    QVERIFY(!job->reply()->diagnosticCurlCode());
    QCOMPARE(job->reply()->bytesAvailable(), body.size());
    QCOMPARE(job->reply()->readAll().value_or(QByteArray()), body);
    QCOMPARE(destination.pos(), qint64(0));
    QCOMPARE(destination.data(), QByteArrayLiteral("existing-target"));
    QVERIFY(!QFile::exists(savePath));
}

void tst_QCNetworkCompletionContract::explicitCancellationIsSynchronous()
{
    HttpScriptServer server({HttpScriptServer::response(200, "must-not-be-requested")});
    QVERIFY(server.start());
    QCNetworkAccessManager manager;
    auto *reply = manager.get(QCNetworkRequest(server.url()));
    QVERIFY(reply);
    QVERIFY(!reply->isFinished());

    QStringList notifications;
    QObject observer;
    connect(reply, &QCNetworkReply::stateChanged, &observer, [&](ReplyState state) {
        QCOMPARE(state, ReplyState::Cancelled);
        notifications.append(QStringLiteral("stateChanged"));
    });
    connect(reply, &QCNetworkReply::cancelled, &observer, [&]() {
        notifications.append(QStringLiteral("cancelled"));
    });
    connect(reply, &QCNetworkReply::finished, &observer, [&]() {
        notifications.append(QStringLiteral("finished"));
    });
    const QStringList expected{QStringLiteral("stateChanged"),
                               QStringLiteral("cancelled"),
                               QStringLiteral("finished")};
    reply->cancel();
    // 不推进事件循环即检查，防止把排队通知误当成显式取消的同步通知。
    QCOMPARE(notifications, expected);
    QCOMPARE(reply->state(), ReplyState::Cancelled);
    QCOMPARE(reply->error(), NetworkError::OperationCancelled);
    QVERIFY(reply->isFinished());
    reply->cancel();
    reply->execute();
    QTest::qWait(10);
    QCOMPARE(notifications, expected);
    QCOMPARE(server.requests().size(), 0);
}

void tst_QCNetworkCompletionContract::managerDestructionBeforeDispatch()
{
    auto *manager                  = new QCNetworkAccessManager;
    QPointer<QCNetworkReply> reply = manager->get(QCNetworkRequest(QUrl("file:///invalid")));
    QVERIFY(reply);
    delete manager;
    QVERIFY(reply.isNull());
    QCoreApplication::processEvents();
}

void tst_QCNetworkCompletionContract::directDeletionOnFailure()
{
    auto *manager = new QCNetworkAccessManager;
    QPointer<QCNetworkAccessManager> safeManager(manager);
    QPointer<QCNetworkReply> reply = manager->get(QCNetworkRequest(QUrl("file:///invalid")));
    int errors                     = 0;
    connect(reply, &QCNetworkReply::errorOccurred, this, [&]() {
        ++errors;
        delete manager;
    });
    QTRY_VERIFY(safeManager.isNull());
    QVERIFY(reply.isNull());
    QCOMPARE(errors, 1);
}

void tst_QCNetworkCompletionContract::readyReadCancellationPreservesTerminal_data()
{
    QTest::addColumn<bool>("revalidate");
    QTest::newRow("cache-hit") << false;
    QTest::newRow("cache-304") << true;
}

void tst_QCNetworkCompletionContract::readyReadCancellationPreservesTerminal()
{
    QFETCH(bool, revalidate);
    const QByteArray firstHeaders = revalidate
                                        ? QByteArrayLiteral(
                                              "Cache-Control: max-age=0\r\nETag: \"entity\"\r\n")
                                        : QByteArrayLiteral("Cache-Control: max-age=300\r\n");
    HttpScriptServer server({HttpScriptServer::response(200, "cached", firstHeaders),
                             HttpScriptServer::response(304, "", "Cache-Control: max-age=300\r\n")});
    QVERIFY(server.start());
    QCNetworkMemoryCache cache;
    QCNetworkAccessManager manager;
    manager.setCache(&cache);
    QCNetworkRequest request(server.url());
    auto *first = manager.get(request);
    QSignalSpy firstDone(first, &QCNetworkReply::finished);
    QVERIFY(firstDone.wait());
    QCOMPARE(first->error(), NetworkError::NoError);
    delete first;

    auto *reply = manager.get(request);
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    QSignalSpy cancelled(reply, &QCNetworkReply::cancelled);
    QSignalSpy states(reply, &QCNetworkReply::stateChanged);
    connect(reply, &QCNetworkReply::readyRead, reply, &QCNetworkReply::cancel);
    QVERIFY(finished.wait());
    QCoreApplication::processEvents();
    QCOMPARE(reply->state(), ReplyState::Cancelled);
    QCOMPARE(reply->error(), NetworkError::OperationCancelled);
    QCOMPARE(reply->diagnosticCurlCode(),
             revalidate ? std::optional<int>(CURLE_OK) : std::optional<int>());
    QCOMPARE(cancelled.size(), 1);
    QCOMPARE(finished.size(), 1);
    QVERIFY(!states.isEmpty());
    QCOMPARE(qvariant_cast<ReplyState>(states.last().at(0)), ReplyState::Cancelled);
}

void tst_QCNetworkCompletionContract::cacheServiceIsBorrowedAtEachCheckpoint_data()
{
    QTest::addColumn<bool>("atStore");
    QTest::addColumn<int>("change");
    QTest::newRow("execute-replace") << false << 0;
    QTest::newRow("execute-unregister") << false << 1;
    QTest::newRow("execute-destroy") << false << 2;
    QTest::newRow("store-replace") << true << 0;
    QTest::newRow("store-unregister") << true << 1;
    QTest::newRow("store-destroy") << true << 2;
}

void tst_QCNetworkCompletionContract::cacheServiceIsBorrowedAtEachCheckpoint()
{
    QFETCH(bool, atStore);
    QFETCH(int, change);
    HttpScriptServer server(
        {HttpScriptServer::response(200, "old", "Cache-Control: max-age=300\r\n"),
         HttpScriptServer::response(200, "new", "Cache-Control: max-age=300\r\n")});
    QVERIFY(server.start());
    auto original = std::make_unique<QCNetworkMemoryCache>();
    QCNetworkMemoryCache replacement;
    QCNetworkAccessManager manager;
    manager.setCache(original.get());
    const QCNetworkRequest request(server.url());
    const QCNetworkCacheRequestKey key(HttpMethod::Get, server.url());
    if (!atStore) {
        auto *first = manager.get(request);
        QSignalSpy done(first, &QCNetworkReply::finished);
        QVERIFY(done.wait());
        QCOMPARE(first->error(), NetworkError::NoError);
        delete first;
        const auto cached = original->lookup(key, QCNetworkCacheReadMode::FreshOnly);
        QVERIFY(cached.hit());
        replacement.insert(key, "replacement", cached.metadata());
    }
    const auto changeService = [&]() {
        if (change == 0) {
            manager.setCache(&replacement);
        } else if (change == 1) {
            manager.setCache(nullptr);
        } else {
            original.reset();
        }
    };
    auto *reply = manager.get(request);
    if (atStore) {
        connect(reply, &QCNetworkReply::readyRead, reply, changeService);
    } else {
        changeService();
    }
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QVERIFY(done.wait());
    QCOMPARE(reply->error(), NetworkError::NoError);
    QCOMPARE(reply->readAll().value(),
             QByteArray(atStore       ? "old"
                        : change == 0 ? "replacement"
                                      : "new"));
    QCOMPARE(manager.cache(), change == 0 ? &replacement : nullptr);
    QCOMPARE(server.requests().size(), atStore || change == 0 ? 1 : 2);
    if (atStore) {
        const auto cached = replacement.lookup(key, QCNetworkCacheReadMode::FreshOnly);
        QCOMPARE(cached.hit(), change == 0);
        if (cached.hit()) {
            QCOMPARE(cached.body(), QByteArrayLiteral("old"));
        }
        if (original) {
            QVERIFY(!original->lookup(key, QCNetworkCacheReadMode::AllowStale).hit());
        }
    }
}

void tst_QCNetworkCompletionContract::rejectsPreparedPolicy_data()
{
    QTest::addColumn<bool>("cached");
    QTest::addColumn<bool>("scheduled");
    QTest::addColumn<bool>("invalidProxy");
    for (bool cached : {false, true}) {
        for (bool scheduled : {false, true}) {
            for (bool invalidProxy : {false, true}) {
                const auto row = QByteArray(cached ? "cache" : "mock")
                                 + (scheduled ? "-scheduled" : "-direct")
                                 + (invalidProxy ? "-proxy" : "-timeout");
                QTest::newRow(row) << cached << scheduled << invalidProxy;
            }
        }
    }
}

namespace {
class InvalidPolicyMiddleware final : public QCNetworkMiddleware
{
public:
    explicit InvalidPolicyMiddleware(bool invalidProxy)
        : m_invalidProxy(invalidProxy)
    {}
    void onRequestPreSend(QCNetworkRequest &request) override
    {
        request.setTimeout(std::chrono::milliseconds(-1));
        if (m_invalidProxy) {
            QCNetworkProxyConfig proxy;
            proxy.setType(QCNetworkProxyConfig::ProxyType::Http);
            request.setProxyConfig(proxy);
        }
    }

private:
    bool m_invalidProxy;
};
} // namespace

void tst_QCNetworkCompletionContract::rejectsPreparedPolicy()
{
    QFETCH(bool, cached);
    QFETCH(bool, scheduled);
    QFETCH(bool, invalidProxy);
    HttpScriptServer server(
        {HttpScriptServer::response(200, "cached", "Cache-Control: max-age=300\r\n")});
    QVERIFY(server.start());
    QCNetworkMemoryCache cache;
    QCNetworkMockHandler mock;
    QCNetworkAccessManager manager;
    const QCNetworkRequest request(server.url());
    if (cached) {
        manager.setCache(&cache);
        auto *first = manager.get(request);
        QSignalSpy done(first, &QCNetworkReply::finished);
        QVERIFY(done.wait());
        QCOMPARE(first->error(), NetworkError::NoError);
        delete first;
    } else {
        mock.mockResponse(HttpMethod::Get, request.url(), "unexpected", 200);
        mock.setCaptureEnabled(true);
        TestSupport::setMockHandler(manager, &mock);
    }
    InvalidPolicyMiddleware middleware(invalidProxy);
    manager.addMiddleware(&middleware);
    manager.enableRequestScheduler(scheduled);
    auto *reply = manager.get(request);
    QVERIFY(!reply->isFinished());
    QSignalSpy done(reply, &QCNetworkReply::finished);
    QSignalSpy failed(reply, &QCNetworkReply::errorOccurred);
    QVERIFY(done.wait());
    QCOMPARE(reply->error(), NetworkError::InvalidRequest);
    QVERIFY(reply->errorString().contains(invalidProxy ? QStringLiteral("explicit proxy")
                                                       : QStringLiteral("total timeout")));
    QCOMPARE(done.size(), 1);
    QCOMPARE(failed.size(), 1);
    QCOMPARE(server.requests().size(), cached ? 1 : 0);
    QVERIFY(mock.takeCapturedRequests().isEmpty());
    QVERIFY(reply->capabilityWarnings().isEmpty());
}

QTEST_GUILESS_MAIN(tst_QCNetworkCompletionContract)
#include "tst_QCNetworkCompletionContract.moc"
