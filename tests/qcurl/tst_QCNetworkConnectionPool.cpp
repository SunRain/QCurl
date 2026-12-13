// SPDX-License-Identifier: MIT
// Copyright (c) 2025 QCurl Project

#include "QCNetworkAccessManager.h"
#include "QCNetworkConnectionPoolConfig.h"
#include "QCNetworkConnectionPoolManager.h"
#include "QCNetworkConnectionPoolManager_p.h"
#include "QCNetworkError.h"
#include "QCNetworkHttpVersion.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "test_httpbin_env.h"

#include <QSignalSpy>
#include <QUrl>
#include <QtTest>

using namespace QCurl;

/**
 * @brief 连接池单元测试
 * 
 * 测试连接池的配置、统计和连接复用功能。
 */
class TestConnectionPool : public QObject
{
    Q_OBJECT

public:
    TestConnectionPool() = default;

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    // 配置测试
    void testDefaultConfig();
    void testCustomConfig();
    void testConfigMultiLimitAccessors();
    void testConfigRejectsInvalidMultiLimits();
    void testConfigSharedDataDetachesOnWrite();
    void testConfigPresets();
    void testInvalidConfig();
    void testManagerRejectsInvalidConfigTransactionally();
    void invalidHandleAcceptsNullError();

    // 统计测试
    void testStatistics();
    void testStatisticsReset();

    // 连接复用测试（需要网络）
    void testConnectionReuse();

private:
    Q_DISABLE_COPY_MOVE(TestConnectionPool)

    QCNetworkAccessManager *m_manager = nullptr;
};

void TestConnectionPool::invalidHandleAcceptsNullError()
{
    QVERIFY(!Internal::QCNetworkConnectionPoolManagerInternal::configureCurlHandle(
        nullptr, QCNetworkConnectionPoolConfig(), nullptr));
    QString error;
    QVERIFY(!Internal::QCNetworkConnectionPoolManagerInternal::configureCurlHandle(
        nullptr, QCNetworkConnectionPoolConfig(), &error));
    QVERIFY(!error.isEmpty());
}

void TestConnectionPool::initTestCase()
{
    m_manager = new QCNetworkAccessManager(this);

    // 重置统计
    QCNetworkConnectionPoolManager::instance()->resetStatistics();
}

void TestConnectionPool::cleanupTestCase()
{
    m_manager = nullptr;
}

// ============================================================================
// 配置测试
// ============================================================================

void TestConnectionPool::testDefaultConfig()
{
    auto *poolManager = QCNetworkConnectionPoolManager::instance();
    auto config       = poolManager->config();

    // 验证默认配置值
    QVERIFY(!config.multiMaxHostConnections().has_value());
    QVERIFY(!config.multiMaxTotalConnections().has_value());
    QCOMPARE(config.maxIdleTime(), 60);
    QCOMPARE(config.maxConnectionLifetime(), 120);
    QVERIFY(config.multiplexingEnabled());
    QVERIFY(config.dnsCacheEnabled());
    QCOMPARE(config.dnsCacheTimeout(), 60);
    QVERIFY(config.isValid());

    qDebug() << "Default config test passed";
}

void TestConnectionPool::testCustomConfig()
{
    auto *poolManager = QCNetworkConnectionPoolManager::instance();

    // 创建自定义配置
    QCNetworkConnectionPoolConfig config;
    config.setMultiMaxHostConnections(10);
    config.setMultiMaxTotalConnections(50);
    config.setMaxIdleTime(90);
    config.setMultiplexingEnabled(false);

    QVERIFY(config.isValid());

    // 应用配置
    QCOMPARE(poolManager->setConfig(config),
             QCNetworkConnectionPoolManager::UpdateResult::Applied);

    // 验证配置已保存
    auto savedConfig = poolManager->config();
    QCOMPARE(savedConfig.multiMaxHostConnections().value_or(0), 10);
    QCOMPARE(savedConfig.multiMaxTotalConnections().value_or(0), 50);
    QCOMPARE(savedConfig.maxIdleTime(), 90);
    QVERIFY(!savedConfig.multiplexingEnabled());

    // 恢复默认配置
    QCOMPARE(poolManager->setConfig(QCNetworkConnectionPoolConfig()),
             QCNetworkConnectionPoolManager::UpdateResult::Applied);

    qDebug() << "Custom config test passed";
}

void TestConnectionPool::testConfigMultiLimitAccessors()
{
    QCNetworkConnectionPoolConfig config;
    QVERIFY(!config.multiMaxTotalConnections().has_value());
    QVERIFY(!config.multiMaxHostConnections().has_value());
    QVERIFY(!config.multiMaxConcurrentStreams().has_value());
    QVERIFY(!config.multiMaxConnects().has_value());

    config.setMultiMaxTotalConnections(8);
    config.setMultiMaxHostConnections(3);
    config.setMultiMaxConcurrentStreams(16);
    config.setMultiMaxConnects(24);

    QCOMPARE(config.multiMaxTotalConnections().value(), 8L);
    QCOMPARE(config.multiMaxHostConnections().value(), 3L);
    QCOMPARE(config.multiMaxConcurrentStreams().value(), 16L);
    QCOMPARE(config.multiMaxConnects().value(), 24L);
    QVERIFY(config.isValid());

    config.clearMultiMaxTotalConnections();
    config.clearMultiMaxHostConnections();
    config.clearMultiMaxConcurrentStreams();
    config.clearMultiMaxConnects();

    QVERIFY(!config.multiMaxTotalConnections().has_value());
    QVERIFY(!config.multiMaxHostConnections().has_value());
    QVERIFY(!config.multiMaxConcurrentStreams().has_value());
    QVERIFY(!config.multiMaxConnects().has_value());
    QVERIFY(config.isValid());
}

void TestConnectionPool::testConfigRejectsInvalidMultiLimits()
{
    QCNetworkConnectionPoolConfig config;
    QVERIFY(config.isValid());

    config.setMultiMaxTotalConnections(-1);
    QVERIFY(!config.isValid());
    config.clearMultiMaxTotalConnections();
    QVERIFY(config.isValid());

    config.setMultiMaxHostConnections(-1);
    QVERIFY(!config.isValid());
    config.clearMultiMaxHostConnections();
    QVERIFY(config.isValid());

    config.setMultiMaxConcurrentStreams(-1);
    QVERIFY(!config.isValid());
    config.clearMultiMaxConcurrentStreams();
    QVERIFY(config.isValid());

    config.setMultiMaxConnects(-1);
    QVERIFY(!config.isValid());
    config.clearMultiMaxConnects();
    QVERIFY(config.isValid());
}

void TestConnectionPool::testConfigSharedDataDetachesOnWrite()
{
    QCNetworkConnectionPoolConfig original;
    original.setMultiMaxTotalConnections(10);
    original.setMultiMaxHostConnections(5);

    QCNetworkConnectionPoolConfig copy = original;
    copy.clearMultiMaxTotalConnections();
    copy.setMultiMaxHostConnections(3);

    QCOMPARE(original.multiMaxTotalConnections().value(), 10L);
    QCOMPARE(original.multiMaxHostConnections().value(), 5L);

    QVERIFY(!copy.multiMaxTotalConnections().has_value());
    QCOMPARE(copy.multiMaxHostConnections().value(), 3L);
}

void TestConnectionPool::testConfigPresets()
{
    Q_UNUSED(m_manager);

    // 测试保守配置
    auto conservative = QCNetworkConnectionPoolConfig::conservative();
    QVERIFY(conservative.isValid());
    QCOMPARE(conservative.multiMaxHostConnections().value_or(0), 2); // 保守配置使用较小值
    QCOMPARE(conservative.multiMaxTotalConnections().value_or(0), 10);

    // 测试激进配置
    auto aggressive = QCNetworkConnectionPoolConfig::aggressive();
    QVERIFY(aggressive.isValid());
    QCOMPARE(aggressive.multiMaxHostConnections().value_or(0), 10);
    QCOMPARE(aggressive.multiMaxTotalConnections().value_or(0), 100); // 激进配置使用更大值

    // 测试 HTTP/2 优化配置
    auto http2 = QCNetworkConnectionPoolConfig::http2Optimized();
    QVERIFY(http2.isValid());
    QVERIFY(http2.multiplexingEnabled());
    QCOMPARE(http2.multiMaxHostConnections().value_or(0), 2); // HTTP/2 需要更少连接

    qDebug() << "Config presets test passed";
}

void TestConnectionPool::testInvalidConfig()
{
    QCNetworkConnectionPoolConfig config;

    // 测试无效值
    config.setMultiMaxHostConnections(-1); // 无效
    QVERIFY(!config.isValid());

    config.setMultiMaxHostConnections(6);
    config.setMultiMaxTotalConnections(-1); // 无效
    QVERIFY(!config.isValid());

    config.setMultiMaxTotalConnections(30);
    config.setMaxIdleTime(-10); // 无效
    QVERIFY(!config.isValid());

    // 恢复有效配置
    config.setMaxIdleTime(60);
    QVERIFY(config.isValid());

    qDebug() << "Invalid config test passed";
}

void TestConnectionPool::testManagerRejectsInvalidConfigTransactionally()
{
    auto *poolManager = QCNetworkConnectionPoolManager::instance();
    const QCNetworkConnectionPoolConfig original = poolManager->config();

    QCNetworkConnectionPoolConfig invalid = original;
    invalid.setMultiMaxHostConnections(-1);
    QVERIFY(!invalid.isValid());

    QCOMPARE(poolManager->setConfig(invalid),
             QCNetworkConnectionPoolManager::UpdateResult::InvalidArgument);
    const QCNetworkConnectionPoolConfig current = poolManager->config();
    QCOMPARE(current.multiMaxHostConnections().value_or(0),
             original.multiMaxHostConnections().value_or(0));
    QCOMPARE(current.multiMaxTotalConnections().value_or(0),
             original.multiMaxTotalConnections().value_or(0));

    QCOMPARE(poolManager->setConfig(original),
             QCNetworkConnectionPoolManager::UpdateResult::Applied);
}

// ============================================================================
// 统计测试
// ============================================================================

void TestConnectionPool::testStatistics()
{
    auto *poolManager = QCNetworkConnectionPoolManager::instance();
    poolManager->resetStatistics();

    auto stats = poolManager->statistics();
    QCOMPARE(stats.totalRequests(), 0);
    QCOMPARE(stats.reusedConnections(), 0);
    QCOMPARE(stats.reuseRate(), 0.0);
    QCOMPARE(stats.activeRequests(), 0);

    qDebug() << "Statistics test passed";
}

void TestConnectionPool::testStatisticsReset()
{
    auto *poolManager = QCNetworkConnectionPoolManager::instance();

    // 重置并验证
    poolManager->resetStatistics();
    auto stats = poolManager->statistics();
    QCOMPARE(stats.totalRequests(), 0);
    QCOMPARE(stats.reusedConnections(), 0);

    qDebug() << "Statistics reset test passed";
}

// ============================================================================
// 连接复用 smoke（需要 httpbin）
// ============================================================================

void TestConnectionPool::testConnectionReuse()
{
    // 检查网络可用性
    const QString httpbinBaseUrl = TestEnv::httpbinBaseUrl();
    QVERIFY2(!httpbinBaseUrl.isEmpty(), qPrintable(TestEnv::httpbinMissingReason()));

    QUrl testUrl(httpbinBaseUrl + "/get");
    QCNetworkRequest testRequest(testUrl);
    testRequest.setFollowLocation(true);

    auto *testReply = m_manager->get(testRequest);
    QSignalSpy testSpy(testReply, &QCNetworkReply::finished);

    QVERIFY2(testSpy.wait(10000),
             qPrintable(TestEnv::httpbinUnavailableReason(httpbinBaseUrl,
                                                          QStringLiteral("health check timed out"))));

    QVERIFY2(testReply->error() == NetworkError::NoError,
             qPrintable(TestEnv::httpbinUnavailableReason(httpbinBaseUrl,
                                                          testReply->errorString())));

    testReply->deleteLater();

    // 重置统计
    auto *poolManager = QCNetworkConnectionPoolManager::instance();
    poolManager->resetStatistics();

    // 该用例验证 manager 统计路径能观测到复用信号。强合同的连接边界证据由
    // tests/libcurl_consistency/test_p0_connection_reuse_keepalive.py 提供，那里使用
    // 本地 observe server 的 peer_port/connection sequence，避免依赖 httpbin server 策略。
    // 向同一主机发送多个请求
    QUrl url(httpbinBaseUrl + "/get");
    const int requestCount = 5;
    int successCount       = 0;

    qDebug() << "Sending" << requestCount << "requests to test connection reuse...";

    for (int i = 0; i < requestCount; ++i) {
        QCNetworkRequest request(url);
        request.setFollowLocation(true);
        auto *reply = m_manager->get(request);

        // 等待完成
        QSignalSpy spy(reply, &QCNetworkReply::finished);
        QVERIFY2(spy.wait(30000), qPrintable(QStringLiteral("Request %1 timeout").arg(i)));

        if (reply->error() != NetworkError::NoError) {
            qWarning() << "Request" << i << "failed:" << reply->errorString();
        } else {
            successCount++;
        }

        reply->deleteLater();

        // 小延迟，确保连接池有时间更新
        QTest::qWait(100);
    }

    // 检查统计
    auto stats = poolManager->statistics();

    qDebug() << "Connection reuse test results:";
    qDebug() << "  Total requests:" << stats.totalRequests();
    qDebug() << "  Reused connections:" << stats.reusedConnections();
    qDebug() << "  Reuse rate:" << stats.reuseRate() << "%";
    qDebug() << "  Active requests:" << stats.activeRequests();

    // 验证统计：受网络环境影响，允许部分请求失败；统计应至少覆盖“成功完成”的请求数
    QCOMPARE(stats.totalRequests(), qint64(successCount));

    // 若成功请求不足 2 个，则无法给出“连接复用发生”的有效证据
    QVERIFY2(successCount >= 2, "Need at least 2 successful requests to assert connection reuse");

    // 第一个请求创建连接，后续请求应该复用
    // 至少应该有 2-3 个请求复用了连接（保守估计）
    // 注意：实际复用率可能受网络环境影响
    if (stats.reusedConnections() < 2) {
        qWarning() << "Low connection reuse rate detected, but test continues";
        qWarning() << "This may be due to network conditions or server behavior";
    }

    // 复用率应该 > 0%（至少有一些复用）
    QVERIFY2(stats.reusedConnections() >= 1, "Expected some connection reuse");

    qDebug() << "Connection reuse test passed";
}

QTEST_MAIN(TestConnectionPool)
#include "tst_QCNetworkConnectionPool.moc"
