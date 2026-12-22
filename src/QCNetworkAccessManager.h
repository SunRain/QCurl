/**
 * @file
 * @brief 声明网络访问管理器与发送接口。
 */

#ifndef QCNETWORKACCESSMANAGER_H
#define QCNETWORKACCESSMANAGER_H

#include "QCCookie.h"
#include "QCCookieAsyncResult.h"
#include "QCGlobal.h"
#include "QCNetworkHttpMethod.h"
#include "QCNetworkLaneCancelResult.h"
#include "QCNetworkLaneKey.h"
#include "QCNetworkLogger.h"
#include "QCNetworkRequestPriority.h"
#include "QCNetworkSchedulerPolicy.h"

#include <QByteArray>
#include <QByteArrayView>
#include <QFuture>
#include <QObject>
#include <QScopedPointer>
#include <QString>
#include <QUrl>

#include <optional>

Q_MOC_INCLUDE("QCNetworkReply.h")

class QIODevice;

namespace QCurl {
class ShareHandleConfigData;
class HstsAltSvcCacheConfigData;

class QCNetworkBody;
class QCNetworkRequest;
class QCNetworkReply;
class QCNetworkAccessManagerPrivate;
class QCNetworkDownloadToDeviceJob;
class QCNetworkRequestSchedulerTestAccess;
class QCNetworkCache;
class QCNetworkMiddleware;

/**
 * @brief 创建 QCNetworkReply，并持有 manager 级传输策略。
 *
 * manager 保存 cookies、cache、中间件、日志和调度器等共享配置。返回的 reply 遵循
 * QObject 生命周期规则，调用方通常连接信号后通过 deleteLater() 释放。
 * 在所属线程且有事件循环时，网络启动与快速失败都排队处理，工厂返回后连接信号即可观察
 * 终态；正常和失败 reply 均以 manager 为 parent。无事件循环或跨线程调用同步返回失败
 * 结果，跨线程拒绝的 reply 无 parent，须由调用线程释放，不依赖无法投递的排队通知。
 * 启用调度后，入队通知可能同步销毁 reply 或 manager；发生此情况时工厂返回 nullptr。
 *
 * @note 错误生命周期：manager 不保存可查询的“最近一次错误”。同步请求工厂返回非空 reply
 * 只表示请求已接纳，传输结果以该 reply 的终态为准；cookie Future 的完成值是对应调用的
 * 唯一权威结果。
 * @note QObject 借用合同：manager 返回的 reply 由其 QObject parent tree 管理；cache、
 * middleware 等外部服务指针均为可空 non-owning 借用，由调用方保活。所有裸 QObject 指针
 * 只能在其 affinity thread 判空和调用，对象销毁后立即失效。
 */
class QCURL_EXPORT QCNetworkAccessManager : public QObject
{
    Q_OBJECT
public:
    /// 创建调度器、注册 Qt 元类型。libcurl 运行时在首次需要时初始化。
    explicit QCNetworkAccessManager(QObject *parent = nullptr);

    /// 析构网络访问管理器；已创建的 reply 仍遵循 Qt 对象生命周期。
    ~QCNetworkAccessManager() override;

    enum CookieFileModeFlag : int {
        NotOpen   = 0x0,
        ReadOnly  = 0x1,
        WriteOnly = 0x2,
        ReadWrite = ReadOnly | WriteOnly,
    };

    /// 返回当前共享 cookie 文件路径；为空表示未配置。
    QString cookieFilePath() const;

    /// 返回当前 cookie 文件的打开模式。
    CookieFileModeFlag cookieFileMode() const;

    /// 配置共享 cookie 文件路径与打开模式。
    void setCookieFilePath(const QString &cookieFilePath,
                           CookieFileModeFlag flag = CookieFileModeFlag::ReadWrite);

    /// 导入自带域名的 cookie；须开启 shareCookies。失败语义同显式来源重载。
    [[nodiscard]] bool importCookies(const QList<QCCookie> &cookies);
    /**
     * @brief 按显式来源补全 cookie 域名，先应用到内存，再尝试持久化。
     *
     * 校验或快照失败不改变存储。应用失败时尝试恢复原内容，恢复失败则存储不可用。
     * 持久化失败时内存可能已更新；返回 false 不保证原内容不变。可通过 error 取得原因。
     */
    [[nodiscard]] bool importCookies(const QList<QCCookie> &cookies,
                                     const QUrl &originUrl,
                                     QString *error = nullptr);

    /**
     * @brief 导出当前 manager 的 cookies（仅在 shareCookies 开启时可用）。
     * @param filterUrl 可选过滤 URL；为空时返回当前 share context 可见的全部 cookies。
     * 指定协议时，Secure cookie 仅匹配 https/wss；未指定协议时只检查域名与路径。
     * @param error 可选错误输出；返回空值时写入失败原因。
     * @return 空值表示导出失败；空列表表示导出成功但没有匹配 cookie。
     */
    [[nodiscard]] std::optional<QList<QCCookie>> exportCookies(const QUrl &filterUrl,
                                                               QString *error = nullptr) const;
    /// 导出当前 share context 可见的全部 cookies。
    [[nodiscard]] std::optional<QList<QCCookie>> exportCookies() const;

    /// 清空当前 manager 的 cookie store（仅在 shareCookies 开启时可用）。
    [[nodiscard]] bool clearAllCookies(QString *error = nullptr);

    /// 在所属线程异步导入，应用与持久化顺序同同步接口。失败阶段见结果的 policyCode()。
    [[nodiscard]] QFuture<QCCookieOperationResult> importCookiesAsync(const QList<QCCookie> &cookies,
                                                                      const QUrl &originUrl);
    /// 不指定来源时输入须带有效域名；同样可能在内存更新后报告持久化失败。
    [[nodiscard]] QFuture<QCCookieOperationResult> importCookiesAsync(const QList<QCCookie> &cookies);

    /// 在 manager owner thread 异步导出 cookies，并返回唯一的结构化完成结果。
    [[nodiscard]] QFuture<QCCookieExportResult> exportCookiesAsync(const QUrl &filterUrl) const;
    /// 异步导出当前 share context 可见的全部 cookies。
    [[nodiscard]] QFuture<QCCookieExportResult> exportCookiesAsync() const;

    /// 在 manager owner thread 异步清空 cookies，并返回唯一的结构化完成结果。
    [[nodiscard]] QFuture<QCCookieOperationResult> clearAllCookiesAsync();

    /**
     * @brief 选择当前 manager 共享哪些 libcurl share-handle 域。
     *
     * 共享能力默认关闭，仅影响同 manager 的异步 Cookie/SSL session 显式 store，
     * 不共享 DNS/连接。无 SSL share 仍保留所在 CURLM 的隐式 TLS session 缓存。
     */
    class QCURL_EXPORT ShareHandleConfig
    {
    public:
        ShareHandleConfig();
        ShareHandleConfig(const ShareHandleConfig &other);
        ShareHandleConfig(ShareHandleConfig &&other) noexcept;
        ~ShareHandleConfig();

        ShareHandleConfig &operator=(const ShareHandleConfig &other);
        ShareHandleConfig &operator=(ShareHandleConfig &&other) noexcept;

        /// 交换共享值，不分配或复制数据。
        void swap(ShareHandleConfig &other) noexcept;

        [[nodiscard]] bool shareCookies() const noexcept;
        void setShareCookies(bool enabled);

        [[nodiscard]] bool shareSslSession() const noexcept;
        void setShareSslSession(bool enabled);

        [[nodiscard]] bool enabled() const noexcept;

    private:
        QSharedDataPointer<ShareHandleConfigData> d;
    };

    /**
     * @brief 配置持久化 HSTS 与 Alt-Svc cache 文件。
     *
     * 空路径表示禁用对应的 libcurl cache。调用方负责目录生命周期，并决定这些文件是否跨进程复用。
     */
    class QCURL_EXPORT HstsAltSvcCacheConfig
    {
    public:
        HstsAltSvcCacheConfig();
        HstsAltSvcCacheConfig(const HstsAltSvcCacheConfig &other);
        HstsAltSvcCacheConfig(HstsAltSvcCacheConfig &&other) noexcept;
        ~HstsAltSvcCacheConfig();

        HstsAltSvcCacheConfig &operator=(const HstsAltSvcCacheConfig &other);
        HstsAltSvcCacheConfig &operator=(HstsAltSvcCacheConfig &&other) noexcept;

        /// 交换共享值，不分配或复制数据。
        void swap(HstsAltSvcCacheConfig &other) noexcept;

        [[nodiscard]] QString hstsFilePath() const;
        void setHstsFilePath(const QString &path);

        [[nodiscard]] QString altSvcFilePath() const;
        void setAltSvcFilePath(const QString &path);

        [[nodiscard]] bool enabled() const noexcept;

    private:
        QSharedDataPointer<HstsAltSvcCacheConfigData> d;
    };

    /// 配置 multi share handle（默认关闭，仅对异步 multi 路径生效）。
    void setShareHandleConfig(const ShareHandleConfig &config);

    /// 获取最新期望配置，不代表所有在途 easy 已切换。
    [[nodiscard]] ShareHandleConfig shareHandleConfig() const noexcept;

    /// 配置 HSTS/Alt-Svc cache 持久化（默认关闭，显式 opt-in）。
    void setHstsAltSvcCacheConfig(const HstsAltSvcCacheConfig &config);

    /// 获取当前 HSTS/Alt-Svc cache 配置。
    [[nodiscard]] HstsAltSvcCacheConfig hstsAltSvcCacheConfig() const noexcept;

    /// 发送 HEAD 请求（异步），必须在 manager owner thread 调用。
    QCNetworkReply *head(const QCNetworkRequest &request);

    /// 发送 GET 请求（异步），必须在 manager owner thread 调用。
    QCNetworkReply *get(const QCNetworkRequest &request);

    /// 发送 POST 请求（异步，内存请求体），必须在 manager owner thread 调用。
    QCNetworkReply *post(const QCNetworkRequest &request, const QByteArray &data);

    /**
     * @brief 发送 POST 请求（异步，QCNetworkBody）。
     *
     * 若 request 未显式设置 `Content-Type`，会使用 body.contentType()；已显式设置时保持
     * request 原值。
     */
    QCNetworkReply *post(const QCNetworkRequest &request, const QCNetworkBody &body);

    /**
     * @brief 发送 POST 请求（异步，借用 QIODevice 作为 raw body）
     *
     * `device` 由调用方持有，manager/reply 不接管所有权；调用方必须保证它在 reply
     * 结束前保持存活且打开为可读。该重载必须从 manager 所在线程调用，且 `device->thread()`
     * 必须与 manager/reply 线程一致；异步请求还要求该线程有 Qt event loop。
     *
     * 读取从调用时设备的当前 `pos()` 开始。未传 `sizeBytes` 时，seekable device 会按
     * `size() - pos()` 推导剩余长度；sequential 或未知长度 POST 仅在 HTTP/1.1 下按
     * chunked raw-body 合同发送。若重定向、重试或认证协商需要重发 body，源设备必须支持
     * seek 回起点，否则请求会失败。
     *
     * 异步 raw-body 遇到 `read() == 0 && !atEnd()` 可等待 `readyRead()` 恢复；同步
     * raw-body 遇到同样状态会 fail-fast。
     */
    QCNetworkReply *post(const QCNetworkRequest &request,
                         QIODevice *device,
                         std::optional<qint64> sizeBytes = std::nullopt);

    /// 发送 PUT 请求（异步，内存请求体），必须在 manager owner thread 调用。
    QCNetworkReply *put(const QCNetworkRequest &request, const QByteArray &data);

    /**
     * @brief 发送 PUT 请求（异步，QCNetworkBody）。
     *
     * 若 request 未显式设置 `Content-Type`，会使用 body.contentType()；已显式设置时保持
     * request 原值。
     */
    QCNetworkReply *put(const QCNetworkRequest &request, const QCNetworkBody &body);

    /**
     * @brief 发送 PUT 请求（异步，借用 QIODevice 作为 raw body）
     *
     * 所有权、线程、event loop、当前 `pos()`、seek/replay 与 async source-not-ready 语义同
     * `post(..., QIODevice *, sizeBytes)`。PUT 必须具有已知长度：传入非负 `sizeBytes`，
     * 或使用可 seek 设备让实现从 `size() - pos()` 推导；未知长度 PUT 会 fail-fast。
     */
    QCNetworkReply *put(const QCNetworkRequest &request,
                        QIODevice *device,
                        std::optional<qint64> sizeBytes = std::nullopt);

    /// 发送 DELETE 请求（异步、无请求体），必须在 manager owner thread 调用。
    QCNetworkReply *deleteResource(const QCNetworkRequest &request);

    /// 发送 PATCH 请求（异步），必须在 manager owner thread 调用。
    QCNetworkReply *patch(const QCNetworkRequest &request, const QByteArray &data);

    /**
     * @brief 发送 PATCH 请求（异步，QCNetworkBody）。
     *
     * 若 request 未显式设置 `Content-Type`，会使用 body.contentType()；已显式设置时保持
     * request 原值。
     */
    QCNetworkReply *patch(const QCNetworkRequest &request, const QCNetworkBody &body);

    /**
     * @brief 发送显式 custom HTTP 请求（异步、无请求体）。
     *
     * method 必须是 RFC HTTP token，合法 token 按原始字节发送，不转换大小写。
     * 该入口是非标准 HTTP 语义的窄 escape hatch，
     * 常规方法应继续使用 method-specific API。
     */
    QCNetworkReply *sendCustomRequest(const QCNetworkRequest &request, QByteArrayView method);

    /**
     * @brief 发送显式 custom HTTP 请求（异步、内联请求体）。
     *
     * method 必须是 RFC HTTP token，按原始字节发送。该入口用于显式表达 DELETE body 等少量非标准组合，
     * 不暴露 libcurl option、callback 或 replay 语义。
     */
    QCNetworkReply *sendCustomRequest(const QCNetworkRequest &request,
                                      QByteArrayView method,
                                      const QByteArray &data);

    /**
     * @brief 设置当前日志记录器句柄。
     * @param logger 可为空的 opaque 句柄；manager 保存一份值拷贝。
     *
     * 已创建 reply 保留创建时捕获的独立 handle snapshot，后续替换或清空 manager
     * 的 logger 不会改变这些 reply 的日志目标。
     */
    void setLogger(const QCNetworkLoggerHandle &logger);

    /**
     * @brief 返回当前日志记录器句柄。
     * @return 可复制的 opaque 句柄；句柄内 `get()` 的借用只在至少一个同控制块句柄存活时有效。
     */
    [[nodiscard]] QCNetworkLoggerHandle logger() const;

    /**
     * @brief 启用/关闭 libcurl verbose/debug trace（强制脱敏）
     *
     * 默认关闭。开启后会通过 CURLOPT_DEBUGFUNCTION 收集 trace，
     * 并对 Authorization/Cookie 等敏感信息做强制脱敏。
     *
     * @note 输出走 QCNetworkLogger；若未设置 logger，则开启不产生输出。
     */
    void setDebugTraceEnabled(bool enabled);

    /// 获取 debug trace 开关状态。
    [[nodiscard]] bool debugTraceEnabled() const noexcept;

    /// 添加请求/响应中间件（manager 不持有所有权）。
    void addMiddleware(QCNetworkMiddleware *middleware);

    /// 立即结束本次注册；已开始的请求也跳过其尚未执行的回调。
    void removeMiddleware(QCNetworkMiddleware *middleware);

    /// 立即结束全部当前注册，不撤销已完成的请求修改。
    void clearMiddlewares();

    /// 获取当前中间件列表。
    QList<QCNetworkMiddleware *> middlewares() const;

    /**
     * @brief 启用/禁用请求调度器
     *
     * 启用后，异步 `send*()` 会经过调度器管理；关闭后直接创建并执行 reply。
     *
     * `QCNetworkAccessManager` 持有 manager 私有 scheduler。下游调度配置入口是
     * `setSchedulerPolicy()`，无需取得 scheduler 指针。
     */
    void enableRequestScheduler(bool enabled);

    /// 检查调度器是否已启用。
    bool isSchedulerEnabled() const;

    enum class SchedulerCancelScope {
        PendingOnly,
        PendingAndRunning,
    };

    /**
     * @brief 应用 manager-level scheduler admission policy。
     *
     * 必须在 manager owner thread 调用。失败时不修改现有 policy；`error` 非空时写入
     * 校验、owner-thread 或 scheduler 应用失败原因。
     */
    [[nodiscard]] bool setSchedulerPolicy(const QCNetworkSchedulerPolicy &policy,
                                          QString *error = nullptr);

    /// 返回当前 scheduler policy 快照；非 owner thread 调用返回默认值并告警。
    [[nodiscard]] QCNetworkSchedulerPolicy schedulerPolicy() const;

    /// 返回当前 scheduler 统计快照；非 owner thread 调用返回空统计并告警。
    [[nodiscard]] QCNetworkSchedulerStatistics schedulerStatistics() const;

    /**
     * @brief 将本 manager 的 Pending 请求移入 Deferred；其他状态返回 InvalidState。
     * @note QObject 借用合同：reply 不转移所有权；调用方保证其有效性。
     * 所有单请求调度命令只在 owner thread 同步提交，拒绝分类见 SchedulerCommandResult；
     * 不通过后台投递重试，也不改变 reply 的传输状态。重复 defer/undefer 不是 NoChange。
     */
    [[nodiscard]] SchedulerCommandResult deferScheduledRequest(QCNetworkReply *reply);
    /// 将 Deferred 请求以保留的优先级重新入队；其他已跟踪状态返回 InvalidState。
    [[nodiscard]] SchedulerCommandResult undeferScheduledRequest(QCNetworkReply *reply);
    /// 解除调度跟踪并安排取消；Applied 不表示 finished 已送达，再次调用返回 NotTracked。
    [[nodiscard]] SchedulerCommandResult cancelScheduledRequest(QCNetworkReply *reply);
    /// 只改变 Pending 的调度优先级；相同值返回 NoChange，不修改请求内容或抢占传输。
    [[nodiscard]] SchedulerCommandResult setScheduledRequestPriority(
        QCNetworkReply *reply, QCNetworkRequestPriority priority);
    /**
     * @brief 取消指定 scheduler lane 的请求。
     *
     * 必须在 manager owner thread 调用。invalid lane、未注册 lane、未启用 scheduler
     * 或非 owner thread 调用均 fail-closed，不会取消 default lane 或其他 lane。
     *
     * @return 结构化结果；成功且无匹配请求时 `cancelledRequests()` 为 0。
     */
    [[nodiscard]] QCNetworkLaneCancelResult cancelLaneRequests(const QCNetworkLaneKey &lane,
                                                               SchedulerCancelScope scope);

    /**
     * @brief 设置缓存实例
     *
     * 设置后，请求会按各自缓存策略使用该实例。
     * @note manager 不获取缓存所有权，调用方需保证其生命周期
     */
    void setCache(QCNetworkCache *cache);

    /// 获取当前缓存实例。
    QCNetworkCache *cache() const;

Q_SIGNALS:
    /**
     * @brief 初次进入 Pending 或 undefer 恢复入队时通知。
     * @note QObject 借用合同：reply 只供存活期间在 owner thread 借用，不延长生命周期。
     * lane、origin、priority 为事件产生时已提交的值快照，可复制保存。
     * queued 接收者仅观察历史事件，不可假定 reply 仍有效；延后操作须在对象有效时
     * 预先捕获 QPointer，并回 owner thread 复查。其余调度请求通知沿用此载荷合同。
     */
    void schedulerRequestQueued(QCNetworkReply *reply,
                                const QCNetworkLaneKey &lane,
                                const QString &origin,
                                QCNetworkRequestPriority priority);
    /// Pending 优先级实际变化时通知；不冒充再次入队，无变化时不通知。
    void schedulerRequestPriorityChanged(QCNetworkReply *reply,
                                         const QCNetworkLaneKey &lane,
                                         const QString &origin,
                                         QCNetworkRequestPriority priority);
    /// owner-thread 同步取消窗口；取消生效后不 execute、不发 Started；queued 槽没有否决权。
    void schedulerRequestAboutToStart(QCNetworkReply *reply,
                                      const QCNetworkLaneKey &lane,
                                      const QString &origin,
                                      QCNetworkRequestPriority priority);
    /// execute 已提交且本次启动仍有效；不表示已连接或已传输字节。
    void schedulerRequestStarted(QCNetworkReply *reply,
                                 const QCNetworkLaneKey &lane,
                                 const QString &origin,
                                 QCNetworkRequestPriority priority);
    /// 本次调度取消已提交且最多通知一次；不表示传输清理或 finished 已完成。
    void schedulerRequestCancelled(QCNetworkReply *reply,
                                   const QCNetworkLaneKey &lane,
                                   const QString &origin,
                                   QCNetworkRequestPriority priority);
    /// Pending 从非空变为空时通知一次；不表示 Running/Deferred 为空或所有请求完成。
    void schedulerPendingQueueEmpty();

private:
    Q_DISABLE_COPY_MOVE(QCNetworkAccessManager)

    friend class QCNetworkDownloadToDeviceJob;
    friend class QCNetworkResumableDownloadJob;
    friend class QCNetworkRequestSchedulerTestAccess;

    Q_DECLARE_PRIVATE(QCNetworkAccessManager)
    QScopedPointer<QCNetworkAccessManagerPrivate> d_ptr;
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCNetworkAccessManager::ShareHandleConfig)
Q_DECLARE_SHARED_NS_EXT(QCurl, QCNetworkAccessManager::HstsAltSvcCacheConfig)

#endif // QCNETWORKACCESSMANAGER_H
