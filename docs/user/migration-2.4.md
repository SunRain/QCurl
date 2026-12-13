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

## 11. 验收与发布边界

本轮开发整改要求构建、相关严格行为回归、public-api 快慢路径、一致性门禁及独立 installed consumer；实际结果由主验收提供。本迁移文档不把目标变化写成测试通过或已发布。

正式 snapshot 与 round-trip **不属于本轮开发交付门槛**，但仍是未来 2.4.0 首版发布要求：必须从冻结的 Release producer 建立真实参考。成功时只表示 `REFERENCE_VALIDATED`、`patchCompatibility=false`，不是对 2.3 的 ABI 兼容证明。发布步骤见[发布操作](../dev/release/release-procedure.md)。
