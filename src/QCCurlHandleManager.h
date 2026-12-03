/**
 * @file
 * @brief 声明 easy handle 生命周期守卫。
 */

#ifndef QCCURLHANDLEMANAGER_H
#define QCCURLHANDLEMANAGER_H

#include "private/QCurlRuntimeState_p.h"

#include <QByteArray>
#include <QSharedPointer>
#include <QString>
#include <QtGlobal>

#include <cstddef>
#include <curl/curl.h>

namespace QCurl {

struct QCNetworkReplyTransferState;

/**
 * @brief internal easy handle / header list 生命周期守卫
 *
 * 负责管理 `CURL*` 与附属 `curl_slist*` 的释放，供库内实现复用。
 */
class QCCurlHandleManager
{
public:
    /**
     * @brief 初始化 easy handle
     *
     * 若 `curl_easy_init()` 失败，`handle()` 返回 `nullptr`。
     */
    QCCurlHandleManager();

    /// 构造不创建原生资源的空守卫，用于不可归还 handle 的完成通知。
    explicit QCCurlHandleManager(std::nullptr_t) noexcept;

    /**
     * @brief 释放 easy handle 与 header list
     */
    ~QCCurlHandleManager();

    /// 转移 easy handle 与 header list 的所有权。
    QCCurlHandleManager(QCCurlHandleManager &&other) noexcept;

    /// 通过移动赋值接管另一个守卫中的 libcurl 资源。
    QCCurlHandleManager &operator=(QCCurlHandleManager &&other) noexcept;

    /// 禁止拷贝，避免重复释放底层句柄。
    QCCurlHandleManager(const QCCurlHandleManager &)            = delete;
    QCCurlHandleManager &operator=(const QCCurlHandleManager &) = delete;

    /**
     * @brief 获取 curl easy handle 指针
     *
     * @return `CURL*`；初始化失败时返回 `nullptr`
     */
    [[nodiscard]] CURL *handle() const noexcept { return m_curlHandle; }

    /**
     * @brief 获取 HTTP header 列表
     *
     * @return 当前 header list；未添加任何 header 时为 `nullptr`
     */
    [[nodiscard]] curl_slist *headerList() const noexcept { return m_headerList; }

    /**
     * @brief 添加 HTTP header
     *
     * @param header 形如 `"Key: Value"` 的 header 行
     *
     * 失败时保留已有 header list，不会覆盖为 `nullptr`。
     */
    [[nodiscard]] bool appendHeader(const QByteArray &header);

    /**
     * @brief 检查句柄是否有效
     *
     * @return bool true 表示句柄有效，false 表示初始化失败
     */
    [[nodiscard]] bool isValid() const noexcept { return m_curlHandle != nullptr; }

    /// 返回句柄创建失败诊断；全局初始化失败时与所有入口保持一致。
    [[nodiscard]] QString initializationError() const { return m_initializationError; }

    /// 让原生借用数据随 handle 移动并存活至 cleanup；不延长 reply 的 QObject 寿命。
    void retainTransferState(const QSharedPointer<QCNetworkReplyTransferState> &state) noexcept;

#ifdef QCURL_ENABLE_TEST_HOOKS
    /// 返回实际完成 easy cleanup 的累计次数，用于验证移动与事件丢弃时的单次释放。
    [[nodiscard]] static int cleanupCountForTest() noexcept;
#endif

private:
    void cleanup() noexcept;
    Internal::RuntimeLease m_runtimeLease; ///< 覆盖 easy/header 对象图的进程运行时 lease。
    QSharedPointer<QCNetworkReplyTransferState> m_transferState;
    CURL *m_curlHandle       = nullptr; ///< curl easy handle
    curl_slist *m_headerList = nullptr; ///< HTTP header 列表
    QString m_initializationError;      ///< easy/global 初始化失败诊断
};

} // namespace QCurl

#endif // QCCURLHANDLEMANAGER_H
