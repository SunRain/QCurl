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

## 开发者诊断与公开错误文本

QCurl 库自产的开发者日志、公开错误描述、校验失败说明和 Diagnostics 摘要统一为固定英文，
不随应用 locale 或已安装的翻译器切换语言。例如 `QCurl::errorString(HttpNotFound)` 返回
`HTTP 404: Not Found`，取消说明使用 `Operation cancelled`。Diagnostics 的格式化标题使用
`Details`、`Duration` 和 `Error`，现有字段键、状态和值类型不改名。

这是可观察的错误文本变化，不是新错误分类：`NetworkError`、HTTP 状态码、原生
`diagnosticCurlCode()`、成功时错误文本为空等规则保持不变；显式调用
`QCurl::errorString(NoError)` 仍返回描述 `No error`。程序应根据已有错误码和结构化状态判断，
不要匹配旧中文或新英文句子；诊断措辞不新增可机器解析或永久稳定的承诺。

libcurl、Qt、系统或外部程序的原始诊断，以及调用方显式传入的日志、摘要和错误说明不翻译，
仍执行原有脱敏、限长及安全处理。动态路径、URL 和这些来源文本可以包含中文，库添加的
包裹说明使用英文。HTTP 正文、头部值、WebSocket 消息和调用方／对端关闭原因保持原字节。
与 WebSocket Close reason 共用的协议错误文字也保留现有字节，可能仍含中文，不能当作
独立诊断模板批量替换。

依赖旧中文错误措辞的断言应同步调整。直接把库错误显示为中文用户提示的应用，应在应用层
基于结构化错误分类进行本地化；不为此添加库级语言开关、翻译依赖或旧中文兼容路径。
仅更换诊断文本不引入公共符号或布局变化，也不代表新候选已完成 ABI 或正式发布资格验证。

## 重定向默认值与下载 Job 交付

`QCNetworkRequest` 与 `QCNetworkRedirectConfig` 的重定向默认值改为关闭。依赖自动访问目标的请求、
包括诊断探测，必须显式设置 `request.setFollowLocation(true)`；无参 `setFollowLocation()` 不再提供。
普通 Reply 继续将 3xx 作为真实响应公开，不映射成 HTTP 或 libcurl 错误。

`QCNetworkResumableDownloadJob` 和 `QCNetworkDownloadToDeviceJob` 对未跟随的 301/302/303/307/308
在任何目标写入、截断、覆盖或空提交前失败，使用 `NetworkError::RedirectNotFollowed`；它是 Job
交付错误，`isHttpError()` 和 `isCurlError()` 均为 false。Reply 仍保留真实状态、头、未消费正文和
原生诊断；若传输本身失败，传输错误优先。显式跟随且最终传输成功时，Job 照常交付最终响应。

## 有序重复请求头与可观测结果

请求头改为唯一的有序字段对列表，不再按名称排序。将只遍历名称的 `rawHeaderList()`
调用改为遍历 `rawHeaders()` 的 `(name, value)`，不要按名称再次回查末值：

```cpp
request.appendRawHeader("X-Z", "a").appendRawHeader("X-A", "b").appendRawHeader("x-z", "c");
// 替换所有 X-Z，保留首次出现的位置，结果为 x-Z:d、X-A:b。
request.setRawHeader("x-Z", "d");
for (const auto &[name, value] : request.rawHeaders()) {
    consumeHeader(name, value);
}
```

`appendRawHeader()` 保序追加；`setRawHeader()` 忽略名称大小写替换全部匹配项并采用新拼写，
无匹配才追加；`rawHeader()` 取末项。相等判断现在包含字段次序和重复次数，名称仍忽略大小写。
非法字段逐项拒绝，重复 Host 或不一致 Content-Length 视为配置冲突；空值仍是 libcurl
自动字段抑制，不是通用的删头操作。缓存不能表示多值的 Vary 维度会拒绝命中和入库，
重复幂等键不能开启非幂等请求重试，没有旧存储或旧遍历兼容层。

Blocking 的 HTTP 错误、截断和取消结果保留本次已收到且允许保留的正文、普通响应头和接收量，
设备输出不再复制为内存正文；错误身份不因此改变。Core 与 Blocking 的 `bytesReceived()`
统一表示网络正文传输字节，gzip 解压后的正文长度应另按交付统计。
普通头查询不包含 Trailer；Core 原始 header 回调字节仍保留 Trailer 和各响应段。

Blocking 未知长度顺序设备 POST 允许单次流式发送，HTTP/1.1 由 libcurl 使用 chunked framing；
实际请求 rewind 且设备无法 seek 时才返回 `ReplayNotSupported`。其它方法未随之放宽，
`read() == 0 && !atEnd()` 仍是同步输入不可用错误。Blocking 每次调用使用独立 easy，
不提供跨调用连接复用，这仍是与共享 multi 的明确差异。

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

## 3. Range 使用 `qint64`

`setRange(qint64 start, qint64 end)`、`rangeStart()`、`rangeEnd()` 以及存储的偏移统一为 64 位，支持超过 2 GiB 的字节范围。区间仍包含终点；只有 `start >= 0 && end >= start` 才生成 Range 策略，默认 `-1` 表示未设置。

```cpp
const qint64 start = 3LL * 1024 * 1024 * 1024;
const qint64 end = start + 1023;
request.setRange(start, end);
```

应用的偏移字段、序列化边界、包装函数和成员函数指针也须改成 `qint64`，避免值在进入 API 前已经被 `int` 截断。此改动不引入 suffix-range 或开放终点等新语法。

## 4. 两个网络路径 setter 返回结构化结果

`setHappyEyeballsTimeout()` 与 `setLocalPortRange()` 不再返回可链式调用的 request 引用，而是 `[[nodiscard]] QCNetworkConfigUpdateResult`。

| API | 接受条件 | 拒绝与清除 |
| --- | --- | --- |
| `setHappyEyeballsTimeout(std::chrono::milliseconds)` | 非负值；`0ms` 表示立即尝试，不表示清除 | 负值返回 `InvalidArgument`，原值保留；`clearHappyEyeballsTimeout()` 恢复未设置状态 |
| `setLocalPortRange(int port, int range = 0)` | `port` 为 1–65535，`range` 为 0–65535；0 范围仅使用指定端口 | 任一参数越界返回 `InvalidArgument`，两项原值均保留；`clearLocalPortRange()` 同时清除端口和范围 |

合法更新返回 `Applied`。调用方必须检查结果，不再用非法输入隐式清空配置；重复 clear 幂等，不改变其他配置。这是配置值的校验结果，不保证系统端口可用或连接成功，原生可表示范围仍在执行时校验。

这两个 API 仍属于 `QCURL_ENABLE_ADVANCED_REQUEST_NETWORK_PATH_API` 控制的高级网络路径面；**2.4 不将该宏导出给普通安装 consumer，也不把整组能力提升为默认 Core 公共入口**。以下片段仅适用于已按相同配置显式启用该接口的内部消费者：

```cpp
const auto result = request.setHappyEyeballsTimeout(std::chrono::milliseconds(200));
if (result != QCurl::QCNetworkConfigUpdateResult::Applied) {
    return;
}
request.clearHappyEyeballsTimeout();
request.clearLocalPortRange();
```

## 5. 常量由 owning 对象改为 view

`QCNetworkHttpHeaders.h` 的 21 个 `httpheaders::k*` 常量为 `inline constexpr QByteArrayView`；`QCNetworkContentEncoding.h` 的 5 个 `contentencoding::k*` 常量为 `inline constexpr QLatin1StringView`。名称和字节内容不变，但类型改变，不再做动态静态初始化。

接受 owning 值的 API 显式构造对应类型：

```cpp
#include <QCNetworkContentEncoding.h>
#include <QCNetworkHttpHeaders.h>

request.setRawHeader(QCurl::httpheaders::kContentType.toByteArray(),
                     QByteArrayLiteral("application/json"));
request.setAcceptedEncodings({QString(QCurl::contentencoding::kGzip),
                              QString(QCurl::contentencoding::kBrotli)});
```

依赖 `const QByteArray &` / `const QString &` 的函数、字符串拼接、容器元素、模板参数、`auto` 推导和函数指针须检查类型。不要把 view 当成可修改缓冲或传递给要求 owning 对象的异步接口。这些常量借用静态字符串，生命周期贯穿程序；**应用自行创建的 view 不因此获得同样寿命**。

<a id="shared-values"></a>
## 6. 隐式共享、`noexcept`、move 与 swap

2.4 为公共非模板隐式共享值类型提供库内定义的 `noexcept` move 构造/赋值和成员 `swap(T &) noexcept`，含此前缺少移动语义的 `QCNetworkRequest`；公共头只保留这些操作的声明。移动和交换转移共享状态，不执行 COW detach、不分配新 Data；移动赋值仍可能释放目标旧状态，既有释放顺序和自移动行为不变。

`Q_DECLARE_SHARED_NS_EXT`、元类型声明和 Qt 可重定位属性保留，ADL swap 在头内转发到库内成员 swap，纯比较薄转发也可保留。依赖下游 `T` 的开放模板继续保留最小必要定义。Qt 容器可据声明识别 relocatable 值类型，按字节重定位时可能绕过 move；调用方不需要自行添加重复的类型 traits。

从此前使用头内 move／成员 swap 的版本升级时，必须完整重编译、重新链接消费者，不能只替换共享库来更新旧调用方内联的实现。Blocking Extras 的实现仍在 Core，TestSupport 仍为静态组件；静态消费者也须重新链接。

可能触发 detach 的公开 setter 不再带 `noexcept`，包括 Cookie、Blocking options/result、缓存值、DiagResult、WebSocket options/pool config/stats 的相关 setter。旧文档中“这些 setter 的分配失败必然经 `noexcept` 终止”的说明不再是合同。下游不得继续把这些写操作当成无分配路径，也不能把去掉 `noexcept` 理解为新增了内存耗尽恢复机制。自有包装函数或成员函数指针若写死 `noexcept`，应同步调整。

`QCWebSocketCommandResult` 同样改为独立 Data／`QSharedDataPointer` 布局，必须重建全部消费者，
不能将旧直接字段布局的二进制与新库混用。正常构造立即分配 Data，copy 共享结果，move／swap
不分离数据；它仍只表达同步命令接纳，不代表网络交付。`accepted(qint64) noexcept` 保留原签名，
创建独立结果时可能分配，异常逸出该工厂将终止；这既不承诺无分配，也不承诺内存耗尽可恢复，
与可能 detach 的 setter 是不同合同。

移后对象的最小保证为可析构、可重新赋值；**不承诺所有值类型的移后 getter 都可使用**。以下四个缓存值额外支持移后访问：

- `QCNetworkCacheMetadata`
- `QCNetworkCacheRequestKey`
- `QCNetworkCacheLookupResult`
- `QCNetworkCacheClearResult`

这四类移后 getter 返回默认值，setter 按需重建默认 Data 后写入；并非保留移前内容。共享数据仍是不完整私有类型。相关操作全部外置后，不再一概要求 QSharedDataPointer 析构特化；只有其他 inline 路径仍存在完整类型依赖时，才保留成对的公开析构特化声明和库内定义。安装 consumer 继续只使用公共头，不得包含私有 Data 头或链接 `Qt6::CorePrivate`。

## 7. 默认实参和比较运算符

导出接口中的 `QUrl()`、`QString()`、`QByteArray()`、`HeaderList{}`、`QCBlockingRequestOptions{}` 等非平凡默认实参改为 out-of-line 重载，在库内构造默认值。普通省略参数调用仍保留其用途，但导出符号及重载集合改变，必须重建消费者。

影响面包括 Blocking client/result、异步 Cookie 结果与 manager、Multipart、Logger、WebSocket、Pool 及相关结果类型。若以前通过 `auto fn = &Type::method` 取得函数地址，新增重载后需明确完整成员函数指针类型；不要重新在应用的公共包装层复制 QCurl 的复杂默认对象表达式。

`QCNetworkRequest`、`QCNetworkSchedulerPolicy` 及其 `LaneConfig` 使用 hidden-friend equality，委托库内比较逻辑。使用 `lhs == rhs` / `lhs != rhs`，不要显式调用旧成员运算符。Request 比较中的 header 名现在忽略大小写，值仍区分大小写；比较范围仍只是请求身份子集，不是 SSL、proxy、timeout、retry 等所有执行配置的全量比较。

### 运行时基类与析构边界

`QCNetworkLogger` 明确禁止拷贝和移动；自定义 logger 不应按值复制或隐式依赖可拷贝基类，共享日志目标继续使用 `QCNetworkLoggerHandle`。Logger、Cache 和相关 middleware 的构造/析构定义移到库内，QObject 派生类析构使用明确的 override 边界；这不改变 handle 或 QObject parent 已有的所有权含义，但属于需要重新链接的 ABI 调整。

`QCNetworkReply` 的 protected `event(QEvent *)` 在库内转发，独立 PIMPL 不依赖 `Qt6::CorePrivate`。消费者不需要包含私有实现头，也不应通过 QObject 私有数据布局访问 reply 状态。

### 默认日志器的无异常通知回调

`setCustomCallback(std::function<void(const NetworkLogEntry &)>)` 保留通知签名；callback 必须不抛异常，
该类型本身不强制此约束，库不再捕获或恢复其异常。删除 `QCNetworkLogResult::Status::CallbackFailed`，
调用方应移除相关分支，不用抛异常表达可恢复输出失败。console／文件仍通过既有结果报告失败，
同条记录文件失败也会执行通知，串行和同步重入排队语义保持不变。当前配置说明见
[日志器与诊断配置](configuration.md#日志器与诊断配置)，2.3 迁移说明保留旧合同的历史原义。

## 8. TestSupport 捕获 timeout 统一为 set + clear

`QCNetworkCapturedRequest` 定义在 `<QCNetworkMockHandler.h>` 中，三个 getter 均返回 `std::optional<qint64>`；写入统一使用毫秒整数：

| 字段 | 设置 | 清除 |
| --- | --- | --- |
| connect | `setConnectTimeoutMs(qint64)` | `clearConnectTimeoutMs()` |
| receive-idle | `setReceiveIdleTimeoutMs(qint64)` | `clearReceiveIdleTimeoutMs()` |
| total | `setTotalTimeoutMs(qint64)` | `clearTotalTimeoutMs()` |

原 `setReceiveIdleTimeoutMs(std::optional<qint64>)` 用法应显式区分空值：

```cpp
if (timeoutMs.has_value()) {
    captured.setReceiveIdleTimeoutMs(*timeoutMs);
} else {
    captured.clearReceiveIdleTimeoutMs();
}
```

其中 `timeoutMs` 是已有的 `std::optional<qint64>`。`set*(0)` 表示捕获了显式零，不等同于 clear 后的 `std::nullopt`。这些是测试快照字段，不负责启动计时、修改已发出请求或替代 `QCNetworkTimeoutConfig` 的发送前校验。

## 9. Retry-After、Cookie 与响应边界

### 双查询与可选原生诊断

旧 `retryAfterDelay()` 移除，改用 `finalResponseRetryAfter()`，类型仍为可选毫秒。
新增 `libcurlRetryAfterSeconds()`，返回可选秒，只观察已结束 native attempt 的实际值。
二者不互相补值；自动重试固定使用最终普通段 D3，同段末字段决定且到达时固定。
完整段后正文失败/取消保留建议；仅缺末空行的原生成功响应可在完成点确认。
已跟随后无新目标段时不沿用中间建议。详细示例、21,600 秒 D3 上限及预算优先级只在
[配置正文](configuration.md#retry-after-dual-api)维护。

Core / Blocking 的 `diagnosticCurlCode()` 从 `int` 改为 `std::optional<int>`，
`QCBlockingNetworkResult::setDiagnosticCurlCode(int)` 公开入口移除，无别名或兼容壳。
人工结果、纯缓存/mock、执行前拒绝、无完成结果的直接取消为空，真实 `CURLE_OK` 为有值零。
同步更新整数转换、日志和 JSON：先判高层 `error()`，再判 optional；缺值输出 `null` 而非零。
304 或网络失败后的缓存回放保留实际 native 快照，不把缓存成功改写为原生成功。
复制、移动、交换 Blocking 结果保留内部真实快照，不再由 consumer 人工填值。
所有消费端必须重编，不可混用返回类型变更前的旧二进制和新 DSO。

### 资源与默认代理路径

下载 Job 拒读或目标未确认阶段使用原 Reply 的 1 MiB 未读硬限，不再触发无消费者的
软背压等待环；上限按实际回调（含解压后）字节，整块拒绝，不是总内存上限。
未跟随重定向完整未超限时才报 `RedirectNotFollowed`；底层错误和本地超限保持各自身份。
Core 原始 header 流预算改为每 native attempt 8 MiB，换段只保留当前字段索引，
不再因链累计约 1 MiB 误伤预算内的五跳响应；不承诺无限输入 parity。

未设置代理配置时改为沿用 libcurl 的环境代理和绕过规则，不等于 Qt/KDE/PAC。
需要保留强制直连意图时显式设置 None：

```cpp
QCurl::QCNetworkProxyConfig direct;
direct.setType(QCurl::QCNetworkProxyConfig::ProxyType::None);
request.setProxyConfig(direct);
```

显式有效代理强制使用指定端点，即使 `NO_PROXY` 命中也不绕过；无效显式配置零联网拒绝。
测试和应用不得通过临时关闭主机全局代理来掩盖三态差异。

### Secure cookie 的 URL 过滤

`exportCookies(filterUrl)` 及相同筛选路径的异步导出在域/路径条件之外检查协议：

| filterUrl | Secure cookie 是否可匹配 |
| --- | --- |
| `https://...`、`wss://...` | 可以，仍须满足域/路径条件 |
| `http://...`、`ws://...` 或其他非空协议 | 不可以 |
| 未指定协议 | 保持域/路径过滤，不凭空推断安全协议 |
| 空 URL | 保持导出当前 store 可见全部 cookie 的用途 |

无 URL 或无协议导出适合存储/检查，不等于允许把结果发送到任意目标。Blocking `QCCookieSnapshot` 仍要求调用方筛选域、路径、有效期、host-only 来源与 Secure 条件；本修复不替应用完成逐跳重定向授权。需要向 HTTP 目标发送的代码不能继续使用曾混入 Secure 条目的旧快照。

### 其余可见修复

- 每次 native attempt 的原始 header callback 流上限为 8 MiB，含中间段及 Trailer；超限前拒绝整个回调块，保留原始前缀。没有更优先的错误时返回 `BodyTooLarge`，不以该字节预算承诺总内存或任意输入下的停止点一致。
- 借用上传设备销毁后不再被视为可重放的空 body。调用方仍须让设备存活到请求结束；Blocking 读取失败使用 `InputDeviceError`，重放失败使用 `ReplayNotSupported`，不依赖英文错误文本分类。
- 重试清理背压/上传暂停状态时发布对应解除通知，并尊重同步槽的取消或销毁；mock 在 Running 通知期间已终态则不再启动后续等待。
- 缓存身份尊重空 raw header 的覆盖意图；重复设置同名缓存元数据头会替换去重。空磁盘缓存目录被拒绝，不退到扫描工作目录。没有新的磁盘格式迁移或旧格式兼容层。
- WebSocket 的 `url` 为 `CONSTANT`，`state`、`url`、`isValid` 统一 `FINAL`；`setOptions()` 在错误线程拒绝，成功清空错误输出。Closing 时同批次 Ping 不再阻塞随后 Close 的处理。
- 诊断取消/退出负责使未完成 Future 收尾；TLS 结果报告协商后的协议而非请求偏好。对象仍须在所属线程使用和销毁，防御性检查不等于普遍跨线程安全。

<a id="cancel-token-destruction"></a>
## 10. CancelToken 析构：同步停止，延迟完成通知

2.4 采用 D-005 方案 B，替代原先“析构取消后永久静默”的行为。以下为当前行为合同；开发回归与正式发布资格仍分别验收。

- **线程与所有权不变**：token、关联 Reply 及取消/销毁操作均在对象所属线程（owner thread）。`attach()` / `attachMultiple()` 仍只借用 Reply，不接管所有权、不改 parent，也不因延迟通知持有 Reply 强引用或延长 Reply、manager、Job 的寿命。
- **显式取消**：在 Reply 所属线程首次取消尚未结束的请求时，Reply 立即进入 `Cancelled`，`error()` 返回 `OperationCancelled`。创建完成后调用 `reply->cancel()` 通常同步发射终态信号。这里的“同步”只指信号发射，不保证通过 Qt 排队连接的槽在调用返回前执行。
- **创建期间取消**：在 `onReplyCreated()` 等创建钩子中取消时，状态同样立即生效，但要等最外层创建流程退出后才排队通知。只有 Reply 仍存活且所属线程继续处理事件，才能发出这些信号。即使钩子内运行嵌套事件循环，也不会提前发出终态信号。调用方可以在取得 Reply 后立即连接 `finished()`，不要在钩子内等待它。
- **令牌取消与析构**：显式 `token->cancel()` 逐个调用关联 Reply 的 `cancel()`；收到令牌的 `cancelled()` 不代表所有 Reply 都已发出 `finished()`。token 析构则同步撤销定时器与关联、停止未终态请求，原生传输仍在安全点解绑。token 派生析构内不发 Reply 业务信号，本次取消的存活 Reply 延迟通知。析构不发 token 自身的 `cancelled` / `requestCompleted`，销毁后也不补发。
- **通知顺序**：需要的流控退出通知先发出，随后依次发出 `stateChanged(Cancelled) → cancelled() → finished()`，不发 `errorOccurred(NetworkError)`。每个信号发出后都会检查 Reply 是否存活；任一槽同步删除 Reply 或其 parent，后续通知即停止。
- **不重复完成**：Reply 进入终态后，再次取消或销毁关联令牌都不会改变原终态，也不会提前或重复发出通知。延迟分发不会再次释放调度槽或重复计账。
- **销毁或停循环时的边界**：Reply 或其 parent 在通知前销毁，撤销待发通知。事件循环停止时不保证通知必达，仍由原 owner 负责销毁清理，不增加保活、公共模式开关、兼容路径或备用完成通道。

### 调用方需要调整的完成与清理逻辑

存活 Reply 的 `finished` 恢复既有响应 middleware、`QCNetworkDownloadToDeviceJob`、`QCNetworkResumableDownloadJob` 及 `finished → deleteLater()` 消费链；不在 token 析构内直接调用 middleware 或 Job 建立第二条完成管线。**Reply 已为 `Cancelled` 不等于 Job 已完成**：依赖 Job 结果、设备收尾或续传输出恢复的业务，应等待 Job 自身的 `finished`。通用设备下载不因此获得回滚能力，续传仍按既有文件恢复规则处理。middleware 注销、对象销毁和事件循环停止等边界仍有效，响应回调不是任意销毁路径上必达的资源析构钩子。详见[中间件生命周期](configuration.md#middleware-lifecycle)和[下载 Job 生命周期](configuration.md#download-job-lifecycle)。

原先假设令牌析构后不再收到 Reply 回调的代码，需要调整观察者的生命周期。若要在销毁对象前处理取消结果，应先连接完成信号，等 Reply 创建完成后在所属线程显式取消，并在对应 Reply 或 Job 完成后再销毁对象。不要在析构中等待信号，也不要等待已销毁令牌的 `requestCompleted`。

**延迟通知不承诺任意父对象的析构栈已经退出。** owner 若在析构中主动推进 nested event loop，必须先断开相关业务连接或使业务观察失效；不能把排队投递当作整个对象图已安全析构的屏障。事件循环停止或观察对象提前销毁时，不能只依赖 `finished` 完成资源释放。

## 11. 验收与发布边界

本轮开发整改要求构建、相关严格行为回归、public-api 快慢路径、一致性门禁及独立 installed consumer；实际结果由主验收提供。本迁移文档不把目标变化写成测试通过或已发布。

正式 snapshot 与 round-trip **不属于本轮开发交付门槛**，但仍是未来 2.4.0 首版发布要求：必须从冻结的 Release producer 建立真实参考。成功时只表示 `REFERENCE_VALIDATED`、`patchCompatibility=false`，不是对 2.3 的 ABI 兼容证明。发布步骤见[发布操作](../dev/release/release-procedure.md)。
