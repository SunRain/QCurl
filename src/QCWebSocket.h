/**
 * @file
 * @brief 声明 WebSocket 客户端接口。
 */

#ifndef QCWEBSOCKET_H
#define QCWEBSOCKET_H

#include "QCGlobal.h"
#include "QCWebSocketCommandResult.h"

#ifdef QCURL_WEBSOCKET_SUPPORT

#include <QByteArray>
#include <QObject>
#include <QScopedPointer>
#include <QSharedDataPointer>
#include <QString>
#include <QUrl>

#include <chrono>

namespace QCurl {

// 前向声明
class QCWebSocketPrivate;
class QCWebSocketOptionsData;
class QCWebSocketReconnectPolicy;
class QCNetworkSslConfig;

/**
 * @brief WebSocket 连接配置值类型。
 *
 * 统一承载连接超时、TLS、重连、缓冲上限和自动 Pong 配置。
 * 校验失败的库自产诊断使用固定英文，不随应用翻译器变化。
 */
class QCURL_OTHER_EXTRAS_EXPORT QCWebSocketOptions
{
public:
    QCWebSocketOptions();
    QCWebSocketOptions(const QCWebSocketOptions &other);
    /// 移动共享配置；源对象可析构或重新赋值。
    QCWebSocketOptions(QCWebSocketOptions &&other) noexcept;
    ~QCWebSocketOptions();

    QCWebSocketOptions &operator=(const QCWebSocketOptions &other);
    /// 移动赋值共享配置；源对象可析构或重新赋值。
    QCWebSocketOptions &operator=(QCWebSocketOptions &&other) noexcept;

    /// 交换共享配置，不分离或分配数据。
    void swap(QCWebSocketOptions &other) noexcept;

    [[nodiscard]] std::chrono::milliseconds connectTimeout() const noexcept;
    [[nodiscard]] bool setConnectTimeout(std::chrono::milliseconds timeout,
                                         QString *error = nullptr);

    [[nodiscard]] QCNetworkSslConfig sslConfig() const;
    void setSslConfig(const QCNetworkSslConfig &config);

    [[nodiscard]] QCWebSocketReconnectPolicy reconnectPolicy() const;
    void setReconnectPolicy(const QCWebSocketReconnectPolicy &policy);

    [[nodiscard]] bool autoPongEnabled() const noexcept;
    void setAutoPongEnabled(bool enabled);

    [[nodiscard]] qint64 maxFrameBytes() const noexcept;
    [[nodiscard]] bool setMaxFrameBytes(qint64 bytes, QString *error = nullptr);

    [[nodiscard]] qint64 maxMessageBytes() const noexcept;
    [[nodiscard]] bool setMaxMessageBytes(qint64 bytes, QString *error = nullptr);

    [[nodiscard]] qint64 maxPendingSendBytes() const noexcept;
    [[nodiscard]] bool setMaxPendingSendBytes(qint64 bytes, QString *error = nullptr);

    [[nodiscard]] qint64 maxReceiveBufferBytes() const noexcept;
    [[nodiscard]] bool setMaxReceiveBufferBytes(qint64 bytes, QString *error = nullptr);

    [[nodiscard]] std::chrono::milliseconds closeHandshakeTimeout() const noexcept;
    /// 支持 1 至 INT_MAX 毫秒；超出范围时保留上一次有效设置。
    [[nodiscard]] bool setCloseHandshakeTimeout(std::chrono::milliseconds timeout,
                                                QString *error = nullptr);

private:
    QSharedDataPointer<QCWebSocketOptionsData> d;
};

/**
 * @brief WebSocket 客户端
 *
 * 封装基于 libcurl 的 WebSocket 连接、消息收发和关闭握手。
 * 所有方法都要求在对象所属线程中调用。
 *
 * @note 错误生命周期：命令同步拒绝只记录在 `QCWebSocketCommandResult`；`open()` 开始新
 * 连接周期并清空旧连接错误，`errorOccurred()` 与 `errorString()` 只描述当前周期。
 * 成功连接周期的错误文本为空，socket owner thread 上的状态查询是权威来源。
 * @note QObject 借用合同：构造参数 `parent` 可为空；非空 parent 拥有 socket，析构后所有
 * 外部裸指针立即失效。parent 与 socket 必须位于同一 affinity thread。
 */
class QCURL_OTHER_EXTRAS_EXPORT QCWebSocket : public QObject
{
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY stateChanged FINAL)
    Q_PROPERTY(QUrl url READ url CONSTANT FINAL)
    Q_PROPERTY(bool isValid READ isValid NOTIFY isValidChanged FINAL)

public:
    /**
     * @brief WebSocket 连接状态
     */
    enum class State {
        Unconnected, ///< 初始状态或等待自动重连
        Connecting,  ///< 连接中
        Connected,   ///< 已连接（可以收发消息）
        Closing,     ///< 关闭中（正在执行关闭握手）
        Closed,      ///< 已关闭
    };
    Q_ENUM(State)

    /**
     * @brief WebSocket 关闭状态码
     *
     * 符合 RFC 6455 定义的标准关闭代码。
     *
     * @see https://datatracker.ietf.org/doc/html/rfc6455#section-7.4
     */
    enum class CloseCode {
        Normal             = 1000, ///< 正常关闭
        GoingAway          = 1001, ///< 端点离开（如浏览器页面关闭）
        ProtocolError      = 1002, ///< 协议错误
        UnsupportedData    = 1003, ///< 不支持的数据类型
        NoStatusReceived   = 1005, ///< 未收到状态码（保留，不应发送）
        AbnormalClosure    = 1006, ///< 异常关闭（保留，不应发送）
        InvalidPayload     = 1007, ///< 无效的载荷数据
        PolicyViolation    = 1008, ///< 策略违规
        MessageTooBig      = 1009, ///< 消息过大
        MandatoryExtension = 1010, ///< 缺少必需的扩展
        InternalError      = 1011, ///< 服务器内部错误
        ServiceRestart     = 1012, ///< 服务重启
        TryAgainLater      = 1013, ///< 稍后重试
        BadGateway         = 1014, ///< 网关错误
        TlsHandshake       = 1015, ///< TLS 握手失败（保留，不应发送）
    };
    Q_ENUM(CloseCode)

    /**
     * @brief 构造函数
     *
     * @param url WebSocket 服务器 URL（ws:// 或 wss://）
     * @param options WebSocket 连接配置值类型
     * @param parent 可空的 QObject owner；parent 与 socket 必须处于同一线程，parent 析构后
     *        socket 指针立即失效。
     */
    explicit QCWebSocket(const QUrl &url,
                         const QCWebSocketOptions &options,
                         QObject *parent = nullptr);

    /**
     * @brief 析构函数
     *
     * 自动关闭连接并清理资源。
     */
    ~QCWebSocket() override;

    // ==================
    // 连接管理
    // ==================

    /**
     * @brief 打开 WebSocket 连接
     *
     * 异步建立到服务器的连接。连接成功后发射 connected() 信号。
     * 如果连接失败，发射 errorOccurred() 信号。最终握手失败进入 Closed，
     * 已安排的自动重连等待使用 Unconnected。
     * @return 同步命令接受结果；`Accepted` 只表示连接流程已启动，不表示握手完成。
     *         wrong-thread 或状态拒绝不会改变连接状态和连接错误。
     *
     * @note 仅在 Connecting / Connected / Closing 状态下无效；Closed 状态可再次调用，
     *       用于在同一对象上重新建立连接。
     *
     * @see connected(), errorOccurred()
     */
    [[nodiscard]] QCWebSocketCommandResult open();

    /**
     * @brief 关闭 WebSocket 连接
     *
     * 执行优雅的关闭握手。发送关闭帧并等待服务器响应。
     * 关闭完成后发射 disconnected() 信号。
     *
     * @param closeCode 关闭状态码
     * @param reason 关闭原因描述（可为空，最大 123 字节）
     * @return 关闭帧入队即接受，不代表发送或握手成功。入队前若同步回调中止了连接，
     *         返回 InvalidState，接受字节数为零。线程、初始状态或关闭码校验失败不改变连接。
     * @see disconnected(), CloseCode
     */
    [[nodiscard]] QCWebSocketCommandResult close(CloseCode closeCode, const QString &reason);

    /// 使用 Normal 关闭码和空原因发起关闭握手；接受与拒绝规则同完整重载。
    [[nodiscard]] QCWebSocketCommandResult close();

    /// 使用指定关闭码和空原因发起关闭握手；接受与拒绝规则同完整重载。
    [[nodiscard]] QCWebSocketCommandResult close(CloseCode closeCode);

    /**
     * @brief 中止 WebSocket 连接
     *
     * 立即关闭连接，不执行关闭握手，并取消已安排的自动重连。可随后显式调用 open()。
     *
     * @note 仅在 socket owner thread 调用。此方法不发送关闭帧。
     */
    void abort();

    // ==================
    // 消息发送
    // ==================

    /**
     * @brief 发送文本消息
     *
     * @param message 要发送的文本消息（UTF-8 编码）
     * @return 同步命令接受结果；`acceptedBytes()` 是进入异步发送链路的 UTF-8 字节数，
     *         不表示已经完成网络交付。拒绝不会改变连接状态和连接错误。
     *
     * @note 只能在 Connected 状态下发送消息
     */
    [[nodiscard]] QCWebSocketCommandResult sendTextMessage(const QString &message);

    /**
     * @brief 发送二进制消息
     *
     * @param data 要发送的二进制数据
     * @return 同步命令接受结果；`acceptedBytes()` 是进入异步发送链路的字节数，
     *         不表示已经完成网络交付。拒绝不会改变连接状态和连接错误。
     *
     * @note 只能在 Connected 状态下发送消息
     */
    [[nodiscard]] QCWebSocketCommandResult sendBinaryMessage(const QByteArray &data);

    /**
     * @brief 发送 Ping 帧
     *
     * 用于心跳检测。服务器应该响应 Pong 帧。
     *
     * @param payload 可选的载荷数据（最大 125 字节）
     * @return 同步命令接受结果；超过 125 字节时拒绝且不截断 payload，也不改变连接状态
     *         和连接错误。
     *
     * @note libcurl 可能会自动处理 Pong 响应
     *
     * @see pongReceived()
     */
    [[nodiscard]] QCWebSocketCommandResult ping(const QByteArray &payload);

    /// 发送空载荷 Ping；接受与拒绝规则同带载荷重载。
    [[nodiscard]] QCWebSocketCommandResult ping();

    /**
     * @brief 发送 Pong 帧
     *
     * 当启用 NOAUTOPONG（options().setAutoPongEnabled(false) 后 setOptions()）时，可用于手动响应服务端的 Ping。
     *
     * @param payload 可选的载荷数据（最大 125 字节）
     * @return 同步命令接受结果；超过 125 字节时拒绝且不截断 payload，也不改变连接状态
     *         和连接错误。
     *
     * @see pingReceived()
     */
    [[nodiscard]] QCWebSocketCommandResult pong(const QByteArray &payload);

    /// 发送空载荷 Pong；接受与拒绝规则同带载荷重载。
    [[nodiscard]] QCWebSocketCommandResult pong();

    /**
     * @brief 返回 WebSocket 配置。
     */
    [[nodiscard]] QCWebSocketOptions options() const;

    /**
     * @brief 设置 WebSocket 配置。
     *
     * 只能在对象所属线程的未连接状态或 Closed 状态下调用。
     * 错误线程同步拒绝，不读取连接状态或修改配置。
     * @param options 新配置；成功时复制到 socket。
     * @param error 可选诊断输出；失败时写入原因，成功时清空，连接错误不受影响。
     * @return 配置已更新时返回 true；拒绝时原配置不变。
     */
    [[nodiscard]] bool setOptions(const QCWebSocketOptions &options, QString *error = nullptr);

    // ==================
    // 状态查询
    // ==================

    /**
     * @brief 获取当前连接状态
     *
     * @return State 当前状态
     */
    [[nodiscard]] State state() const;

    /**
     * @brief 获取 WebSocket 服务器 URL
     *
     * @return QUrl WebSocket URL
     */
    [[nodiscard]] QUrl url() const;

    /**
     * @brief 获取最后一次错误的描述
     *
     * 仅表示当前连接生命周期错误：新一轮已接受的 open() 会清空旧值，后续连接或协议
     * 错误会更新并发射 errorOccurred()。同步命令拒绝只记录在返回的
     * QCWebSocketCommandResult 中，不会写入此状态。
     * 库自产的开发者诊断使用固定英文；libcurl 等依赖的原始错误文本不做语言改写。
     * 与协议 close reason 共用的文本保留线上字节，不作为诊断文案翻译。
     *
     * @return 当前连接生命周期的诊断文本；没有连接错误时返回空字符串。
     */
    [[nodiscard]] QString errorString() const;

    /**
     * @brief 检查连接是否有效
     *
     * @return bool true 表示连接有效（已连接），false 表示未连接或已关闭
     */
    [[nodiscard]] bool isValid() const;

Q_SIGNALS:
    /**
     * @brief 连接成功信号
     *
     * 当 WebSocket 连接成功建立后发射此信号。
     * 此时可以开始发送和接收消息。
     */
    void connected();

    /**
     * @brief 连接断开信号
     *
     * 当 WebSocket 连接关闭后发射此信号。
     * 可能是主动关闭或被动断开。
     */
    void disconnected();

    /**
     * @brief 状态变化信号
     *
     * @param state 新的连接状态
     *
     * 当连接状态改变时发射此信号。
     */
    void stateChanged(State state);

    /**
     * @brief 连接有效性变化信号
     *
     * @param valid 新的连接有效性，仅在进入或离开 Connected 状态时变化
     */
    void isValidChanged(bool valid);

    /**
     * @brief 接收到文本消息信号
     *
     * @param message 接收到的文本消息（UTF-8 解码）
     *
     * 当从服务器接收到文本帧时发射此信号。
     */
    void textMessageReceived(const QString &message);

    /**
     * @brief 接收到二进制消息信号
     *
     * @param data 接收到的二进制数据
     *
     * 当从服务器接收到二进制帧时发射此信号。
     */
    void binaryMessageReceived(const QByteArray &data);

    /**
     * @brief 接收到 Pong 响应信号
     *
     * @param payload Pong 帧的载荷数据
     *
     * 当从服务器接收到 Pong 帧时发射此信号。
     * 通常是对之前发送的 Ping 的响应。
     */
    void pongReceived(const QByteArray &payload);

    /**
     * @brief 接收到 Ping 帧信号
     *
     * @param payload Ping 帧载荷数据
     *
     * @note 当禁用自动 Pong（options().setAutoPongEnabled(false) 后 setOptions()）时，应用需显式调用 pong() 回复
     */
    void pingReceived(const QByteArray &payload);

    /**
     * @brief 接收到 Close 帧信号
     *
     * @param closeCode Close 帧携带的 wire 状态码（RFC 6455）
     * @param reason 关闭原因（UTF-8）
     */
    void closeReceived(int closeCode, const QString &reason);

    /**
     * @brief 错误发生信号
     *
     * @param errorString 错误描述
     *
     * 当连接、协议或异步发送链路发生错误时发射。同步命令拒绝不发射该信号，调用方应
     * 检查 QCWebSocketCommandResult。
     * 文本来源和语言边界与 errorString() 相同，不保证外部内容或协议关闭原因为英文。
     */
    void errorOccurred(const QString &errorString);

    /**
     * @brief SSL 错误详细信号
     *
     * @param errors SSL 错误详情列表（每个错误一行描述）
     */
    void sslErrorsDetailed(const QStringList &errors);

    /**
     * @brief 重连尝试信号
     *
     * 当启用自动重连后，每次重连尝试前发射此信号。
     *
     * @param attemptCount 当前重连尝试次数（从 1 开始）
     * @param closeCode 导致断开的关闭状态码
     * @see setOptions(), QCWebSocketReconnectPolicy
     */
    void reconnectAttempt(int attemptCount, CloseCode closeCode);

private:
    Q_DISABLE_COPY_MOVE(QCWebSocket)

    Q_DECLARE_PRIVATE(QCWebSocket)
    QScopedPointer<QCWebSocketPrivate> d_ptr;
};

} // namespace QCurl

Q_DECLARE_SHARED_NS_EXT(QCurl, QCWebSocketOptions)

#endif // QCURL_WEBSOCKET_SUPPORT
#endif // QCWEBSOCKET_H
