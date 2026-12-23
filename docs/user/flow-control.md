# Flow Control（传输级 pause/resume + backpressure + 上传 source pause）

> 本页面向 **QCurl 使用者（下游项目）**，总结当前对外 API 与 flow-control 语义。  
> **Ground Truth：** 如本文与代码不一致，以 `src/QCNetworkReply.h` / `src/QCNetworkAccessManager.h` / `src/QCNetworkRequest.h` 为准。

## 1. 速查：当前 API

### 1.1 `QCNetworkReply`：传输级 pause/resume（仅 Async）

| 当前 API | 说明 | 备注 |
| --- | --- | --- |
| `pauseTransport(PauseMode mode = PauseMode::All)` | 传输级暂停 | 仅 `Running → Paused` 生效，幂等 |
| `resumeTransport()` | 传输级恢复 | 仅 `Paused → Running` 生效，幂等 |

### 1.2 `QCNetworkRequest`：下载 backpressure 配置命名统一

| 当前 API | 说明 | 备注 |
| --- | --- | --- |
| `setBackpressureLimitBytes(qint64)` / `backpressureLimitBytes()` | 高水位线 | 正值启用；0 关闭并清除低水位；负值或不高于既有非零低水位时拒绝 |
| `setBackpressureResumeBytes(qint64)` / `backpressureResumeBytes()` | 低水位线 | 0 使用默认值（`limit/2`）；负值或不小于已启用高水位时拒绝 |

两个 setter 返回 `QCNetworkConfigUpdateResult`，失败保持旧配置，不再链式调用或静默回退默认值。

## 2. 核心语义（避免误用）

### 2.1 `ReplyState::Paused` 仅表达“用户显式传输级 pause”

- `QCNetworkReply::pauseTransport(...)` 进入 `ReplyState::Paused`。
- 下载 backpressure 与上传 source not-ready 造成的暂停属于 **内部流控**：
  - **不改变** `ReplyState`（避免与用户 pause 语义混淆）
  - 通过只读诊断面（getter/signal）提供可观测性（见 2.3、2.4）

### 2.2 `pauseTransport/resumeTransport` 的边界

- 仅 Core 异步 `QCNetworkReply` 生效；非运行态调用保持幂等 no-op。
- 跨线程调用会自动 marshal 到 reply 线程（异步）。
- 仅状态机允许的转换生效：
  - `Running → Paused`（pause）
  - `Paused → Running`（resume）
  - 其他状态/重复调用为幂等 no-op
- `resumeTransport()` 推进同一次传输。原生恢复可同步触发 `readyRead`，其中再次暂停会保留 `Paused`，取消会保留取消终态。
- 上传 source 的同步 `readyRead` 在原生 read callback 返回后恢复发送，恢复动作只作用于发出通知的同一次尝试。

### 2.3 backpressure 是 soft limit（高水位线），允许有界超限

- `backpressureLimitBytes` 表达 **高水位线（soft limit）**，不是 hard cap。
- 由于 libcurl write callback 无法部分消费，`bytesAvailable()` 可能 **短暂超过** `limitBytes`（通常最多一个 callback chunk）。
- 建议 `limitBytes` 不要过小（例如不小于 `16KiB`），否则会频繁 pause/resume，影响吞吐并增加调度开销。

### 2.4 上传发送方向 internal pause 的最小可观测面

manager-level raw-body 流式上传（如 `QCNetworkAccessManager::post(..., QIODevice *, std::nullopt)`）在数据源 `QIODevice` 暂无数据但未 EOF 时，QCurl 可能对发送方向进行内部 pause。

补充边界：

- 该语义只属于 async manager-level raw-body device 合同。
- raw-body device overload 必须从 manager 所在线程调用，且 source `QIODevice` 与 manager/reply 在同一线程。
- Sync raw-body 不承诺 `source-not-ready` 恢复；遇到 `read() == 0 && !atEnd()` 会显式失败。
- `QCNetworkMultipartBody::fromSingleFileDevice(device, ...)` 只保存已校验的元数据并借用源设备，不创建 wrapper；随后在源设备 owner thread 通过 `takeDevice()` 创建 wrapper。发送阶段仍要求 source、wrapper 与 reply/manager 同线程。它要求已知长度且设备可 seek，不属于 unknown-size live producer 入口。

推荐使用以下只读诊断面做排障与一致性验证：

- `QCNetworkReply::isUploadSendPaused() const noexcept`
- `QCNetworkReply::uploadSendPausedChanged(bool paused)`

说明：该状态仅表达内部流控，不包含用户显式 pause，也不改变 `ReplyState`。

### 2.5 CancelToken 析构时的终态 flow 通知

2.4 已批准的[析构取消合同](migration-2.4.md#cancel-token-destruction)将停止与通知分开：token 在 owner thread 析构时同步停止关联的未终态 Reply，但不在 token 派生析构内发 Reply 业务信号。仅本次提交 `Cancelled` 的存活 Reply 在事件循环继续时延迟统一发布终态通知；需要的 flow 退出通知保持既有终态顺序，与 `stateChanged(Cancelled) → cancelled → finished` 使用同一分发，不因延迟而二次转换或重复通知。

在 Reply 所属线程，创建完成后显式调用 `cancel()` 通常同步发出终态信号。若在创建钩子中取消，状态立即生效，必要的流控退出通知和终态信号都在最外层创建流程退出后排队发出。

任一槽同步删除 Reply 即停止后续通知；Reply/parent 提前销毁则撤销待发通知。延迟不持有 Reply 强引用、不保证任意父对象析构栈退出；owner 析构主动推进 nested event loop 前须先断开或失效化业务观察，停循环不保证通知必达。

## 3. 使用示例

### 3.1 传输级暂停/恢复

```cpp
reply->pauseTransport(QCurl::PauseMode::Recv);
reply->resumeTransport();
```

### 3.2 启用下载 backpressure

```cpp
if (request.setBackpressureLimitBytes(64 * 1024)
        != QCurl::QCNetworkConfigUpdateResult::Applied
    || request.setBackpressureResumeBytes(32 * 1024)
        != QCurl::QCNetworkConfigUpdateResult::Applied) {
    qWarning() << "invalid backpressure configuration";
    return;
}
```

### 3.3 观察内部流控状态（推荐用于排障）

```cpp
QObject::connect(reply, &QCurl::QCNetworkReply::backpressureStateChanged,
                 [](bool active, qint64 bufferedBytes, qint64 limitBytes) {
                     Q_UNUSED(bufferedBytes);
                     Q_UNUSED(limitBytes);
                     qDebug() << "backpressure active=" << active;
                 });

QObject::connect(reply, &QCurl::QCNetworkReply::uploadSendPausedChanged,
                 [](bool paused) { qDebug() << "upload send paused=" << paused; });
```

## 4. 相关文档

- [维护者传输实现](../dev/architecture/transport-pause-resume.md)：multi/callback 安全和恢复推进。

## 5. 维护者参考

历史任务仅通过[历史索引](../dev/archive/README.md)追溯，不作为当前状态或更新目标。
