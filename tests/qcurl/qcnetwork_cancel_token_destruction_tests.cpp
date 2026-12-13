// SPDX-License-Identifier: MIT
// Copyright (c) 2025 QCurl Project

#include "QCNetworkAccessManager.h"
#include "QCNetworkCancelToken.h"
#include "QCNetworkLogger.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "qcnetwork_mock_test_support.h"
#include "tst_QCNetworkCancelToken.h"

#include <QCoreApplication>
#include <QEvent>
#include <QPointer>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QtTest>

#include <memory>

using namespace QCurl;

/// @brief 析构立即停止请求，随后按统一顺序通知存活 reply，且重复取消不重发。
void TestQCNetworkCancelToken::testDestructorDefersCompletion()
{
    m_mock.setGlobalDelay(5000);
    auto *reply = m_manager->get(QCNetworkRequest(QUrl("http://example.com")));
    QStringList signals;
    QPointer<QCNetworkCancelToken> token = new QCNetworkCancelToken;
    bool notifiedWithLiveToken           = false;
    connect(reply, &QCNetworkReply::stateChanged, this, [&](ReplyState state) {
        QCOMPARE(state, ReplyState::Cancelled);
        notifiedWithLiveToken = bool(token);
        signals.append(QStringLiteral("state"));
        reply->cancel();
    });
    connect(reply, &QCNetworkReply::cancelled, this, [&]() {
        signals.append(QStringLiteral("cancelled"));
    });
    connect(reply, &QCNetworkReply::finished, this, [&]() {
        signals.append(QStringLiteral("finished"));
    });
    QSignalSpy tokenCancelled(token, &QCNetworkCancelToken::cancelled);
    QSignalSpy tokenCompleted(token, &QCNetworkCancelToken::requestCompleted);
    QCOMPARE(token->attach(reply), QCNetworkCancelToken::AttachResult::Attached);
    QCOMPARE(token->setAutoTimeout(5000), QCNetworkCancelToken::CommandResult::Applied);

    delete token.data();
    QVERIFY(token.isNull());
    QCOMPARE(reply->state(), ReplyState::Cancelled);
    QCOMPARE(reply->error(), NetworkError::OperationCancelled);
    QVERIFY(signals.isEmpty());
    reply->cancel();
    QTRY_COMPARE(signals.size(), 3);
    QCOMPARE(signals, QStringList({"state", "cancelled", "finished"}));
    QVERIFY(!notifiedWithLiveToken);
    QCOMPARE(tokenCancelled.count(), 0);
    QCOMPARE(tokenCompleted.count(), 0);
    QCoreApplication::processEvents();
    QCOMPARE(signals.size(), 3);
}

void TestQCNetworkCancelToken::testDestructorNotificationLifetime_data()
{
    QTest::addColumn<QString>("destroyAt");
    QTest::addColumn<int>("expectedSignals");
    QTest::newRow("reply-before-delivery") << "before" << 0;
    QTest::newRow("reply-destroyed-nested-loop") << "before-nested" << 0;
    QTest::newRow("manager-before-delivery") << "manager-before" << 0;
    QTest::newRow("reply-in-state") << "state" << 1;
    QTest::newRow("reply-in-cancelled") << "cancelled" << 2;
    QTest::newRow("manager-in-cancelled") << "manager-cancelled" << 2;
    QTest::newRow("owner-in-finished") << "owner-finished" << 3;
    QTest::newRow("explicit-cancel-before-destruction") << "explicit" << 3;
    QTest::newRow("already-finished") << "finished-before" << 0;
}

/// @brief 延迟通知不延长对象寿命，任一槽同步销毁后立即停止，既有终态不重发。
void TestQCNetworkCancelToken::testDestructorNotificationLifetime()
{
    QFETCH(QString, destroyAt);
    QFETCH(int, expectedSignals);
    m_mock.setGlobalDelay(destroyAt == "finished-before" ? 0 : 5000);
    auto owner                               = std::make_unique<QObject>();
    QPointer<QCNetworkAccessManager> manager = new QCNetworkAccessManager(owner.get());
    TestSupport::setMockHandler(*manager, &m_mock);
    QPointer<QCNetworkReply> reply = manager->get(QCNetworkRequest(QUrl("http://example.com")));
    auto *token                    = new QCNetworkCancelToken(owner.get());
    if (destroyAt == "finished-before") {
        QTRY_VERIFY(reply->isFinished());
    }
    QCOMPARE(token->attach(reply), QCNetworkCancelToken::AttachResult::Attached);
    int signalCount    = 0;
    const auto observe = [&](const QString &phase) {
        ++signalCount;
        if (destroyAt == phase) {
            delete reply.data();
        } else if (destroyAt == "manager-" + phase) {
            delete manager.data();
        } else if (destroyAt == "owner-" + phase) {
            owner.reset();
        }
    };
    connect(reply, &QCNetworkReply::stateChanged, this, [&]() { observe("state"); });
    connect(reply, &QCNetworkReply::cancelled, this, [&]() { observe("cancelled"); });
    connect(reply, &QCNetworkReply::finished, this, [&]() { observe("finished"); });
    if (destroyAt == "explicit") {
        QCOMPARE(token->cancel(), QCNetworkCancelToken::CommandResult::Applied);
    }
    delete token;
    QCOMPARE(signalCount, destroyAt == "explicit" ? 3 : 0);
    if (destroyAt.startsWith("before")) {
        if (destroyAt == "before-nested") {
            connect(reply, &QObject::destroyed, this, []() {
                QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
            });
        }
        delete reply.data();
    } else if (destroyAt == "manager-before") {
        delete manager.data();
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    QCOMPARE(signalCount, expectedSignals);
    if (destroyAt != "explicit" && destroyAt != "finished-before") {
        QVERIFY(reply.isNull());
    }
    QCoreApplication::processEvents();
    QCOMPARE(signalCount, expectedSignals);
}

/// @brief destroyed 观察者可推进嵌套循环；只有 token 派生析构隔离，不保证外层 owner 栈退出。
void TestQCNetworkCancelToken::testDestructorNestedLoopBoundary()
{
    m_mock.setGlobalDelay(5000);
    auto *reply = m_manager->get(QCNetworkRequest(QUrl("http://example.com")));
    auto owner  = std::make_unique<QObject>();
    auto *token = new QCNetworkCancelToken;
    QCOMPARE(token->attach(reply), QCNetworkCancelToken::AttachResult::Attached);
    bool insideOwnerDestruction = false;
    bool notifiedInsideOwner    = false;
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    connect(reply, &QCNetworkReply::finished, this, [&]() {
        notifiedInsideOwner = insideOwnerDestruction;
    });
    connect(owner.get(), &QObject::destroyed, this, [&]() {
        insideOwnerDestruction = true;
        delete token;
        QCOMPARE(finished.count(), 0);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCOMPARE(finished.count(), 1);
        insideOwnerDestruction = false;
    });
    owner.reset();
    QVERIFY(notifiedInsideOwner);
    QCOMPARE(finished.count(), 1);
}

namespace {
class ReentrantLogger final : public QCNetworkLogger
{
public:
    /// 借用局部观察变量；logger 最后引用必须在这些变量离开作用域前释放。
    ReentrantLogger(int *count, QPointer<QCNetworkReply> *reply)
        : m_count(count)
        , m_reply(reply)
    {}
    ~ReentrantLogger() override
    {
        ++*m_count;
        QCoreApplication::sendPostedEvents(m_reply->data(), QEvent::MetaCall);
    }
    QCNetworkLogResult log(const NetworkLogEntry &) override { return {}; }

private:
    int *m_count;
    QPointer<QCNetworkReply> *m_reply;
};
} // namespace

void TestQCNetworkCancelToken::testReplyMemberDestructionDropsNotification_data()
{
    QTest::addColumn<int>("exitAt");
    QTest::newRow("normal") << 0;
    QTest::newRow("after-attach") << 1;
    QTest::newRow("after-token-reset") << 2;
}

/// @brief logger 最后引用在 Reply 成员析构中释放，嵌套投递不得重新进入已开始销毁的 PIMPL。
void TestQCNetworkCancelToken::testReplyMemberDestructionDropsNotification()
{
    QFETCH(int, exitAt);
    int loggerDestructions = 0;
    QPointer<QCNetworkReply> reply;
    m_mock.setGlobalDelay(5000);
    m_manager->setLogger(
        QCNetworkLoggerHandle::create<ReentrantLogger>(&loggerDestructions, &reply));
    reply = m_manager->get(QCNetworkRequest(QUrl("http://example.com")));
    m_manager->setLogger({});
    QSignalSpy finished(reply, &QCNetworkReply::finished);
    QSignalSpy cancelled(reply, &QCNetworkReply::cancelled);
    // 负向反例也必须安全失败，不能把借用局部变量的 logger 遗留到夹具 cleanup。
    const auto fallback = qScopeGuard([&] { delete reply.data(); });
    [&] {
        // 后声明的 token 先析构并排入通知，随后仍从 Reply 成员析构进入 logger。
        const auto cleanup = qScopeGuard([&] { delete reply.data(); });
        auto token         = std::make_unique<QCNetworkCancelToken>();
        QCOMPARE(token->attach(reply), QCNetworkCancelToken::AttachResult::Attached);
        if (exitAt == 1) {
            return;
        }
        token.reset();
        QCOMPARE(finished.size(), 0);
        if (exitAt == 2) {
            return;
        }
        delete reply.data();
    }();
    QVERIFY(reply.isNull());
    QCOMPARE(loggerDestructions, 1);
    QCOMPARE(finished.size(), 0);
    QCOMPARE(cancelled.size(), 0);
    cleanup();
    QCoreApplication::processEvents();
    QCOMPARE(loggerDestructions, 1);
    QCOMPARE(finished.size(), 0);
    QCOMPARE(cancelled.size(), 0);
}
