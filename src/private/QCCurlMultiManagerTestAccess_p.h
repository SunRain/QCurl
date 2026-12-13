/**
 * @file
 * @brief 声明 curl multi manager 的测试专用访问面。
 */

#ifndef QCCURLMULTIMANAGERTESTACCESS_P_H
#define QCCURLMULTIMANAGERTESTACCESS_P_H

#include "QCCurlMultiManager.h"

#ifdef QCURL_ENABLE_TEST_HOOKS
#include "private/QCCurlShareCookieStoreTestAccess_p.h"

namespace QCurl {

/**
 * @brief 集中提供确定性故障注入所需的 manager 私有访问能力。
 *
 * 该类型只在 test-internals target 中生成，不属于正式库 ABI。
 */
class QCCurlMultiManagerTestAccess final
{
public:
    /// 仅在 owner thread 创建和销毁独立 engine，避免复用已经关闭的线程单例。
    [[nodiscard]] static QCCurlMultiManager *createManager() { return new QCCurlMultiManager; }
    static void destroyManager(QCCurlMultiManager *manager) { delete manager; }
    [[nodiscard]] static bool domainReaperIsActive(const QCCurlMultiManager *manager)
    {
        return manager->m_domainReaper && manager->m_domainReaper->isActive();
    }
    [[nodiscard]] static bool hasRuntimeLease(const QCCurlMultiManager *manager)
    {
        return manager->m_runtimeLease.isValid();
    }
    [[nodiscard]] static std::weak_ptr<QCCurlMultiDomain> baseDomain(
        const QCCurlMultiManager *manager)
    {
        return manager->m_baseDomain;
    }
    /// 调用前已封闭 engine；这里只验证隔离提交本身的分配与所有权边界。
    static void retainPoisonedGraph(QCCurlMultiManager *manager)
    {
        manager->retainPoisonedObjectGraph();
    }
    static void quarantineUnregisteredTransfer(QCCurlMultiManager *manager,
                                               QSharedPointer<QCCurlMultiTransferRecord> &&record)
    {
        manager->quarantineUnregisteredTransferLocked(std::move(record));
    }
    /// 检查 domain 创建的可选诊断参数；成功对象仍在 owner thread 正常关闭。
    [[nodiscard]] static bool createAndRetireDomain(QCCurlMultiManager *manager, QString *error)
    {
        auto domain = manager->createDomain(error);
        if (!domain) {
            return false;
        }
        manager->retireDomain(domain.get());
        return true;
    }

    /**
     * @brief 为 share detach 故障注入绑定临时 share handle。
     *
     * @param manager 执行故障注入的 manager
     * @param token 已注册的测试传输 token
     * @param error 失败时写入诊断信息
     * @return 绑定成功返回 true；测试前置不成立返回 false
     */
    [[nodiscard]] static bool prepareShareDetach(QCCurlMultiManager *manager,
                                                 QCCurlMultiManager::TransferToken token,
                                                 QString *error);

    /**
     * @brief 触发 cookie engine setup 失败后的 share rollback 故障注入。
     *
     * @param manager 执行故障注入的 manager
     * @param token 已注册的测试传输 token
     * @param error 失败时写入诊断信息
     * @return 成功执行预期故障路径返回 true；测试前置不成立返回 false
     */
    [[nodiscard]] static bool prepareShareRollback(QCCurlMultiManager *manager,
                                                   QCCurlMultiManager::TransferToken token,
                                                   QString *error);

    /**
     * @param manager 待查询的 manager
     * @return 当前 easy handle 到 share context 的绑定数量
     */
    [[nodiscard]] static int activeShareBindings(QCCurlMultiManager *manager);

    /**
     * @param manager 待查询的 manager
     * @return 当前 manager 保留的 share context 数量
     */
    [[nodiscard]] static int activeShareContexts(QCCurlMultiManager *manager);

    /**
     * @param manager 待查询的 manager
     * @return 仍持有 share handle 的 context 数量
     */
    [[nodiscard]] static int activeShareContextsWithHandle(QCCurlMultiManager *manager);

    /**
     * @param manager 待查询的 manager
     * @return 全部 share context 的 activeUsers 总数
     */
    [[nodiscard]] static int activeShareUsers(QCCurlMultiManager *manager);

    [[nodiscard]] static std::weak_ptr<QCCurlMultiDomain> domainForReply(
        QCCurlMultiManager *engine, const QCNetworkReply *reply);
    [[nodiscard]] static int isolatedDomainCount(QCCurlMultiManager *engine);
    static void ageIdleDomains(QCCurlMultiManager *engine);
    static void reclaimIdleDomains(QCCurlMultiManager *engine);
    [[nodiscard]] static bool bindShare(QCCurlMultiManager *engine,
                                        QCNetworkAccessManager *manager,
                                        QCCurlMultiManager::TransferToken token);
    [[nodiscard]] static Internal::ShareCookieSnapshot shareSnapshot(QCCurlMultiManager *manager);
    [[nodiscard]] static QWeakPointer<Internal::QCCurlShareCookieStore> shareStore(
        QCCurlMultiManager *manager);
    [[nodiscard]] static QCNetworkAccessManager::ShareHandleConfig appliedShareConfig(
        QCCurlMultiManager *engine, const QCNetworkAccessManager *manager);
    [[nodiscard]] static bool hasPendingShareConfig(QCCurlMultiManager *engine,
                                                    const QCNetworkAccessManager *manager);
    [[nodiscard]] static bool hasShareBinding(QCCurlMultiManager *engine,
                                              const QCNetworkReply *reply);

private:
    QCCurlMultiManagerTestAccess() = delete;
};

} // namespace QCurl

#endif // QCURL_ENABLE_TEST_HOOKS

#endif // QCCURLMULTIMANAGERTESTACCESS_P_H
