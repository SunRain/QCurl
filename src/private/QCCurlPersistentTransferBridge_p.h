/**
 * @file
 * @brief 声明 Core 与 Other Extras 的 persistent transfer 窄桥接。
 */

#ifndef QCCURLPERSISTENTTRANSFERBRIDGE_P_H
#define QCCURLPERSISTENTTRANSFERBRIDGE_P_H

#include "QCGlobal.h"

#include <QString>

#include <curl/curl.h>
#include <functional>
#include <memory>

namespace QCurl {

using QCCurlTransferToken                  = quintptr;
using QCCurlPersistentTransferConfigurator = std::function<bool(CURL *handle, QString *error)>;
/// Owner-thread observation of the registered easy handle. The record revokes it under lock.
struct QCCurlPersistentTransferBorrow
{
    CURL *handle = nullptr;
};

struct QCCurlPersistentTransferCallbacks
{
    std::shared_ptr<QCCurlPersistentTransferBorrow> borrow;
    std::function<void(QCCurlTransferToken token, CURLcode result, long httpStatus)> handshake;
    // Called outside the multi lock before cleanup. Null means quarantined and non-callable.
    std::function<void(QCCurlTransferToken token, CURL *detachedHandle)> revoke;
};

/**
 * @brief 在 Core 内创建、配置并注册 persistent easy handle。
 *
 * 配置回调只在 Core 创建的 easy handle 仍由内部生命周期守卫持有时同步执行；
 * Other Extras 不需要链接或实例化内部 handle manager。握手通知只发布一次，
 * easy 的借用持续至撤销。配置、回调与借用访问均限于 owner thread。
 */
[[nodiscard]] QCURL_EXPORT bool registerPersistentTransfer(
    QCCurlPersistentTransferConfigurator configure,
    QCCurlPersistentTransferCallbacks callbacks,
    QCCurlTransferToken *token = nullptr,
    QString *error             = nullptr);

/// 通过 opaque token 请求移除 Core-owned persistent transfer。
QCURL_EXPORT void removePersistentTransfer(QCCurlTransferToken token);

} // namespace QCurl

#endif // QCCURLPERSISTENTTRANSFERBRIDGE_P_H
