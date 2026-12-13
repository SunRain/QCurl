#include "QCCurlMultiManager.h"
#include "private/QCCurlMultiDomain_p.h"
#include "private/QCCurlMultiManagerQuarantine_p.h"
#include "private/QCCurlMultiTransferRecord_p.h"
#include "private/QCCurlShareCookieStore_p.h"

#ifdef QCURL_ENABLE_TEST_HOOKS
#include "private/QCCurlShareCookieStoreTestAccess_p.h"
#endif

#include <atomic>
#include <utility>

namespace QCurl {
namespace {

// 进程期链表不销毁节点；仅发布不可调用的对象图，首次隔离也不创建 registry。
std::atomic<QCCurlMultiQuarantineGraph *> s_graphs{nullptr};
std::atomic<QCCurlMultiQuarantineTransfer *> s_pendingTransfers{nullptr};

template<typename Node>
void appendNonCallableNode(std::atomic<Node *> &head, Node *node) noexcept
{
    node->next = head.load(std::memory_order_relaxed);
    while (!head.compare_exchange_weak(node->next,
                                       node,
                                       std::memory_order_release,
                                       std::memory_order_relaxed)) {
    }
}

} // namespace

void QCCurlMultiManager::quarantineUnregisteredTransferLocked(
    QSharedPointer<QCCurlMultiTransferRecord> &&record) noexcept
{
    if (!record) {
        return;
    }
    auto &node = record->m_quarantine;
    Q_ASSERT(!node.record);
    node.shareCookieStore = m_shareCookieStore;
    node.record           = std::move(record);
    appendNonCallableNode(s_pendingTransfers, &node);
}

/// 保留无法证明所有权的 poisoned 对象图，且不再调用其中的 libcurl handle。
void QCCurlMultiManager::retainPoisonedObjectGraph() noexcept
{
    if (!m_quarantineGraph) {
        return;
    }
    auto &graph        = *m_quarantineGraph;
    graph.runtimeLease = std::move(m_runtimeLease);
    graph.activeTransfers.swap(m_activeTransfers);
    graph.shareCookieStore = m_shareCookieStore;
    graph.baseDomain       = std::move(m_baseDomain);
    graph.nativeDomain     = std::move(m_nativeDomain);
    graph.isolatedDomains.swap(m_isolatedDomains);
    appendNonCallableNode(s_graphs, m_quarantineGraph.release());
}

#ifdef QCURL_ENABLE_TEST_HOOKS
int QCCurlMultiManager::quarantinedGraphCountForTest() noexcept
{
    int count = quarantinedPendingTransfersForTest();
    for (auto *graph = s_graphs.load(std::memory_order_acquire); graph; graph = graph->next) {
        ++count;
    }
    return count;
}

int QCCurlMultiManager::quarantinedPendingTransfersForTest() noexcept
{
    int count = 0;
    for (auto *node = s_pendingTransfers.load(std::memory_order_acquire); node; node = node->next) {
        ++count;
    }
    return count;
}

bool QCCurlMultiManager::quarantineIsNonCallableForTest() noexcept
{
    for (auto *graph = s_graphs.load(std::memory_order_acquire); graph; graph = graph->next) {
        if (!graph->shareCookieStore
            || !Internal::QCCurlShareCookieStoreTestAccess::isNonCallable(
                *graph->shareCookieStore)) {
            return false;
        }
    }
    for (auto *node = s_pendingTransfers.load(std::memory_order_acquire); node; node = node->next) {
        if (!node->record || !node->shareCookieStore
            || !Internal::QCCurlShareCookieStoreTestAccess::isNonCallable(*node->shareCookieStore)) {
            return false;
        }
    }
    return true;
}
#endif

} // namespace QCurl
