# 迁移到 QCurl 2.3

2.3.0 开启新的兼容版本线。升级时使用同一版本的 Core、Other Extras 和 TestSupport，重新编译和链接应用。Linux 两个运行库的 SONAME 为 `.so.2.3`。

## 包版本

```cmake
find_package(QCurl 2.3.0 CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE QCurl::QCurl)
```

Blocking Extras、Other Extras 和 TestSupport 仍通过 `COMPONENTS` 显式选择。pkg-config consumer 同时限定上下界。

```bash
pkg-config --exists 'qcurl >= 2.3.0' 'qcurl < 2.4.0'
```

## WebSocket 重连策略

`setMaxRetries()`、`setInitialDelay()`、`setMaxDelay()`、`setBackoffMultiplier()` 返回 `UpdateResult` 并带有 `[[nodiscard]]`，函数声明移除了 `noexcept`。调用方应检查更新结果，使用成员函数指针的代码须更新类型。

```cpp
QCurl::QCWebSocketReconnectPolicy policy;
using UpdateResult = QCurl::QCWebSocketReconnectPolicy::UpdateResult;
if (policy.setMaxRetries(5) != UpdateResult::Applied
    || policy.setInitialDelay(std::chrono::milliseconds(1000)) != UpdateResult::Applied) {
    return;
}
```

负次数、负延迟、超过 `INT_MAX` 毫秒的延迟、负乘数与非有限乘数返回 `InvalidArgument`，原策略值保留。关闭握手超时采用相同的定时器范围。`abort()` 取消自动重连，最终失败进入 `Closed`。连接池在重连等待期间保留活动 lease 和容量占用。

## 缓存与下载

缓存键加入实际生效的正文解码方式。手工创建 `QCNetworkCacheRequestKey` 时，用 `setResponseBodyDecodingEnabled()` 匹配实际请求的解码方式。磁盘格式升级为 v5，v4 条目失效重建，升级后的首次访问可能重新下载正文。

`OnlyCache` 缺少后端或未命中时返回 `InvalidRequest`，该路径不会发送网络请求。HEAD 的最终 validator 或长度冲突会失效旧 GET 实体。304 年龄按本次验证交换计算。

设备与文件下载在成功前消费剩余缓冲正文。续传追加失败时恢复原长度。需要确认本地前缀版本时，保存原响应的强 ETag 并原样用于 `If-Range`。具体条件见[用户配置](configuration.md)。

## 请求与回调

请求头保留原始字节，非法头名、控制字符和负低速参数在发送前拒绝。代理 host 字段只接受主机名或 IP，协议、端口和认证使用独立字段。流式 POST 的重定向、最终响应头和 cookie 变化与缓冲请求一致。

用户暂停方向跨重试保留。恢复同步触发回调时，再次暂停和取消继续有效。自定义日志回调异常返回 `CallbackFailed`，队列继续处理后续记录。

## 验证与交付范围

本次正式发布执行 release-shared 和 release-static 两树的构建、完整安装、四组件消费与生命周期检查，以及 shared 符号和首版参考检查。sanitizer、ASan、UBSan、LSan、TSan 均未运行。实际结果随发布资产提供，验收项目见[2.3.0 发布合同](../dev/release/2.3.0-release-contract.md)。
