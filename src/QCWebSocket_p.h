/**
 * @file
 * @brief 声明 QCWebSocket 的内部状态与辅助接口。
 */

#ifndef QCWEBSOCKET_P_H
#define QCWEBSOCKET_P_H

#include "QCWebSocket.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

#include "QCNetworkSslConfig.h"
#include "QCWebSocketReconnectPolicy.h"
#include "private/QCCurlOptionAdapter_p.h"
#include "private/QCCurlPersistentTransferBridge_p.h"
#include "private/QCWebSocketSendQueue_p.h"

#include <QByteArray>
#include <QPointer>
#include <QSocketNotifier>
#include <QTimer>

#include <curl/curl.h>
#include <curl/websockets.h>

namespace QCurl {

namespace Internal {

enum class SignalEmissionResult {
    Alive,
    Destroyed,
};

template<typename EmitSignal>
[[nodiscard]] SignalEmissionResult emitWebSocketSignal(QCWebSocket *socket, EmitSignal &&emitSignal)
{
    const QPointer<QCWebSocket> guard(socket);
    emitSignal(socket);
    return guard ? SignalEmissionResult::Alive : SignalEmissionResult::Destroyed;
}

#ifdef QCURL_ENABLE_TEST_HOOKS
/// 观察真实原生发送结果，测试不得从观察回调修改 socket。
using WebSocketSendObserver = void (*)(size_t requested, size_t sent, CURLcode result);
void setWebSocketSendObserverForTest(WebSocketSendObserver observer);
/// 让下一次带指定标志位的帧不调用 curl_ws_send，直接返回注入的原生失败；每次只消费一次。
void failNextWebSocketSendForTest(unsigned int flags, CURLcode result);
/// 返回进程期 WebSocket header backing quarantine 中的对象数量。
[[nodiscard]] Q_DECL_HIDDEN int quarantinedWebSocketHeaderBackingCountForTest() noexcept;
#endif

} // namespace Internal

/**
 * @brief QCWebSocket 的私有实现类
 *
 * 使用 Pimpl 模式隐藏实现细节，管理 libcurl WebSocket 资源和消息处理。
 *
 * @internal
 */
class QCWebSocketPrivate
{
    Q_DECLARE_PUBLIC(QCWebSocket)

public:
    /**
     * @brief 构造函数
     * @param parent 指向公共接口对象的指针
     */
    explicit QCWebSocketPrivate(QCWebSocket *parent);

    /**
     * @brief 析构函数
     *
     * 自动清理所有资源（curl 句柄、定时器等）。
     */
    ~QCWebSocketPrivate();

    // ==================
    // 核心状态
    // ==================

    /// 当前 WebSocket 连接状态
    QCWebSocket::State state     = QCWebSocket::State::Unconnected;
    quint64 connectionGeneration = 0; ///< 作废旧连接的排队工作和信号后续操作。

    /// WebSocket 服务器 URL
    QUrl url;

    /// 最后一次错误的描述信息
    QString errorString;

    // ==================
    // libcurl 资源（RAII 管理）
    // ==================

    quintptr transferToken = 0;
    std::shared_ptr<QCCurlPersistentTransferBorrow> transportBorrow;

    // ==================
    // 消息处理
    // ==================

    /// 接收消息的定时器（轮询模式，每 50ms 检查一次）
    QTimer *receiveTimer = nullptr;

    /// 分片消息的累积缓冲区（用于处理 CURLWS_CONT 标志）
    QByteArray fragmentBuffer;

    /// 当前 frame 已经接收的字节数。
    qint64 currentFrameBytes = 0;

    /// 当前分片消息类型（0=无；值为 CURLWS_TEXT / CURLWS_BINARY）
    unsigned int fragmentTypeFlags = 0;

    /// 当前控制帧的独立有界缓冲，不与分片数据消息共享状态。
    QByteArray controlFrameBuffer;
    unsigned int controlFrameFlags = 0;

    // ==================
    // 自动重连状态（Other Extras 组件，Preview 成熟度）
    // ==================

    /// 连接配置。
    QCWebSocketOptions options;

    /// 当前重连尝试次数（从 0 开始，连接成功后重置）
    int reconnectAttemptCount = 0;

    /// 最后一次关闭的状态码（用于判断是否可重连）。
    QCWebSocket::CloseCode lastCloseCode = QCWebSocket::CloseCode::AbnormalClosure;

    /// Close 帧携带的原始 wire 状态码；应用自定义码只用于 closeReceived 上报。
    int lastWireCloseCode = static_cast<int>(QCWebSocket::CloseCode::AbnormalClosure);

    /// 是否允许最后一个标准/内部合成关闭状态码参与 typed retry policy。
    bool hasRetriableCloseCode = false;

    /// 重连定时器（用于延迟重连）
    QTimer *reconnectTimer = nullptr;

    /// 防止公共对象析构和 private 析构重复执行资源撤销。
    bool destructionTeardownComplete = false;

    // ==================
    // SSL/TLS 配置（v2.4.1）
    // ==================

    /// libcurl TLS 字符串选项需要在 easy handle 生命周期内保持有效。
    QByteArray sslCaInfoUtf8;
    QByteArray sslCertUtf8;
    QByteArray sslKeyUtf8;
    QByteArray sslKeyPasswordUtf8;

    // ==================
    // ==================
    // 事件驱动收发（v2.4.2）
    // ==================

    QSocketNotifier *socketReadNotifier  = nullptr;
    QSocketNotifier *socketWriteNotifier = nullptr;
    bool eventDrivenMode                 = false;
    std::optional<quint64> queuedReceiveGeneration;
    void queueReceiveContinuation(quint64 generation);

    Internal::QCWebSocketSendQueue sendQueue;
    bool closeFrameSent    = false;
    bool peerCloseReceived = false;
    QTimer *closeTimer     = nullptr;

    /// WebSocket 握手 header list，cleanup 时必须显式解除 CURLOPT_HTTPHEADER 绑定。
    Internal::CurlOptions::CurlSlistOwner requestHeaders;

    // ==================
    // 内部方法
    // ==================

    /**
     * @brief 设置新的连接状态
     * @param newState 新的状态值
     *
     * 更新内部状态并发射 stateChanged() 信号。
     */
    [[nodiscard]] Internal::SignalEmissionResult setState(QCWebSocket::State newState);

    /**
     * @brief 处理从服务器接收的数据
     *
     * 使用 curl_ws_recv() 接收 WebSocket 帧，根据帧类型（TEXT/BINARY/PING/PONG/CLOSE）
     * 分别处理，并发射相应的信号。
     *
     * @note 此方法由 socket notifier 或轮询定时器调用。
     */
    [[nodiscard]] Internal::SignalEmissionResult processIncomingData();

    /// 提交 Connecting 并在当前连接代次排队握手。
    void startOpen();

    /// 取消重连等待，并清除触发重连所需的关闭状态。
    void cancelReconnect();

    /// 记录错误并发射 errorOccurred()；由调用方继续提交连接终态。
    [[nodiscard]] Internal::SignalEmissionResult handleError(const QString &error);

    /// 撤销当前传输，随后根据重连策略安排重连或提交最终断开。
    [[nodiscard]] Internal::SignalEmissionResult cleanupConnection(CURL *detachedHandle = nullptr);

    /// 同步撤销析构期资源；不发射业务信号、不重连，也不依赖 DeferredDelete。
    void teardownForDestruction();

    /// 返回 manager-owned connection 中的 easy handle。
    [[nodiscard]] CURL *transportHandle() const noexcept;

    /// 处理 multi 驱动的握手完成通知；token 对应的传输在 teardown 前持有 easy handle。
    void onHandshakeFinished(quintptr token, CURLcode result, long httpStatus);
    void onTransportRevoked(quintptr token, CURL *detachedHandle);
    void resetTransport(CURL *detachedHandle = nullptr);

    /**
     * @brief 清理握手 header list，并从 easy handle 上解除绑定。
     * @return 已安全解除绑定或当前没有 header list 时返回 true。
     */
    [[nodiscard]] bool clearRequestHeaders();
    [[nodiscard]] bool clearRequestHeaders(CURL *curl);

    /**
     * @brief 发送 WebSocket 数据帧
     * @param data 要发送的数据
     * @param flags WebSocket 帧标志（CURLWS_TEXT、CURLWS_BINARY 等）
     * @return 实际发送的字节数，失败返回 -1
     */
    [[nodiscard]] QCWebSocketCommandResult sendFrame(const QByteArray &data, unsigned int flags);
    [[nodiscard]] QCWebSocketCommandResult enqueueFrame(const QByteArray &data,
                                                        unsigned int flags,
                                                        bool closeFrame = false);
    [[nodiscard]] Internal::SignalEmissionResult flushSendQueue();
    [[nodiscard]] QCWebSocketCommandResult queueCloseFrame(QCWebSocket::CloseCode closeCode,
                                                           const QByteArray &reason);
    [[nodiscard]] QCWebSocketCommandResult queueClosePayload(const QByteArray &payload);
    [[nodiscard]] Internal::SignalEmissionResult protocolError(QCWebSocket::CloseCode closeCode,
                                                               const QString &message);

    // ==================
    // 事件驱动接收方法（v2.4.2）
    // ==================

    /**
     * @brief 获取 WebSocket 的底层 socket 描述符
     * @return socket 文件描述符，失败返回 CURL_SOCKET_BAD
     *
     * 使用 CURLINFO_ACTIVESOCKET 从 curl 句柄获取活动 socket。
     * 仅在连接成功后有效。
     */
    curl_socket_t getSocketDescriptor();

    /**
     * @brief 启用事件驱动接收
     *
     * 尝试获取 socket 并创建 QSocketNotifier。
     * 如果失败，自动降级到 QTimer 轮询模式。
     *
     * @note 在连接成功后调用
     */
    [[nodiscard]] Internal::SignalEmissionResult enableEventDrivenReceive();

    /**
     * @brief 降级到轮询模式（QTimer）
     *
     * 当无法获取 socket 描述符时使用。
     * 创建 QTimer 每 50ms 轮询一次。
     */
    void fallbackToPollingMode();

    // ==================
    // 自动重连方法（Other Extras 组件，Preview 成熟度）
    // ==================

    /// 提交重连等待或最终断开，并发布相应信号。
    [[nodiscard]] Internal::SignalEmissionResult handleDisconnection();

    /// 从当前代次的定时器开始下一次握手，保留尝试计数。
    void attemptReconnect();

private:
    /// 指向公共接口对象的指针（用于 Q_DECLARE_PUBLIC 宏）
    QCWebSocket *q_ptr;

    Q_DISABLE_COPY(QCWebSocketPrivate)
};

} // namespace QCurl

#endif // QCURL_WEBSOCKET_SUPPORT
#endif // QCWEBSOCKET_P_H
