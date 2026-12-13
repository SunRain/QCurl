/**
 * @file
 * @brief 预留原生对象图的无分配隔离存储。
 */

#ifndef QCCURLMULTIMANAGERQUARANTINE_P_H
#define QCCURLMULTIMANAGERQUARANTINE_P_H

#include "private/QCurlRuntimeState_p.h"

#include <QHash>
#include <QSharedPointer>
#include <QStringList>

#include <memory>

namespace QCurl {

class QCCurlMultiTransferRecord;
struct QCCurlMultiDomain;
namespace Internal {
class QCCurlShareCookieStore;
}

/// 在创建原生资源前预留；提交后不析构，覆盖全部线程的退出阶段。
struct QCCurlMultiQuarantineGraph final
{
    QCCurlMultiQuarantineGraph *next = nullptr;
    Internal::RuntimeLease runtimeLease;
    QHash<CURL *, QSharedPointer<QCCurlMultiTransferRecord>> activeTransfers;
    QSharedPointer<Internal::QCCurlShareCookieStore> shareCookieStore;
    std::shared_ptr<QCCurlMultiDomain> baseDomain;
    std::shared_ptr<QCCurlMultiDomain> nativeDomain;
    QHash<QStringList, std::shared_ptr<QCCurlMultiDomain>> isolatedDomains;
};

/// 嵌入 record 的隔离节点；自持有引用仅在 ownership 不可证明时建立，禁止再释放。
struct QCCurlMultiQuarantineTransfer final
{
    QCCurlMultiQuarantineTransfer *next = nullptr;
    QSharedPointer<QCCurlMultiTransferRecord> record;
    QSharedPointer<Internal::QCCurlShareCookieStore> shareCookieStore;
};

} // namespace QCurl

#endif // QCCURLMULTIMANAGERQUARANTINE_P_H
