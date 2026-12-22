# 快速开始

从源码安装 QCurl，在独立 CMake 工程中只消费 Core。以下命令在仓库根目录执行；构建目录名可自行指定，安装前缀必须使用绝对路径。

Arch Linux 用户也可从当前工作区生成由 pacman 管理的完整开发包，见 [Arch Linux 本地开发包](archlinux-packaging.md)。安装包后直接从第 2 节开始消费，无需再次源码安装。

当前开发候选为 2.4.0，不表示已发布。2.4 是新的兼容线，从 2.3 升级须按[迁移说明](migration-2.4.md)调整并重建。支持环境与同线 patch 承诺见[版本政策](../dev/release/versioning-and-compatibility.md)。

## 1. 准备与安装

需要 CMake 3.16+、C++17 编译器、Qt **6.10.3+**（源码构建需要 Core、Network）、libcurl **8.14.1+** 与 zlib 开发包。Core consumer 不需要 QtNetwork；WebSocket 需 libcurl 启用对应协议，HTTP/3 能力边界见[配置](configuration.md#http-version)。构建头与运行库均须满足下限；仅更新开发包、仍加载旧 libcurl 的部署会在请求发送前被拒绝。

尚未检出源码时：

```bash
git clone https://github.com/SunRain/QCurl.git
cd QCurl
```

```bash
QCURL_STAGE="$PWD/stage"
cmake -S . -B build-core -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF -DBUILD_BENCHMARKS=OFF \
  -DCMAKE_INSTALL_PREFIX="$QCURL_STAGE" -DCMAKE_INSTALL_LIBDIR=lib
cmake --build build-core --parallel
cmake --install build-core
```

在 configure 阶段设置 `CMAKE_INSTALL_PREFIX`，让安装命令使用一致的 staging 目录。当前 qcurl.pc 通过 pcfiledir 推导前缀，可随安装树整体重定位；固定 `CMAKE_INSTALL_LIBDIR=lib` 便于下面的命令跨发行版复用。Qt SDK 不在系统路径时，在 configure 和 consumer configure 中为 `CMAKE_PREFIX_PATH` 提供所需前缀。

无过滤 `cmake --install` 安装 Core、内嵌 Blocking 实现、Other Extras、Test Support：四个逻辑消费面、三个物理库。默认 consumer 仍只加载 `QCurl::QCurl`。需要系统安装时另选系统前缀，不默认使用 sudo。

## 2. 独立 Core consumer

建立 `consumer/CMakeLists.txt` 和 `consumer/main.cpp`。下面给出完整安装后 consumer，包括首页预览所省略的应用、事件循环、生命周期和结果处理上下文；不依赖源码树 include 或测试 fixture：

```cmake
cmake_minimum_required(VERSION 3.16)
project(qcurl_consumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_package(QCurl 2.4.0 CONFIG REQUIRED)
add_executable(qcurl_consumer main.cpp)
target_link_libraries(qcurl_consumer PRIVATE QCurl::QCurl)
```

```cpp
#include <QCNetworkAccessManager.h>
#include <QCNetworkReply.h>
#include <QCNetworkRequest.h>

#include <QCoreApplication>
#include <QDebug>
#include <QTimer>
#include <QUrl>

#include <chrono>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (app.arguments().size() != 2) {
        qCritical() << "usage: qcurl_consumer <http-or-https-url>";
        return 2;
    }

    QCurl::QCNetworkAccessManager manager;
    QCurl::QCNetworkRequest request(QUrl{app.arguments().at(1)});
    request.setTimeout(std::chrono::seconds(10));
    auto *reply = manager.get(request);
    QObject::connect(reply, &QCurl::QCNetworkReply::finished, &app, [&app, reply]() {
        const auto body = reply->readAll();
        const bool ok = reply->error() == QCurl::NetworkError::NoError
                        && reply->httpStatusCode() >= 200 && reply->httpStatusCode() < 300
                        && body.has_value();
        qInfo() << "HTTP" << reply->httpStatusCode();
        if (ok) {
            qInfo().noquote() << QString::fromUtf8(*body);
        } else {
            qCritical() << reply->errorString();
        }
        reply->deleteLater();
        app.exit(ok ? 0 : 1);
    });
    QTimer::singleShot(std::chrono::seconds(15), &app, [&app]() { app.exit(2); });
    return app.exec();
}
```

```bash
cmake -S consumer -B consumer-build -DCMAKE_PREFIX_PATH="$QCURL_STAGE"
cmake --build consumer-build
./consumer-build/qcurl_consumer https://example.com
```

manager 与 reply 在 `QCoreApplication` 所在线程使用，事件循环驱动请求。reply 由 manager 持有；在其返回后连接完成信号，读取最终结果后使用 `deleteLater()`。示例接受一个 HTTP/HTTPS URL，2xx 且能读取正文才返回 0；传输/HTTP 失败返回 1，参数错误或 15 秒整体期限返回 2。请求本身另设 10 秒超时。

`diagnosticCurlCode()` 返回可选整数：无真实完成结果时为空，真实 `CURLE_OK` 才有值 0。它不能代替 `error()` 与 HTTP 状态判断；例如 HTTP 404 也可能有 curl code 0。双 Retry-After 查询及无值日志示例见[配置正文](configuration.md#retry-after-dual-api)。完整生命周期和线程约束见[公开头注释](../../src/QCNetworkReply.h)，本教程不复制 API 参考。

### 使用 CancelToken 时的完成与销毁

2.4 已批准的[析构取消合同](migration-2.4.md#cancel-token-destruction)区分“同步停止”和“完成通知”：token 在 owner thread 析构时立即停止关联的未终态 Reply，但不在 token 派生析构内发 Reply 业务信号。本次提交为 `Cancelled` 的存活 Reply 在事件循环继续时统一延迟发出 `stateChanged(Cancelled) → cancelled → finished`，flow 通知保持既有终态顺序；每个信号槽同步删除 Reply 后即停止后续通知。显式 `cancel()` 的通知仍同步，重复取消不重复终态或 Scheduler 计账。

token 只借用 Reply，不改变其 parent，也不持有强引用或替你删除 Reply。Reply/parent 在通知前销毁则撤销通知；token 析构不发自身的 `cancelled` / `requestCompleted`。原有 `finished → deleteLater()` 清理可在 Reply 存活且事件循环继续时执行，但不能代替停循环后的 owner 清理。接入下载 Job 时应等待 Job 自身的 `finished` 再处理结果与资源，见[Job 生命周期](configuration.md#download-job-lifecycle)。

延迟不等于任意父对象析构栈已退出。owner 若在析构中主动推进 nested event loop，必须先断开相关业务连接或使观察失效；事件循环停止不保证通知必达。Reply 已取消不等于 Job 已完成，应等待对应 Job 的完成信号。

<a id="local-fixture"></a>
## 3. 用本地 fixture 核对响应

需要 Python 3。先在仓库根目录准备静态响应（不要覆盖自己的同名文件）：

```bash
mkdir -p build-core/doc-fixture
printf 'qcurl-docs-ok\n' > build-core/doc-fixture/response.txt
python3 -m http.server 18080 --bind 127.0.0.1 --directory build-core/doc-fixture
```

保持该终端运行，在另一个终端的仓库根目录执行：

```bash
./consumer-build/qcurl_consumer http://127.0.0.1:18080/response.txt
```

应输出 `HTTP 200` 和正文 `qcurl-docs-ok`，退出码为 0；访问 `/missing` 应输出 `HTTP 404` 并返回 1。端口被占用时同时改服务端和 URL 的端口。验证后在服务端终端按 Ctrl-C 停止，仅停止自己的 fixture。此验证不证明公网、TLS 或 HTTP/3 可用。

## 4. 显式启用扩展组件

在 consumer 的 CMakeLists 中选择实际使用的组件：

```cmake
find_package(QCurl 2.4.0 CONFIG REQUIRED COMPONENTS BlockingExtras)
target_link_libraries(your_app PRIVATE QCurl::BlockingExtras)
```

`OtherExtras` / `QCurl::OtherExtras`、`TestSupport` / `QCurl::TestSupport` 同理；多个组件可在同一次 `find_package` 中列出。Diagnostics、WebSocket 为 Preview，Middleware Extras 为 Stable；所有已发布 Public 接口均受同线 patch 保护。显式 opt-in 不改变兼容承诺。

若只需分组件部署，先安装 Core 的 `Runtime` 与 `Development`，再安装所需扩展：

| 消费面 | 额外 install component | 物理形态 |
| --- | --- | --- |
| Blocking Extras | `BlockingExtrasDevelopment` | INTERFACE target，实现在 Core 库内 |
| Other Extras | `OtherExtrasRuntime`、`OtherExtrasDevelopment` | 独立 shared/static 库 |
| Test Support | `TestSupportDevelopment` | 开发静态库 |

例如 `cmake --install build-core --component BlockingExtrasDevelopment`；组件过滤不会自动补装它所依赖的 Core。完整安装、默认 Core 负向 consumer 和导出约束见[公共头边界](../dev/architecture/public-header-boundary.md)。

## 5. Static library 与初始化

Static 必须使用独立目录并关闭测试：

```bash
cmake -S . -B build-core-static -DCMAKE_BUILD_TYPE=Release \
  -DQCURL_BUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF \
  -DBUILD_EXAMPLES=OFF -DBUILD_BENCHMARKS=OFF \
  -DCMAKE_INSTALL_PREFIX="$PWD/stage-static" -DCMAKE_INSTALL_LIBDIR=lib
cmake --build build-core-static --parallel
cmake --install build-core-static
```

为 static consumer 使用新的构建目录（例如 consumer-static-build），将 `CMAKE_PREFIX_PATH` 指向该独立前缀，避免复用已缓存 shared QCurl_DIR 的 consumer-build。OFF producer 不运行 CTest，安装包验证见[发布操作](../dev/release/release-procedure.md#五树验收与参考)。

共享库和静态库消费者均应包含 `<QCGlobal.h>`，在 `main()` 中显式调用 `QCurl::initialize()`。请在首次通过 queued connection、`QVariant` 或名称查找依赖公共元类型注册信息之前完成初始化。重复调用是安全的，不会创建网络对象或启动 scheduler。

## 6. pkg-config

使用第 1 节配置期指定的前缀。在仓库根目录编译同一 `consumer/main.cpp`：

```bash
export PKG_CONFIG_PATH="$QCURL_STAGE/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --exists 'qcurl >= 2.4.0' 'qcurl < 2.5.0'
c++ -std=c++17 -fPIC consumer/main.cpp $(pkg-config --cflags --libs qcurl) \
  -Wl,-rpath,"$QCURL_STAGE/lib" -o consumer-build/qcurl_consumer-pc
./consumer-build/qcurl_consumer-pc http://127.0.0.1:18080/response.txt
```

此处为 Linux GCC/Clang 命令；`-fPIC` 避免手工编译触发 Qt protected data symbol 的 copy relocation（CMake target 会携带适用的 Qt 编译选项）。rpath 用于本地 shared staging 运行；部署时按目标平台的动态加载规则处理。static 前缀改用 `pkg-config --cflags --libs --static qcurl` 以携带必要的传递链接依赖，且遵循上面的显式初始化约束。

若使用后续 patch 新增接口，CMake 和 pkg-config 的最低 patch 也应提高。Linux 2.4 线 shared SONAME 为 `.so.2.4`，从 2.3 升级前重建应用；完整包升级时保持 Core 与 Other Extras 同版。

继续阅读：[配置](configuration.md) · [调度](lane-scheduler.md) · [流控](flow-control.md) · [从 2.3 迁移](migration-2.4.md)。
