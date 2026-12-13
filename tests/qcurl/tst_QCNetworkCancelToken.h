// SPDX-License-Identifier: MIT
// Copyright (c) 2025 QCurl Project

#ifndef TST_QCNETWORKCANCELTOKEN_H
#define TST_QCNETWORKCANCELTOKEN_H

#include "QCNetworkMockHandler.h"

#include <QObject>

namespace QCurl {
class QCNetworkAccessManager;
class QCNetworkCancelToken;
} // namespace QCurl

/**
 * @brief 验证 cancel token 的 attach/detach/cancel/timeout 合同。
 */
class TestQCNetworkCancelToken : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    // 基础功能测试
    void testCreateToken();
    void testAttachReply();
    void testAttachResultContract();
    void testAttachRejectsWrongThreadAndForeignAffinity();
    void testCommandsRejectWrongThreadWithoutMutation();
    void testDestroyedReplyRemovesRegistration();
    void testDetachReply();
    void testAttachMultiple();

    // 取消功能测试
    void testCancelSignal();
    void testCancelSurvivesTokenDestructionDuringReplyCancellation();
    void testCancelAttachedReplies();
    void testDestructorDefersCompletion();
    void testDestructorNotificationLifetime_data();
    void testDestructorNotificationLifetime();
    void testDestructorNestedLoopBoundary();
    void testReplyMemberDestructionDropsNotification_data();
    void testReplyMemberDestructionDropsNotification();
    void testClearReplies();

    // 自动超时测试
    void testAutoTimeout();

private:
    QCurl::QCNetworkAccessManager *m_manager = nullptr;
    QCurl::QCNetworkCancelToken *m_token     = nullptr;
    QCurl::QCNetworkMockHandler m_mock;
};

#endif // TST_QCNETWORKCANCELTOKEN_H
