# 迁移到 QCurl 2.4

2.4.0 开启新的兼容版本线。本文说明从 2.3 升级所需的源码、行为和打包调整；它是 2.4.0 候选的目标合同，不代表 tag、正式发布或全部验收已经完成。当前交付边界见[2.4.0 发布合同](../dev/release/2.4.0-release-contract.md)。更早版本先核对对应[历史迁移说明](../README.md)。

升级时使用同一候选的 Core、Other Extras 和 TestSupport，重新编译、链接所有应用和依赖 QCurl 的库，包括静态 TestSupport consumer。Linux 两个运行库的 SONAME 改为 `.so.2.4`；不能通过把旧 SONAME 软链接到新库来替代重建，也没有旧信号别名或 API 转发兼容层。

## 1. 包版本与依赖

```cmake
find_package(QCurl 2.4.0 CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE QCurl::QCurl)
```

Blocking Extras、Other Extras 和 TestSupport 仍须通过 `COMPONENTS` 显式选择。包匹配使用 `SameMinorVersion`：请求 2.3 的 consumer 不会接受 2.4，需同步顶层依赖和导出的 `find_dependency` 版本要求。

pkg-config consumer 同时限定上下界：

```bash
pkg-config --exists 'qcurl >= 2.4.0' 'qcurl < 2.5.0'
```

Other Extras 对 `qcurl-other-extras` 使用相同范围，包内仍精确依赖同版 Core。Qt 6.10.3、libcurl 8.14.1、CMake 3.16 和 C++17/GCC 11 下限不变；HTTP/3 与 WebSocket 仍取决于实际依赖能力。Core 不新增 `Qt6::CorePrivate` 依赖。

## 2. Reply 错误信号改为 `errorOccurred`

`QCNetworkReply::error(NetworkError)` 信号删除，改用 `errorOccurred(NetworkError)`。无参 `error() const` 错误码查询保留；不要把查询代码一并替换。

在已有 `reply` 和 owner-thread `receiver` 的上下文中：

```cpp
QObject::connect(reply, &QCurl::QCNetworkReply::errorOccurred,
                 receiver, [](QCurl::NetworkError errorCode) {
                     // 在接收者的生命周期内处理结构化错误。
                     qWarning() << "请求失败，错误码：" << static_cast<int>(errorCode);
                 });
```

旧 `qOverload<NetworkError>(&QCNetworkReply::error)` 和相应的成员函数指针类型改为直接取新信号地址；`QSignalSpy` 同样使用 `&QCNetworkReply::errorOccurred`。通过元对象名称查找信号的消费方也须更名。`finished()`、`error()`、`errorString()` 的用途不因更名改变。

## 7. 默认实参和比较运算符

导出接口中的 `QUrl()`、`QString()`、`QByteArray()`、`HeaderList{}`、`QCBlockingRequestOptions{}` 等非平凡默认实参改为 out-of-line 重载，在库内构造默认值。普通省略参数调用仍保留其用途，但导出符号及重载集合改变，必须重建消费者。

影响面包括 Blocking client/result、异步 Cookie 结果与 manager、Multipart、Logger、WebSocket、Pool 及相关结果类型。若以前通过 `auto fn = &Type::method` 取得函数地址，新增重载后需明确完整成员函数指针类型；不要重新在应用的公共包装层复制 QCurl 的复杂默认对象表达式。

### 运行时基类与析构边界

Logger、Cache 和相关 middleware 的构造/析构定义移到库内，QObject 派生类析构使用明确的 override 边界；这不改变 handle 或 QObject parent 已有的所有权含义，但属于需要重新链接的 ABI 调整。

`QCNetworkReply` 的 protected `event(QEvent *)` 在库内转发，独立 PIMPL 不依赖 `Qt6::CorePrivate`。消费者不需要包含私有实现头，也不应通过 QObject 私有数据布局访问 reply 状态。

## 11. 验收与发布边界

本轮开发整改要求构建、相关严格行为回归、public-api 快慢路径、一致性门禁及独立 installed consumer；实际结果由主验收提供。本迁移文档不把目标变化写成测试通过或已发布。

正式 snapshot 与 round-trip **不属于本轮开发交付门槛**，但仍是未来 2.4.0 首版发布要求：必须从冻结的 Release producer 建立真实参考。成功时只表示 `REFERENCE_VALIDATED`、`patchCompatibility=false`，不是对 2.3 的 ABI 兼容证明。发布步骤见[发布操作](../dev/release/release-procedure.md)。
