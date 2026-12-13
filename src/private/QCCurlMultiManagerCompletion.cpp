#include "QCCurlMultiManager.h"
#include "QCNetworkReply.h"
#include "private/QCCurlMultiDomain_p.h"
#include "private/QCCurlMultiTransferRecord_p.h"
#include "private/QCNetworkLogRedaction_p.h"
#include "private/QCNetworkReplyCallbacks_p.h"

#include <QByteArray>
#include <QDebug>
#include <QMetaObject>
#include <QMutexLocker>

#include <algorithm>
#include <utility>
#include <vector>

namespace QCurl {

namespace {

[[nodiscard]] CURLMcode removeMultiHandle(CURLM *multiHandle, CURL *easyHandle)
{
#ifdef QCURL_ENABLE_TEST_HOOKS
    const QByteArray forced = qgetenv("QCURL_TEST_FORCE_MULTI_REMOVE_ERROR").trimmed();
    if (forced == "recursive" || forced == "recursive-once") {
        static thread_local QByteArray consumedFor;
        static thread_local bool consumed = false;
        if (consumedFor != forced) {
            consumedFor = forced;
            consumed    = false;
        }
        if (forced == "recursive" || !consumed) {
            consumed = true;
            return CURLM_RECURSIVE_API_CALL;
        }
    } else if (forced == "internal") {
        return CURLM_INTERNAL_ERROR;
    } else if (forced == "bad-easy") {
        return CURLM_BAD_EASY_HANDLE;
    } else if (forced == "bad-handle") {
        return CURLM_BAD_HANDLE;
    }
#else
    Q_UNUSED(multiHandle);
    Q_UNUSED(easyHandle);
#endif
    return curl_multi_remove_handle(multiHandle, easyHandle);
}

void logFinishedTransfer(CURL *easy,
                         quintptr token,
                         CURLcode result,
                         long responseCode,
                         QCNetworkDiagnosticQueryPolicy policy)
{
    char *redirectUrl = nullptr;
    curl_easy_getinfo(easy, CURLINFO_REDIRECT_URL, &redirectUrl);
    qDebug() << "QCCurlMultiManager::checkMultiInfo: Request finished"
             << "Transfer token:" << token << "CURLcode:" << result << "HTTP code:" << responseCode
             << "Redirect:"
             << (redirectUrl
                     ? QCNetworkLogRedaction::redactUrl(QUrl(QString::fromUtf8(redirectUrl)), policy)
                     : QStringLiteral("none"));
}

} // namespace

std::optional<QCCurlMultiManager::FinishedTransfer> QCCurlMultiManager::takeFinishedTransferLocked(
    CURLMsg *message)
{
    if (!message || message->msg != CURLMSG_DONE) {
        return std::nullopt;
    }

    CURL *easy = message->easy_handle;
    if (!easy) {
        QMutexLocker locker(&m_mutex);
        poisonLocked("QCCurlMultiManager::checkMultiInfo/invalid-done", CURLM_BAD_EASY_HANDLE);
        return std::nullopt;
    }
    QMutexLocker locker(&m_mutex);
    auto transferIt = m_activeTransfers.find(easy);
    if (transferIt == m_activeTransfers.end()) {
        poisonLocked("QCCurlMultiManager::checkMultiInfo/unknown-done", CURLM_BAD_EASY_HANDLE);
        return std::nullopt;
    }

    QCCurlMultiTransferRecord *record = transferIt.value().data();
    if (record->isPersistent()) {
        auto handshake = record->takeHandshakeHandler();
        if (!handshake) {
            return std::nullopt;
        }
        long responseCode = 0;
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &responseCode);
        FinishedTransfer transfer;
        transfer.persistentRecord = transferIt.value();
        transfer.handshake        = std::move(handshake);
        transfer.curlCode         = message->data.result;
        transfer.httpStatusCode   = responseCode;
        return transfer;
    }
    if (const auto &state = record->transferState()) {
        state->lifecycle.observeNativeResult(message->data.result);
    }
    QPointer<QCNetworkReply> safeReply = record->observer();
    long responseCode                  = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &responseCode);

    // 读取活动 record 持有的不可变请求配置，不跨线程解引用 observer 获取策略。
    const auto &state = record->transferState();
    const auto policy = state
                                && state->configuration.plan()
                                           .normalized.request.diagnosticQueryPolicy()
                                       == QCNetworkDiagnosticQueryPolicy::RedactedUrl
                            ? QCNetworkDiagnosticQueryPolicy::RedactedUrl
                            : QCNetworkDiagnosticQueryPolicy::Redacted;
    logFinishedTransfer(easy, record->token(), message->data.result, responseCode, policy);

    auto transfer = detachTransferRecordLocked(record,
                                               message->data.result,
                                               "QCCurlMultiManager::checkMultiInfo");
    if (transfer) {
        transfer->reply          = safeReply;
        transfer->httpStatusCode = responseCode;
    }
    return transfer;
}

std::optional<QCCurlMultiManager::FinishedTransfer> QCCurlMultiManager::detachTransferRecordLocked(
    QCCurlMultiTransferRecord *record, CURLcode result, const char *context)
{
    if (!record) {
        return std::nullopt;
    }
    auto transferIt = std::find_if(m_activeTransfers.begin(),
                                   m_activeTransfers.end(),
                                   [record](const auto &entry) { return entry.data() == record; });
    if (transferIt == m_activeTransfers.end()) {
        return std::nullopt;
    }

    CURL *easy        = transferIt.key();
    long responseCode = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &responseCode);
    if (!removeTransferHandleLocked(transferIt.value(), result, context)) {
        return std::nullopt;
    }
    record->clearActiveHandle();

    if (const auto state = record->transferState(); state && result == CURLE_OK) {
        const auto flushed = state->configuration.flushCookieJar(easy);
        for (const auto &warning : flushed.warnings) {
            if (warning.kind == Internal::ReplyCurlWarningKind::Capability) {
                state->lifecycle.appendWarnings({warning.message});
            }
            qWarning().noquote() << warning.message;
        }
        if (flushed.failure) {
            poisonLocked(context, CURLM_INTERNAL_ERROR);
            return std::nullopt;
        }
    }
    if (!detachShareBindingLocked(easy, context)) {
        return std::nullopt;
    }

    QString callbackError;
    if (record->hasCompletionHandler() && !record->unbindCallbacks(&callbackError)) {
        poisonLocked(context, CURLM_INTERNAL_ERROR);
        return std::nullopt;
    }
    FinishedTransfer transfer;
    transfer.curlCode       = result;
    transfer.httpStatusCode = responseCode;
    if (record->isPersistent()) {
        transfer.persistentRecord       = transferIt.value();
        transfer.revokePersistentBorrow = record->takeRevokeHandler();
    } else {
        transfer.completion     = transferIt.value()->takeCompletionHandler();
        transfer.reply          = transferIt.value()->observer();
        transfer.detachedHandle = transferIt.value()->takeHandle();
    }
    transferIt.value()->clearObserver();
    m_activeTransfers.erase(transferIt);
    m_runningRequests.fetch_sub(1, std::memory_order_relaxed);
    return transfer;
}

bool QCCurlMultiManager::removeTransferHandleLocked(
    const QSharedPointer<QCCurlMultiTransferRecord> &record, CURLcode result, const char *context)
{
    const auto domain = record->domain();
    if (!domain || !domain->multi) {
        poisonLocked(context, CURLM_BAD_HANDLE);
        return false;
    }
    const CURLMcode removeResult = removeMultiHandle(domain->multi, record->handle());
    if (removeResult == CURLM_RECURSIVE_API_CALL) {
        if (m_isShuttingDown.load(std::memory_order_relaxed)) {
            poisonLocked(context, removeResult);
            return false;
        }
        // 回调内不能解绑；排队时持有 record，成功前不归还 easy 或 share 引用。
        const QString retryContext = QString::fromUtf8(context ? context : "unknown");
        QMetaObject::invokeMethod(
            this,
            [this, record, result, retryContext]() {
                retryDetachTransferRecord(record, result, retryContext);
            },
            Qt::QueuedConnection);
        return false;
    }
    if (removeResult != CURLM_OK) {
        poisonLocked(context, removeResult);
        return false;
    }
    return true;
}

void QCCurlMultiManager::finishFailedDomain(QCCurlMultiDomain *domain)
{
    if (!domain->multi || m_isPoisoned.load(std::memory_order_relaxed)
        || m_isShuttingDown.load(std::memory_order_relaxed)) {
        return;
    }
    std::vector<FinishedTransfer> finished;
    QMutexLocker locker(&m_mutex);
    const auto records = m_activeTransfers.values();
    for (const auto &record : records) {
        if (record->domain().get() == domain) {
            record->clearActiveHandle();
        }
    }
    // 嵌套事件循环可在另一个域的原生回调中报告错误。先撤销借用，再延迟解绑和通知。
    if (Internal::isInReplyCurlCallback()) {
        QTimer::singleShot(1, this, [this, weakDomain = domain->weakSelf]() {
            if (const auto retained = weakDomain.lock()) {
                finishFailedDomain(retained.get());
            }
        });
        return;
    }
    bool allDetached = true;
    for (const auto &record : records) {
        if (record->domain().get() != domain) {
            continue;
        }
        auto transfer = detachTransferRecordLocked(record.data(),
                                                   CURLE_FAILED_INIT,
                                                   "curl_multi_socket_action");
        if (!transfer) {
            // 递归移除已排队重试，其余移除失败已进入 quarantine。
            allDetached = false;
            break;
        }
        finished.push_back(std::move(*transfer));
    }
    if (allDetached) {
        retireDomain(domain);
    }
    locker.unlock();

    for (auto &transfer : finished) {
        dispatchFinishedTransfer(std::move(transfer));
    }
}

void QCCurlMultiManager::retryDetachTransferRecord(
    const QSharedPointer<QCCurlMultiTransferRecord> &record, CURLcode result, const QString &context)
{
    if (!record || m_isPoisoned.load(std::memory_order_relaxed)
        || m_isShuttingDown.load(std::memory_order_relaxed)) {
        return;
    }

    const auto &domain = record->domain();
    if (domain && domain->driverFailed) {
        finishFailedDomain(domain.get());
        return;
    }
    std::optional<FinishedTransfer> detached;
    {
        QMutexLocker locker(&m_mutex);
        detached = detachTransferRecordLocked(record.data(), result, context.toUtf8().constData());
    }
    if (detached) {
        dispatchFinishedTransfer(std::move(detached.value()));
    }
}

void QCCurlMultiManager::dispatchFinishedTransfer(FinishedTransfer &&transfer)
{
    if (transfer.handshake) {
        transfer.handshake(transfer.persistentRecord->token(),
                           transfer.curlCode,
                           transfer.httpStatusCode);
        return;
    }
    if (transfer.revokePersistentBorrow) {
        transfer.revokePersistentBorrow(transfer.persistentRecord->token(),
                                        transfer.persistentRecord->handle());
        return;
    }
    if (transfer.completion) {
        transfer.completion(std::move(transfer.detachedHandle.value()),
                            transfer.curlCode,
                            transfer.httpStatusCode);
        if (transfer.reply) {
            Q_EMIT requestFinished(transfer.reply.data(), static_cast<int>(transfer.curlCode));
        }
        return;
    }
}

} // namespace QCurl
