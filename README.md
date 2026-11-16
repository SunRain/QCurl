# QCurl

基于 Qt6 / C++17 和 libcurl 的网络库：异步 HTTP、请求配置、lane 调度、缓存、流式传输，以及显式 opt-in 的扩展组件。

## 当前版本与消费边界

`v2.2.0` 是本线首版 tag，只有 tag、本地构建与消费验证，没有正式发布资产；**2.2.1 是当前开发候选**。既有 `v2.1.0` / `v2.1.1` / `v2.0.0` tag 保留历史原义。从 2.1 起，同 `major.minor` 的后续 patch 保证全部已发布 Public 组件的源码、受支持 shared ABI、安装消费与公开行为向后兼容，包括 Preview。跨 minor 不保证兼容，须核对迁移并重建；这是自定义政策，不是 SemVer 的 minor 兼容规则。

Linux 2.2 线使用 `SOVERSION 2.2` / `SameMinorVersion`；二进制承诺限于正式支持的 Linux x86_64 GCC/libstdc++ C++17、Release shared、相同 ABI 与功能配置，具体见[版本与兼容政策](docs/dev/release/versioning-and-compatibility.md)。2.2.0 首版使用 snapshot 捕获并自测参考，2.2.1 改用 `current` 与已核对的 v2.2.0 参考比较；在 2.2.1 的 fresh full/final 与独立 verify 完成前不能宣称发布资格通过，首版参考自测也不代表一次实际 patch 升级已验证。

| 逻辑组件 | 消费方式与边界 |
| --- | --- |
| Core | `find_package(QCurl 2.2.0 CONFIG REQUIRED)` 默认只导入 `QCurl::QCurl`；异步 HTTP 与公共配置、调度、缓存和传输 API |
| Blocking Extras | 显式 `COMPONENTS BlockingExtras` / `QCurl::BlockingExtras`；同步值结果，实现随 Core 物理库交付 |
| Other Extras | 显式 `COMPONENTS OtherExtras` / `QCurl::OtherExtras`；Diagnostics、WebSocket 为 Preview，Middleware Extras 为 Stable，均非默认 Core |
| Test Support | 显式 `COMPONENTS TestSupport` / `QCurl::TestSupport`；仅供开发测试的静态库，不是生产 Runtime |

Preview 是成熟度，Internal 是可见性，不是额外组件；Preview 公共接口也受同线 patch 保护。精确安装面见[公共头边界](docs/dev/architecture/public-header-boundary.md)，发布承诺见[当前正式合同](docs/dev/release/2.2.1-release-contract.md)，从 2.1 升级见[迁移到 2.2](docs/user/migration-2.2.md)。

## 依赖

- CMake 3.16+、C++17 编译器（GCC 11+ / Clang 14+ / MSVC 2019+）。
- **Qt 6.10.3+**；源码构建需要 QtCore、QtNetwork，默认 Core consumer 只依赖 QtCore。Qt 6.10.0–6.10.2 不受支持。
- **libcurl 8.14.1+**、zlib 开发包；源码配置、编译和运行库均执行同一下限。WebSocket 需 libcurl 启用对应协议；HTTP/3 还取决于 QUIC backend 与服务端能力，见[HTTP 版本配置](docs/user/configuration.md#http-version)。

## 用法预览

下面仅展示 Core 异步请求的发起，**不是独立程序**。它使用 [Quickstart 的完整 consumer 上下文](docs/user/quickstart.md#2-独立-core-consumer)：`app` 已创建并检查 URL 参数，manager 与 reply 在同一事件循环线程使用，完成信号负责响应与错误处理、回收 reply 和退出应用。

```cpp
QCurl::QCNetworkAccessManager manager;
QCurl::QCNetworkRequest request(QUrl{app.arguments().at(1)});
request.setTimeout(std::chrono::seconds(10));
auto *reply = manager.get(request);
```

manager 必须存活到请求结束。安装步骤、完整 CMakeLists/main.cpp、构建运行命令及本地 HTTP 成功/失败核对统一见 [Quickstart](docs/user/quickstart.md)，不要把本片段直接作为完整 main() 使用。

## 文档与社区

- [文档目录](docs/README.md)：用户与开发者/维护者两条路径。
- [版本变化](CHANGELOG.md) · [示例集合](examples/README.md)。
- [贡献指南](CONTRIBUTING.md) · [支持与反馈](SUPPORT.md) · [安全披露](SECURITY.md) · [行为准则](CODE_OF_CONDUCT.md)。
- [MIT 许可证](LICENSE) · [第三方许可](THIRD_PARTY_NOTICES.md)。

QCurl 使用 [Qt](https://www.qt.io/) 与 [libcurl](https://curl.se/libcurl/)。
