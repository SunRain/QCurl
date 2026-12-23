# 常见配置

本页说明请求与管理器的常用配置、失败边界和使用前提。先按[Quickstart](quickstart.md)准备 manager、事件循环及独立 consumer；示例片段中的 `manager` 均在其 owner thread 使用。更细的参数与生命周期以公开头注释为准。

## 1. 请求级配置（推荐从 `QCNetworkRequest` 开始）

`QCNetworkRequest` 是当前唯一的 public request 配置入口，覆盖常用请求参数配置（详见 `src/QCNetworkRequest.h`）：

- 请求头：仅保存一份有序字段对，`appendRawHeader(...)` 追加到尾部；`setRawHeader(...)`
  忽略名称大小写替换全部同名字段，保留首项位置并使用新名称拼写，不存在则追加。
  `rawHeader(...)` 取最后一个匹配值；`rawHeaders()` 按配置次序返回全部字段对，保留重复项。
  旧的名称列表接口 `rawHeaderList()` 已删除。空值仍表示抑制 libcurl 的自动字段，不是发送空字段。
- 超时：`setTimeout(...)` / `setTimeoutConfig(...)`
- 代理：`setProxyConfig(...)`
- TLS/SSL：`setSslConfig(...)`
- HTTP 版本：`setHttpVersion(...)`
- 重定向：默认不跟随；只有显式调用 `setFollowLocation(true)` 才会请求跳转目标。普通 Reply
  保留实际 3xx 和响应正文；两个高层下载 Job 在不跟随 301/302/303/307/308 时以
  `NetworkError::RedirectNotFollowed` 拒绝交付，不消费正文且不写设备、不创建或覆盖目标文件。
  完整传输的 Reply 仍为 `NoError`；传输失败时 Job 保留原有传输错误。
- 优先级：`setPriority(...)`
- 重试策略：`setRetryPolicy(...)`
- 认证：`setHttpAuth(...)`
- 上传：
  - raw body：`QCNetworkAccessManager::post(..., QIODevice *, sizeBytes)` / `put(..., QIODevice *, sizeBytes)`
  - 单文件 multipart：`QCNetworkMultipartBody::fromSingleFileDevice(device, ...)` + `post(..., QIODevice *, sizeBytes)`

上传入口的关键合同：

- raw-body `QIODevice *` 是借用对象，调用方持有所有权，并负责保持到 reply 结束。
- device overload 必须从 manager 所在线程调用，且 `device->thread()` 必须与 manager/reply 线程一致；异步请求还需要该线程存在 Qt event loop。
- raw-body 从调用时的当前 `pos()` 开始读；需要重定向、重试或认证协商重发 body 时，设备必须能 seek 回起点。
- Core raw-body `POST` 的未知长度支持仍仅限 HTTP/1.1 chunked；`PUT` 仍须明确长度或由可 seek 设备推导。
- Blocking `POST` 新增未知长度顺序设备的单次流式发送，HTTP/1.1 由 libcurl 使用 chunked，不预先缓存正文；其他方法不随之放宽。实际需要 rewind 且设备无法 seek 时返回 `ReplayNotSupported`，不改 Core 既有的不可重放错误合同。
- async raw-body 可以通过 `readyRead()` 从 source-not-ready 恢复；sync raw-body 遇到 `read() == 0 && !atEnd()` 会失败。
- Core `QCNetworkReply::bytesReceived()` 与 Blocking 结果的 `bytesReceived()` 计量网络正文传输字节，不是解压后的交付正文长度；因此 gzip 响应中两者可以不同。设备写入量/应用读取量应由调用方按各自实际交付记录。
- `QCNetworkMultipartBody::fromSingleFileDevice(device, ...)` 在构造阶段只校验 source device、长度和 seek 能力；返回空值表示构造失败并通过 `error` 给出原因。发送阶段仍要求 source device、wrapper device、manager/reply 在同一线程，并拒绝 unknown-size/sequential source。

代理默认行为：

- 未设置 `setProxyConfig(...)` 时，由 libcurl 使用环境代理及绕过规则（例如 `http_proxy`、`HTTPS_PROXY`、`NO_PROXY`）；不自行解析环境。显式 `QCNetworkProxyConfig::ProxyType::None` 通过空 `CURLOPT_PROXY` 强制直连。
- 显式有效代理需要非 None 类型、非空主机名和非零端口；无效显式代理在发送前以 `InvalidRequest` 拒绝，零联网，不回退环境或直连。
- 显式代理不受 `no_proxy` / `NO_PROXY` 绕过列表影响（包括 `*`）。带凭据的 HTTP/HTTPS 代理使用 libcurl 原生 `CURLAUTH_ANY` 挑战协商；无凭据不设置认证选项，SOCKS 保留其原生认证语义。

重复字段逐项校验，中间的非法值不会因末项合法而被隐藏。重复 `Host` 或不一致的
`Content-Length` 在发送前以 `InvalidRequest` 拒绝。多行 Cache-Control／Pragma 和认证字段
都参与缓存限制；缓存单值键无法表示的重复 Vary 维度既不命中也不入库。重复幂等键不授予自动重试资格。

### 共同配置的生效与失败

Core async 与 Blocking Extras 对准备后的请求快照采用同一策略。纯值拒绝的首错顺序为 URL/协议、有效代理、连接超时、总超时、接收空闲超时、其余生效共同数值；异步在返回 reply 后由原启动队列发布终态，middleware 产生的非法配置不能被 cache/mock 命中掩盖。

连接/总超时的零值与未设置相同，沿用 libcurl 默认，不代表无限等待。负值或超出本机原生 `long` 范围的毫秒值在发送前拒绝；限速按 `curl_off_t` 检查，不截断或饱和。关闭重定向时，不应用重定向协议、上限、POST 保留及自动 Referer 配置。

显式 raw `Authorization`、`Referer`、`Accept-Encoding`（包括空值）优先于对应认证、Referer、自动解压配置。空 `Accept-Encoding` 会抑制该请求头，且不启用自动解压。被覆盖或未生效的配置不会额外触发原生设置。生效且必需的共同选项无法应用时终止，包括重定向、Referer、解压、限速和敏感头授权；只有下文明确允许的 HTTP/3 降级仍可告警继续。

跨 origin 发送敏感认证须同时满足重定向开启、存在生效敏感内容和明确授权。raw Authorization 覆盖认证配置时，被覆盖配置的 `allowUnrestrictedAuth` 不授予权限；可由请求级 `allowUnrestrictedSensitiveHeadersOnRedirect` 显式授权。敏感集合含 Authorization、Proxy-Authorization、Cookie、Set-Cookie 及实际生效的 HTTP 认证，但这只决定原生 `UNRESTRICTED_AUTH`。libcurl 的默认保护覆盖目标 Authorization/显式 Cookie 等其定义的范围，**不承诺过滤任意自定义敏感头**；调用方应审慎选择允许重定向的头和目标。

### 接收空闲超时

Core 的 `QCNetworkTimeoutConfig::setReceiveIdleTimeout(...)` 为请求启用独立的接收等待时限。
默认、`std::nullopt` 和 `0ms` 均禁用；正值范围为 `1..2,147,483,647ms`，负值或超界值
在发送前以 `InvalidRequest` 拒绝，不截断或饱和。配置采用 middleware 修改后的实际快照，
cache/mock 命中也不能绕过校验。TestSupport capture 保留未设置、零和正值的配置意图。

```cpp
QCurl::QCNetworkTimeoutConfig timeout;
timeout.setConnectTimeout(std::chrono::seconds(10));
timeout.setReceiveIdleTimeout(std::chrono::seconds(10));
request.setTimeoutConfig(timeout);
```

该例允许连接和连接后首个响应字节各自使用完整 10 秒。只有实际响应头或正文到达才续期；
持续有数据的慢响应可以超过 10 秒，上传活动、空 progress 和消费已缓冲数据均不续期。
它不隐含总时限或低速阈值；显式 `totalTimeout` 与 `lowSpeedTime/lowSpeedLimit` 仍独立生效。
排队、重试退避及连接/TLS 阶段不消耗接收预算；重定向或重连重新建立阶段，新 attempt
不接受旧 timer/mock 回放。用户接收暂停和背压停止计时，恢复后给予完整时限；单独的
上传暂停或 source-not-ready 不冻结接收等待。直接缓存命中不启动网络接收等待。

接收空闲到期以 `NetworkError::ConnectionTimeout` 完成，`isReceiveIdleTimeout()` 在最终
错误确由此导致时为真。重试或缓存回退成功、取消、total/low-speed 和其他错误不继承来源。
该事实与 `diagnosticCurlCode()` 独立：后者只保留最终尝试的实际 libcurl 结果，没有适用
原生结果（包括 mock 或尚未完成的主动 detach）时为 `std::nullopt`，不能将高层超时换算为原生码 28。
两个查询均在首次终态通知前确定并保持不变，须在 reply 所属线程读取。

Blocking Extras 在完成共同纯值校验后，仅对生效正值返回 `UnsupportedCapability`，且不发送
请求。默认、空值和零保持既有同步行为；此能力不增加同步事件循环或新的 Blocking 执行器。

### 内存 body 与 Multipart

`QCNetworkBody` 生成 JSON/form-urlencoded body，并保存匹配的 Content-Type。传给
manager 的 post/put/patch 时，仅在请求未显式设置 Content-Type 的情况下自动补齐，
不会覆盖调用方设置。form-urlencoded 可保留同名参数：

```cpp
#include <QCNetworkBody.h>

auto body = QCurl::QCNetworkBody::fromFormUrlEncoded(
    QList<QPair<QString, QString>>{
        {QStringLiteral("tag"), QStringLiteral("one")},
        {QStringLiteral("tag"), QStringLiteral("two")},
    });
auto *formReply = manager.post(request, body);
```

Core 的 `QCMultipartFormData` 负责字段构建，再通过 `QCNetworkMultipartBody` 生成内存 body，
发送仍走 manager；下面片段使用纯文本字段，不依赖本机文件：

```cpp
#include <QCMultipartFormData.h>
#include <QCNetworkMultipartBody.h>
#include <QCNetworkHttpHeaders.h>

QCurl::QCMultipartFormData form;
form.addTextField("userId", "12345");
const auto body = QCurl::QCNetworkMultipartBody::fromFormData(form);
request.setRawHeader(QCurl::httpheaders::kContentType.toByteArray(), body.contentType());
auto *uploadReply = manager.post(request, body.data());
```

`QCMultipartFormData` 的不同值副本可并发编码，每次序列化构造独立结果。文件路径入口须完整读入才追加字段，读取失败保留原表单。自定义 boundary 接受 1–70 个合法 ASCII MIME 字符，`contentType()` 自动为需要引用的值加引号。

内存 builder 也可添加文件字段；大文件改用上述借用设备或单文件 streaming body，
不要把整个文件装入内存。reply 的连接、读取和释放沿用 Quickstart。

### 值语义与 `operator==`

- `QCNetworkRequest` 是值语义配置对象，但 `operator==` 当前只比较 URL、follow redirect、raw headers、Range、HTTP version 与 `lane`。
- raw header 按有序字段对比较，字段名忽略大小写、值区分大小写；顺序或重复次数不同也不相等。运算符通过 hidden friend 提供，调用方使用 `lhs == rhs` / `lhs != rhs`。
- `sslConfig()` / `proxyConfig()` / `timeoutConfig()` / `retryPolicy()` / `httpAuth()` / `diagnosticQueryPolicy()` 以及 `priority`、cache 等执行配置族 **不参与** `operator==`。
- 如果你需要判断“完整执行配置是否一致”，请分别读取这些 config family，而不要把 `operator==` 当作全量 diff。

### 隐式共享值、移动与分配边界

隐式共享值的写操作可能分配内存来复制共享数据，使其他副本保留原值；这也适用于只写布尔值或整数的 setter。2.4 中可能 detach 的公开写入不再带 `noexcept`，调用方不能将其视为无分配或可恢复内存耗尽的路径。移除 `noexcept` 不等于新增了内存耗尽恢复机制。

公共非模板隐式共享值类型在公共头中声明 `noexcept` 移动构造、移动赋值和成员 `swap()`，在库内定义这些操作。头文件保留 `Q_DECLARE_SHARED_NS_EXT` 声明和必要的转发。移动与交换只转移共享状态，不触发写时复制。

移后对象通常只保证可析构或重新赋值。`QCNetworkCacheMetadata`、`QCNetworkCacheRequestKey`、`QCNetworkCacheLookupResult`、`QCNetworkCacheClearResult` 额外支持移后读取和写入。getter 返回默认值，setter 按需重建共享数据并写入，不保留移前内容。

源码和函数指针迁移见[2.4 共享值与默认参数说明](migration-2.4.md#shared-values)。

### 调度

请求的 `setPriority()` / `setLane()` 与 manager 的 policy 配合使用；优先级不抢占运行中的请求。lane、reservation、通知及取消统一见[调度合同](lane-scheduler.md)。

## 2. 管理器级配置（统一策略与复用）

当你需要在全局层面统一策略（如日志、中间件、连接池/调度器等），建议通过 `QCNetworkAccessManager` 管理与注入（入口定义见 `src/QCNetworkAccessManager.h`）。

<a id="middleware-lifecycle"></a>
### 中间件的响应与生命周期

在 `onReplyCreated()` 中取消时，Reply 会立即进入 `Cancelled`。manager 不会因为接线时看到这个状态就提前调用 `onResponseReceived()`。最外层创建流程退出后，Reply 排队发出 `finished`，再由这个信号触发响应中间件。

注销立即使当前注册失效，已开始请求跳过尚未执行的阶段；同地址重注册只参与新请求。

2.4 的[CancelToken 析构合同](migration-2.4.md#cancel-token-destruction)采用同步停止、延迟通知：本次取消的 Reply、manager 和有效注册仍存活且事件循环继续时，由延迟的 `finished` 触发 `onResponseReceived` 收尾，不在 token 派生析构内直接调用 middleware，也不增加第二条完成管线。终态分发中若较早的信号槽同步删除 Reply，则不再发后续 `finished`；Reply/parent 提前销毁也撤销待发通知。

因此响应回调不是任意销毁路径上必达的资源析构钩子。业务资源仍须有独立的 owner/RAII 清理；owner 析构主动推进 nested event loop 前须先断开或失效化相关业务观察，事件循环停止时不能等待回调兜底。此处描述已批准的候选合同，不代表运行时验证已完成。

### 日志器与诊断配置

日志器使用 opaque handle 注入。共享控制块与最终删除留在 QCurl 库内；manager 和已经创建的
reply 会各自保留 handle 快照，因此替换 manager 当前 logger 不会改变既有请求的日志目标：

```cpp
#include <QCNetworkDefaultLogger.h>

QCurl::QCNetworkDefaultLogger *implementation = nullptr;
auto logger = QCurl::QCNetworkLoggerHandle::createWithBorrow(&implementation);
implementation->enableConsoleOutput(true);
manager.setLogger(logger);
```

`implementation` 是非 owning 借用，只能在至少一个同控制块 handle 存活期间使用。文件输出配置和
日志写入均返回 `[[nodiscard]] QCNetworkLogResult`，调用方必须检查失败或显式声明丢弃。
自定义回调是 `std::function<void(const NetworkLogEntry &)>` 通知函数，必须不抛异常；类型本身不强制
此约束，库不捕获或恢复回调异常。回调在不持有 logger 状态锁时串行执行，可以同步重入；重入日志
进入队列，在当前记录完成后输出。即使文件输出失败，通知仍会执行，后续记录仍可继续处理；日志
结果保留控制台错误优先于文件错误的原有规则，不再提供独立的回调失败状态。

内建 Qt 日志、request 调试输出、logger 与 trace 默认隐藏整个 query（`?[REDACTED]`）。
若已确认初始 query 不含凭据，可对单个 request 显式设置 Full，查看路由/分页等参数：

```cpp
#include <QCNetworkDiagnosticQueryPolicy.h>

request.setDiagnosticQueryPolicy(QCurl::QCNetworkDiagnosticQueryPolicy::Full);
```

若 URL 主机或路径本身包含私密对象标识，使用 `RedactedUrl`：

```cpp
request.setDiagnosticQueryPolicy(QCurl::QCNetworkDiagnosticQueryPolicy::RedactedUrl);
```

该档位将初始和重定向 URL 替换为 `[REDACTED URL]`，trace 文本／请求头／响应头与内建
middleware 错误自由文本只输出固定标记；保留 trace 类型、可靠关联 ID 和 HTTP 状态等
结构化信息。完成日志使用活动 transfer record 的数值 token，不输出可能含私密
`objectName()` 的 QObject。内建 middleware 错误日志始终保留数值错误分类与 HTTP 状态，
未进入网络 attempt 的失败也不例外；错误回调仍收到原始文本。
实际请求与 `reply->url()` 等 raw accessor 保持原值，自定义日志仍需自行处理。

Full **仅解开调用方初始请求 query**，不解开 userinfo、fragment、敏感头、服务器
Location/重定向目标或自由文本错误。所有档位都移除 fragment；fragment-only 日志相对旧输出
更严格。成功/错误 middleware 的初始 URL 字段和 Basic-over-HTTP 警告跟随 request 档位，
错误文本仍脱敏；trace 只允许每 QCurl attempt 的首个安全识别目标记录 Full，CONNECT
不抢占机会，认证重发/重定向保持隐藏。没有该协议/backend 的真实 trace 证据时不能
宣称全协议支持；普通 request URL 日志不依赖 trace。

URL 内的单引号不代表 TEXT 记录结束。可识别的重定向 TEXT 保留完整脱敏 URL；无法
完整判界的疑似 URL 记录只显示固定安全标记，不输出原始尾段。普通非 URL 的 `#` 保持
可见；Full 不会改变这些规则。

Cookie 添加/替换、Server/Proxy 认证的 TEXT 始终隐藏 Cookie 值和认证用户名，Full 不会
解开它们。用户名可以含换行和引号，不能据此断定凭据记录已结束；后续 TEXT 在真实
非 TEXT 协议事件提供可信边界前统一显示安全续段标记，未完成尾段仍受保护。这段期间
正常 TEXT 也可能隐藏，统一分类器生成的安全凭据摘要仍可显示，边界之后恢复普通诊断。

启用 libcurl `lib-ids` 时，trace 会在正文脱敏前核对 callback 起始的 transfer/connection
ID，安全头、凭据摘要、初始目标和固定安全标记均保留各自可靠 ID。一个 callback 可含
多行，或只含一条逻辑行的一部分；无 ID 的片段不猜补 ID，冲突/畸形/嵌套装饰只显示
安全标记。ID 仅在同一 connection cache/multi 内用于关联，connection ID 可以复用。
`lib-ids` 不扩大 Full：libcurl 内部 easy handle 的目标始终隐藏 query，也不消费调用方
初始目标的资格。内部 handle 切换后，其诊断正文在本 attempt 只显示安全标记；正常
调用方记录仍可见。未知来源不能解除凭据保护，无法确认初始目标边界时关闭 Full 资格。

trace 每行最多缓存 4,096 原始字节，所有来源/文本通道共用 12,288 字节；最终每条消息
最多 4,096 个 UTF-16 单元，包含类型、ID 和安全标记。疑似上游截断（如结尾 `...\n`）
不视为完整记录，末行及不确定续段受保护；停止或解绑时丢弃尾段，不原样补写。

trace 按 libcurl 实际规范化目标显示初始 query，
因此含 `/./`、`/../` 的路径可能与普通 request URL 字段不同，但 query 编码不会改变。
匹配失败仍隐藏 query，也不改变实际发送 URL 或为后续目标开放 Full。

`setDebugTraceEnabled()` 控制是否开启 trace，`setLogger()` 决定输出目标，request 的
`setDiagnosticQueryPolicy()` 决定 query 或完整 URL 怎么呈现，三者互不隐含。reply 保留创建时的
策略快照；后改原 request 不影响它。该配置不改变传输、cache key、equality 或 raw accessor；
应用主动打印 raw 数据仍需自行治理，Full 不应设为全局默认。

## 3. HTTP、重试和缓存边界

<a id="http-version"></a>
### HTTP 版本与 HTTP/3

HTTP 版本是请求级偏好，QCurl 将其交给 libcurl，不保证每个环境都使用 HTTP/3。未调用 `setHttpVersion()` 时，两个执行器均不覆盖 libcurl 默认；显式 `Http1_1` 则设置 HTTP/1.1 意图。连接复用和后端协商仍可能影响最终版本，不能要求两执行器实际协商结果完全相同。

| 配置 | 协商与拒绝边界 |
| --- | --- |
| `HttpAny` | 不表达偏好，由 libcurl 自动协商 |
| `Http3` | 优先尝试 HTTP/3，允许按 libcurl 能力和服务端协商降级 |
| `Http3Only` | 只接受 HTTP/3；能力或服务端不满足时失败，不静默降级 |

所有组件的 libcurl 最低依赖统一为 8.14.1；`Http3Only` 仍要求实际运行库带 HTTP/3/QUIC 支持。缺少 `CURL_HTTP_VERSION_3ONLY` 不能改用可降级的 Http3。能力预检查拒绝时，**Core 返回 InvalidRequest，Blocking Extras 返回 UnsupportedCapability，均保留诊断且不发送请求**。协商阶段的传输失败另按相应执行器报告。

在 Quickstart 的请求创建后、`manager.get()` 之前设置：

```cpp
#include <QCNetworkHttpVersion.h>

request.setHttpVersion(QCurl::QCNetworkHttpVersion::Http3); // 业务允许降级。
```

若业务只接受 HTTP/3，改为 `QCNetworkHttpVersion::Http3Only`。服务端也必须支持 QUIC，网络须允许 UDP/443；只看到 curl 命令行工具宣称 HTTP3 还不能证明 QCurl 加载的 libcurl 是同一个构建。能力验证和严格 HTTP/3 专题见[构建与测试](../dev/build-and-test.md#libcurl-consistency)。

HTTP/3 不一定更快，首次握手、UDP 可达性和服务端实现都会影响结果；性能判断需同环境多次采样，见[性能回归](../dev/performance.md)。

### TLS 与代理

默认保持证书链与主机名验证。空 CA 路径沿用 libcurl/TLS backend 的默认信任源，不扫描硬编码系统 CA 文件；显式 CA 路径覆盖 CAINFO。通过 `QCNetworkSslConfig` 设置 CA、客户端证书与 TLS 范围，再交给 `request.setSslConfig()`；不要用关闭校验作为生产修复。Blocking Extras 共用 endpoint verify/CA 子集，当前不因此获得客户端凭据、pin、TLS 范围/cipher 或代理 TLS 配置能力。

代理通过 `QCNetworkProxyConfig` 显式设置，支持 HTTP/HTTPS/SOCKS；HTTPS proxy 的 TLS 配置与目标站点 TLS 配置分开，清除代理 TLS 使用 `clearTlsConfig()`。未配置时继承 libcurl 环境策略，显式 None 才强制直连。环境代理不等于 Qt 全局代理、KDE 桌面代理或 PAC，本库不提供桥接。

已确认 libcurl 8.14.1/OpenSSL 在 HTTPS 代理返回 `407` 并关闭连接后，原生认证重连可能以 `CURLE_SEND_ERROR (55)` 失败；同一连接内的挑战/重发可正常完成。QCurl 保留原生传输错误，不回退明文代理，也不为该依赖限制增加另一条认证执行路径。

### HTTP 方法、重试与缓存

Core 请求入口只接受 `http` 和 `https` scheme；初始请求与重定向都会使用 `http,https` 协议白名单。`file`、`ftp`、`ftps` 不属于 Core HTTP 路径。

Core 与 Blocking Extras 的 `sendCustomRequest()` 都原样发送合法 HTTP method token，
不把大小写转换当作校验。Core 在所属线程且有事件循环时排队启动或报告快速失败；返回后
连接 `finished()` / `error()` 即可观察终态，reply 由 manager 持有。无事件循环、错误线程调用
则同步返回可查询的失败结果；错误线程返回的无 parent reply 由调用线程释放。

重试默认关闭（`maxRetries = 0`）。启用后，GET/HEAD 是默认允许自动重试的方法；其他 method 需要显式选择
`QCNetworkRetryMethodPolicy::AllowExplicitIdempotencyKey`，并在 immutable request snapshot 中提供稳定的
`Idempotency-Key`。网络错误和 HTTP 状态错误共用该门禁。负数、`NaN`、无穷值以及会溢出的 setter 输入会被拒绝并保留旧值，退避使用有界 equal-jitter。

响应体一旦被 `readAll()` 或通用设备下载任务消费，失败后不再透明重试。可 seek 的借用设备也
没有回滚保证。接受重试后，在 `retryAttempt` 通知前清除上一轮的正文和响应观测，退避等待期间保持清空。
文件下载任务只在独占 writer 能恢复本次输出时重试。覆盖失败时保留已有文件，追加失败时恢复追加前长度。
请求失败或取消时，续传任务只清理已打开的目标，恢复成功时沿用原请求错误。

异步 `reply->pauseTransport(mode)` 的用户暂停方向跨获准重试保留：下一轮仍显示 `Paused`，
`Recv` 在首次响应体交付前暂停，`Send` 在首次上传正文字节前暂停，`All` 同时暂停两者。
暂停不会阻止新 attempt 准入或连接，也不暂停 HTTP 请求头；无上传正文的 `Send` 不阻止接收。
已暂停时重复调用不替换方向。一次 `resumeTransport()` 清除用户意图，但内部接收背压和上传源等待
仍按各自条件解除。也可在 `retryAttempt` 通知或退避等待期间恢复：不向已结束的 easy handle
提交原生恢复，下一轮按 `Running` 启动。活动传输原生恢复失败时保留暂停并输出诊断。
恢复可同步交付 `readyRead`；槽内再次暂停或取消有效，外层恢复不会覆盖该操作。
终态后的暂停/恢复无效，取消后不继续发布正文或进度。

`overwrite=false` 且本地文件已有 `N > 0` 字节时，任务自动发送 `Range: bytes=N-`。
`206` 追加要求 identity 表示、匹配的 `Content-Range`、响应字节数和最终文件长度。
没有 validator 时，任务仍按这些条件追加。长度相符只能确认范围完整，本地前缀的版本须由调用方确认。
请随前缀保存同一 URL 和表示的**强 ETag**，在完整请求中用 `If-Range` 原样传入，包括引号。
弱 ETag 或另一次查询得到的新版本 ETag 都不适合作为这个前缀的 validator。

```cpp
#include <QCNetworkRequest.h>
#include <QCNetworkResumableDownloadJob.h>

QCurl::QCNetworkRequest downloadRequest(QUrl(QStringLiteral("https://example.com/file.bin")));
// prefixEtag 来自保存本地 file.bin 前缀时的响应头，例如 QByteArrayLiteral("\"release-7\"")。
downloadRequest.setRawHeader(QByteArrayLiteral("If-Range"), prefixEtag);
downloadRequest.setRawHeader(QByteArrayLiteral("Accept-Encoding"), QByteArrayLiteral("identity"));
auto *job = new QCurl::QCNetworkResumableDownloadJob(
    &manager, downloadRequest, QStringLiteral("file.bin"), false, &manager);
// 在 start() 前连接 finished()，按 Quickstart/公开头处理结果并释放 reply 与 job。
job->start();
```

收到完整 `200`（例如源站忽略 Range 或 `If-Range` 的版本已变化）时，任务安全覆盖旧文件。
收到 `416` 时，只有 `Content-Range: bytes */N` 的总长等于本地长度才视为完成。
没有可靠 validator 又要求版本一致时，可用 `overwrite=true` 和未设 Range 的请求从头下载。
见 [QCNetworkResumableDownloadJob](../../src/QCNetworkResumableDownloadJob.h)。

<a id="download-job-lifecycle"></a>
### 下载 Job 的完成与资源恢复

下载任务先接入写入端，再通知中间件。开启调度后，`onReplyCreated()` 内调用 `execute()` 不会提前启动，
不要在这个回调里等待调度。响应中间件只能读到写入端处理后的剩余字节，不能假设正文仍完整。

设备任务不会把已知的 HTTP 错误页写入设备。成功响应在传输中遭遇拒写时，任务与 reply 都失败；
若 reply 已经成功完成，最后一段缓冲数据才写入失败，则只有任务失败。HTTP 状态码从 600 起按
`NetworkError::Unknown` 报错，保留原状态码。已有传输错误优先。

`QCNetworkDownloadToDeviceJob` 与 `QCNetworkResumableDownloadJob` 沿用 Reply 的 `finished` 触发正常完成处理。将 `job->reply()` 关联到 CancelToken 后，2.4 已批准的 B 合同要求 token 析构同步停止请求，存活 Job 在 Reply 的延迟 `finished` 到达后收尾；**Reply 已为 `Cancelled` 不代表 Job 已完成或输出已恢复**。在 `start()` 前连接 Job 自身的 `finished`，按该信号读取 Job 结果并安排设备与 Job 的释放。

通用设备下载不承诺回滚已写入的数据；续传任务仍按既有规则清理已打开的目标、恢复本次输出，恢复成功时沿用原请求错误。token 不接管或延长 Reply、Job、manager、设备的寿命；通知前 Reply/parent 已销毁则撤销通知，既有 Reply 销毁处理与 Job/writer 析构清理仍按各自职责执行，不新增专用恢复或兼容路径。

终态分发中任一信号槽同步删除 Reply 都会停止后续通知，事件循环停止也不保证 `finished` 必达；不能依赖延迟通知替代 owner 清理。owner 析构若主动推进 nested event loop，须先断开或失效化业务观察，不把延迟当作任意父析构栈已退出的保证。完整时序与验收边界见[析构取消迁移](migration-2.4.md#cancel-token-destruction)。

### 缓存行为

缓存通过 `setCache()` 显式注入。`OnlyCache` 在后端缺失或未命中时异步返回 `InvalidRequest`，零网络请求。
缓存请求键包含 method、规范化 URL、正文解码方式、参与 `Vary` 的请求头和 `cachePartitionKey`。自定义缓存也必须
将 `responseBodyDecodingEnabled()` 纳入身份。该值取自实际生效的 `CURLOPT_ACCEPT_ENCODING` 策略，显式 raw
`Accept-Encoding` 优先时为 false。带认证身份但没有分区的响应不得存储。

**范围与变体。** 没有前置条件的范围请求可以命中完整的 `200`，缓存不切片或合成 `206`。需要源站
处理范围时使用 `OnlyNetwork`，仍须准备接收完整 `200`。声明 `Vary: Range` 时按实际出站范围匹配，
`setRange(1, 2)` 与 `Range: bytes=1-2` 等价，均不匹配无范围请求。旧 v5 中有歧义的范围索引失效。

手工入库合并原始 `Vary` 和显式维度，任一来源包含 `*`、无效字段或无法确定的维度时拒存。
HEAD 200 的验证字段或线缆长度冲突时删除匹配的旧变体，即使 HEAD 带有 `no-store`。匹配的 HEAD 200
或自动验证的 GET 304 在更新元数据时保留旧正文及已有维度。新增限制会替换原通用条目，避免跨变体命中。

**请求条件。** GET/HEAD 的 `If-None-Match`、`If-Modified-Since`、`If-Match`、`If-Unmodified-Since`
及 GET 范围请求的 `If-Range` 由源站判断。库不补写验证头、不直接回放、断线不回退；`OnlyCache`
仍不联网，按未命中处理。调用方条件得到的 `304` 保留空正文。只有库自动验证且实体匹配时才恢复原正文，
明确冲突的 ETag 不更新原条目。请求 `no-store` 同样绕过缓存，且不保存响应。

**重验证。** 请求或候选响应任一方指定 `no-cache` 或 `max-age=0`，必须先验证或获取新响应。
`OnlyCache` 此时报告未命中，`PreferNetwork` 失败保留网络错误。对于没有这些限制的普通过期项，
`AlwaysCache` 和 `OnlyCache` 仍可回放。`OnlyNetwork` 不读写缓存。

**磁盘统计。** 磁盘格式使用 v5，v4 条目失效重建。清理只处理可识别的缓存文件。`remove()` 只有
实际删除匹配条目且无删除失败时返回 true。无法完整统计目录时 `cacheSize()` 返回 `-1`，恢复统计前
拒绝新增。`clear()` 返回删除和失败计数；先检查状态和错误码，`CacheDirectoryUnavailable` 且无法
确认残留量时 `remainingBytes()` 为 `-1`。不要把未知值转为无符号数。确实不存在或为空的目录计为 0。

内存缓存的零预算清空并拒绝所有条目。正预算按正文字节和 LRU 管理，最多保存 4,096 条。`cacheSize()` 统计正文字节。

无缓存或 `OnlyNetwork` 路径不保留已消费响应的缓存副本。允许缓存的 GET 响应使用现有
`maxCacheSize()` 约束收集量；超过容量即放弃缓存，但网络数据交付不受影响。

### 连接池配置与请求统计

`QCNetworkConnectionPoolManager::setConfig()` 只提交线程安全的进程模板。每个传输域的 CURLM
在自己的下一次网络 admission 前应用快照，不广播到其他域，也不打断已有传输。
`multiMaxTotalConnections` / `multiMaxHostConnections` 是每个 CURLM 的原生连接上限，
`multiMaxConcurrentStreams` 是每连接并发流上限，`multiMaxConnects` 是连接缓存容量；清除后
分别恢复 libcurl 默认值 `0`、`0`、`100`、`0`。同线程可以存在多个域，合计连接数可以超过
单域配置值；这些值不是线程或进程级总配额。manager 调度器的请求排队与 libcurl 的连接等待
是两层独立约束，统计不会按域重复累计。

### Cookie 与 TLS session 共享

`ShareHandleConfig` 仅提供 Cookie 和 SSL session 两个独立开关，默认均关闭。
显式共享 store 按 manager 隔离，可跨该 manager 的传输域；旧 share-DNS 接口已移除。
没有显式 SSL share 时，同 CURLM 仍有 libcurl 的隐式 TLS session 缓存，不同 CURLM 不共享它。
TLS session 恢复不会关闭证书链、主机名或 SNI 身份验证。

在途改成全关时，新传输立即不绑定 share；旧传输保持原绑定直到安全脱离。这不等于清空
Cookie、DNS 或连接缓存。非空配置在有用户时延迟，仍按旧 applied 配置执行并给出诊断；
最后用户退出后应用最新期望。连续变更只保留最新值，改回 applied 会撤回 pending，
不会在空闲时重放已撤回的配置。必需 share 操作失败拒绝传输，不无声改为不共享。

`exportCookies(filterUrl)` 和相同筛选路径的异步导出按域/路径匹配，并在协议非空时过滤 Secure cookie：只有 `https` / `wss` 可以匹配，`http` / `ws` 及其他协议均排除。无协议时保留域/路径筛选，空 URL 导出当前 store 可见全部 cookie；后二者不是向任意目标发送的授权。Blocking snapshot 仍须由调用方按下文要求筛选。

`maxIdleTime` / `maxConnectionLifetime` 限制可复用连接的空闲年龄与总年龄；
TCP keepalive 固定启用，空闲 60 秒后探测，间隔 30 秒。`multiplexingEnabled` 控制原生
多路复用，不改写请求 HTTP 版本。无效的重复上限、HTTP/1.1 pipelining 与 warming 开关已移除。

统计中的 `activeRequests()` 是进入 multi 且未结束的 Core 请求数（包含重试退避），
`totalRequests()` 是已结束请求数（含失败、取消、销毁，不含缓存或 mock）；
`reusedConnections()` 只统计已取得响应且可确认复用连接的请求，不提供推算的空闲连接数。
`resetStatistics()` 清空历史累计量，但保留仍在运行的活动请求数。

## 4. WebSocket 配置

WebSocket 的 public 配置入口集中在以下头文件注释：

- `src/QCWebSocket.h`：连接生命周期、`QCWebSocketOptions`、`close(...)` / `ping(...)` / `pong(...)`
- `src/QCWebSocketReconnectPolicy.h`：重连次数、指数退避参数、可重连 close code 集合

常见边界可先关注：

- `QCWebSocket` 构造时必须传入 `QCWebSocketOptions`；连接超时、TLS、重连、自动 Pong、关闭超时和缓冲上限都通过 options 配置
- `QCWebSocket::open()` 在 `Closed` 状态下允许再次调用；只有 `Connecting / Connected / Closing` 状态会拒绝并发 `open()`
- `abort()` 立即结束连接并取消自动重连，之后可调用 `open()` 建立新连接
- 握手失败且重连关闭或耗尽时进入 `Closed` 并发布一次 `disconnected()`。重连等待期间为 `Unconnected`，池保留原活动 lease 和容量占用
- 重连数值 setter 返回 `UpdateResult`。次数必须非负，延迟可取 0 到 `INT_MAX` 毫秒，退避乘数必须有限且非负。`InvalidArgument` 表示保留原值
- `close(reason)` 的 `reason` 最大 123 字节。可发送和接收 `BadGateway`（1014），协议保留状态码不能发送
- `ping(...)` / `pong(...)` 的 payload 最大 125 字节
- `setOptions(...)` 必须在 owner thread、下一次 `open()` 前调用；`Closed` 状态可为重连前重新配置，`Connecting / Connected / Closing` 阶段或错误线程会拒绝修改并保留旧值，成功时清空错误输出
- `maxFrameBytes`、`maxMessageBytes`、`maxPendingSendBytes`、`maxReceiveBufferBytes` 必须为正值且不超过 256 MiB；非法设置返回 `false` 并保留旧值
- `closeHandshakeTimeout` 必须为正值；超时后连接会执行有界 teardown
- WebSocket 属于 Other Extras 组件并标记为 Preview，须显式消费 OtherExtras；握手复用现有 multi 驱动，不使用 owner-thread 阻塞传输或独立 worker transport
- 发送队列、frame/message/receive buffer 都有硬上限，partial send 和 `CURLE_AGAIN` 会等待后续事件继续；文本消息在交付前完成 UTF-8 校验
- WebSocket Preview 不提供 `permessage-deflate`；底层无法表达 RSV1 时不会模拟压缩语义

WebSocket 池的成功 `acquire()` 结果携带不透明 lease id。直接调用结果工厂时，`success(id)`
要求原池已签发该非零 id，`failure(status, error)` 要求 `status` 为 `Success` 以外的状态，
并返回 id 为 0 的结果。调用方负责满足工厂前置条件。解析和释放 lease 时，在原签发池的
owner thread 调用 `resolveLease()` 或 `release()`，以该池对 lease 的归属和有效性检查为准。
见 [QCWebSocketAcquireResult](../../src/QCWebSocketPoolResults.h)。

示例目录（`examples/WebSocketDemo/`、`examples/WebSocketPoolDemo/`）只演示典型用法，不定义参数合同。

## 5. Blocking Extras 的响应边界

显式启用 BlockingExtras 后，`QCBlockingRequestOptions::maxInMemoryBodyBytes()` 限制内存响应，
超限返回 BodyTooLarge。大响应使用 `downloadToDevice()` 写入调用方设备，此时 body 为空，
bytesReceived 记录实际字节。InputDeviceError、OutputDeviceError、ReplayNotSupported 等错误
应作为主判断；diagnosticCurlCode 只辅助定位，不能代替结果状态。

Blocking 请求通过 `QCCookieSnapshot` 传入 cookie，通过 `QCCookieDelta` 取得响应的变化，
无需跨线程访问 manager 的 cookie store。执行器将快照中名称非空的条目展开为 `name=value`。
**调用方负责按目标 URL 筛选快照**，检查域及路径匹配、Secure 所需的 HTTPS 和有效期。
对于 host-only cookie，目标主机还须与保存 cookie 时的来源主机完全相同。无法确认来源或
适用范围的条目应排除。

一份快照只对应一个预期目标。自动重定向期间没有逐跳筛选，即使同主机内的新路径也可能超出
作用域。无法确认每个跳转目标都适用时，应关闭自动重定向，为下一目标单独筛选并发送请求。
下面在工作线程使用同一份已为 `target` 筛选的 `targetSnapshot` 和已打开的可写设备 `output`。

```cpp
#include <QCBlockingNetworkClient.h>

QCurl::QCNetworkRequest request(target);
request.setFollowLocation(false);
QCurl::QCBlockingRequestOptions options;
options.setCookieSnapshot(targetSnapshot);
QCurl::QCBlockingNetworkClient client;
const auto getResult = client.get(request, options);
const auto downloadResult = client.downloadToDevice(request, &output, options);
```

在未另设 raw `Cookie` 的请求中，两处改传默认 `QCBlockingRequestOptions{}` 即使用空快照，
GET 和设备下载均省略 Cookie 头。
缓冲和流式 POST 遵循同一重定向策略，需要重放时设备须可 seek。`headers()`、`rawHeaders()`
和 `cookieDelta()` 取最终响应段。设备线程、重放能力与详细结果约束见
[Blocking 公开头](../../src/QCBlockingNetworkClient.h)。

## 6. 排障与常见问题

建议优先：

1. 开启/查看日志（如你已启用日志或中间件）
2. 对照 [性能回归](../dev/performance.md) 与相关模块文档
3. 复现最小样例后再上报问题（见[支持与反馈](../../SUPPORT.md)）

## 重试预算、查询与解析覆盖

`QCNetworkRetryPolicy::setMaxCumulativeDelay()` 和 `setMaxElapsedTime()` 接受可选毫秒值。
默认 `nullopt` 不限制；非负值返回 `Applied`，负值返回 `InvalidArgument` 并保留旧值。
等待预算累计已经接受的计划等待，等待中取消不冲销；总耗时从首次 Running 起算，
包含传输与重试等待，不计初次排队。两项都只在决定下一次重试时检查，恰好达到上限允许，
拒绝时保留本次错误、正文和输出，不中断首个或正在传输的请求，也不替代传输超时。

<a id="retry-after-dual-api"></a>
### Retry-After 双查询与原生诊断

`retryAttemptCount()` 不含初次传输，`cumulativeRetryDelay()` 是已接受的计划等待，
不是实际睡眠时间。两个 Retry-After getter 在 Reply 所属线程读取，各自只表示一个范围：

| 查询 | 单位与范围 | 空值与零 |
|---|---|---|
| `finalResponseRetryAfter()` | 可选毫秒；最终目标普通响应段的 D3 建议 | 缺失或无效为 `nullopt`；合法零、过去日期为 `0ms` |
| `libcurlRetryAfterSeconds()` | 可选秒；当前已结束 native easy attempt 的实际 getinfo 快照 | 未执行/未完成或查询失败为 `nullopt`；成功查询保留实际 `0s`，不附加 D3 上限 |

D3 在完整字段到达时计算，同段最后一条决定结果；非法或截断末项不回退。
新普通段、新 attempt 清除旧值；103、已跟随的中间重定向和 Trailer 不参与。
普通段完整后正文失败或直接取消仍保留该段建议；仅缺末空行时，只有原生成功完成、
目标归属明确且决定字段完整才在完成点确认，不重新计算日期。
已跟随后下一跳在状态行前失败时 D3 为空，native 秒值仍按 getinfo 实际结果保存。

先按 HTTP-date 解释，再按非负十进制秒数解释；D3 建议上限为当前 bundled 基准的
21,600 秒，不是 HTTP 的永久上限。慢正文、完成点确认和延迟查询不扣减已固定建议。
native 缺失/非法字段均可能返回 `0s`，因此零既不证明字段存在，也不证明请求成功。

自动重试只对现有资格集合中的 429/503 使用 D3，不使用 native 秒值补值或回退。
正建议 `S` 与 equal-jitter 退避 `B` 产生 `min(max(B, S), maxDelay)`；零或无值沿用 `B`。
`maxDelay` 可以使计划短于完整建议；不承诺始终等待足额服务端建议。
预算相等允许，超预算不重试，不为凑预算缩短计划。接受重试后、流控恢复及
`retryAttempt` 等首次可重入通知前清除两项旧建议和 native 诊断；等待取消不退还累计量。

以下输入假定没有触发新 attempt；native 栏只列当前 bundled 可确认的结果，
重复字段、重定向与日期始终以本次 getinfo 的实际快照为准，不把 D3 当作 native 期望值。

| 服务端输入或结束方式 | D3 查询结果 | native 查询说明 |
|---|---|---|
| 最终完整 `Retry-After: 8` | `8000ms` | 成功查询为 `8s` |
| 没有字段 | `nullopt` | 完成后成功查询通常为 `0s` |
| 末项为 `invalid` 或空字段 | `nullopt`，不回退此前合法值 | 成功查询保留原生值，不能据 `0s` 区分缺失与非法 |
| 合法 `0` 或已过去的 HTTP-date | `0ms`，不是无值 | 成功查询为原生 `0s` |
| 完整合法十进制 `999999` | `21600000ms`，按 D3 上限收敛 | 不在 QCurl 中另加 D3 上限；保留底层实际秒值 |
| 超过整数表示范围的纯数字 | `nullopt` | 不用 native 查询补回 D3 |
| 中间 302 含 `8`，已跟随后最终 200 不含该字段 | `nullopt` | 可以保留前段原生建议；以 getinfo 为准 |
| 已跟随 302 后，下一跳未返回状态行便断开 | `nullopt` | 当前 `/dead → /drop` 样本为 `8s`、native code `52` |
| 没有跟随的最终完整 302 含 `8` | `8000ms` | 与 D3 独立保存该次原生查询 |
| 仅 103 含建议，或仅 Trailer 含建议 | `nullopt` | libcurl 的收集范围与 D3 不同，不能互相补值 |
| 同段先 `8`、后 `invalid` | `nullopt` | 不拿原生结果恢复被非法末项清除的 D3 |
| 503 字段完整，仅缺头段末空行，且原生成功完成 | 完成点确认，仍为到达时算出的 `8000ms` | 原生可能未采纳最后字段，必须保留实际查询结果 |
| 最后一条 Retry-After 本身截断，或未闭合段随传输失败结束 | `nullopt` | 成功 getinfo 仍独立保留；不修补输入 |
| 普通头完整确认后，正文失败或调用者直接取消 | 保留已确认的 `8000ms` | 真实 DONE 可有值；直接取消未取得 DONE 时为空 |
| 503 接受重试后，最终 200 没有建议 | 等待时及最终均为 `nullopt` | 等待时为空；最后只保留 200 attempt 的实际查询 |

**计划不等于查询。** 例如最终建议为 8 秒、本次客户端退避为 700 毫秒、
`maxDelay` 为 5 秒，D3 仍返回 `8000ms`，但计划为
`min(max(700ms, 8000ms), 5000ms) = 5000ms`。累计可用预算为 4999 毫秒时
不重试；恰好为 5000 毫秒时允许。合法零建议不会强制立即重试，本例仍采用
700 毫秒客户端退避。日期在字段到达时固定，慢正文与晚读不会重新倒计时。

Core 与 Blocking 的 `diagnosticCurlCode()` 均返回 `std::optional<int>`。
只从真实 `CURLMSG_DONE` / `curl_easy_perform()` 保存：有值 `0` 为真实 `CURLE_OK`，
非零为实际完成码，未取得结果为 `nullopt`。人工 Blocking `success/failure`、纯缓存/mock、
执行前拒绝和无完成结果的直接取消均不伪造零。Blocking 没有公开诊断 setter。
Core 非终态查询为空，首次终态通知前冻结，终态后稳定；getter 不访问已清理的 easy。

在已连接 `finished()` 的所属线程槽中，先处理高层错误，再记录各域：

```cpp
const auto error = reply->error();
if (error != QCurl::NetworkError::NoError) {
    qWarning() << "QCurl 高层错误" << static_cast<int>(error) << reply->errorString();
}
const auto native = reply->diagnosticCurlCode();
qInfo() << "libcurl 完成码"
        << (native ? QString::number(*native) : QStringLiteral("无值"));
const auto finalHint = reply->finalResponseRetryAfter();
const auto nativeHint = reply->libcurlRetryAfterSeconds();
qInfo() << "最终普通响应建议 ms"
        << (finalHint ? QString::number(finalHint->count()) : QStringLiteral("无值"));
qInfo() << "libcurl 原生建议 s"
        << (nativeHint ? QString::number(nativeHint->count()) : QStringLiteral("无值"));
```

JSON 必须把无值写为 `null`，真实零写为 `0`，不能通过 `value_or(0)` 混淆。
HTTP 404 可以有 native `0`；缓存回退成功也可以保留实际失败码（例如 `52`），
整体成功始终判断 `error() == NetworkError::NoError`，不由 native 值决定。
直接取消没有 DONE 时，高层为 `OperationCancelled`、native 为 `null`；真实进度回调
非零或读取回调 `CURL_READFUNC_ABORT` 完成则保存 `42`，写短写或
`CURL_WRITEFUNC_ERROR` 完成保存 `23`。回调中止不能统一改成 `42`，高层分类仍各自保留。
304 合并只改变公开响应，保留已取得的 native 码与秒数；其网络接收正文为 0 B，
即使随后公开了缓存正文。D3 中来自网络的字段保留到达值，缓存/mock 字段首次物化时解释。

### 拒读下载与头部预算

两个下载 Job 在目标普通段确认前不读取正文、不写设备、不创建/截断/追加或空提交文件。
未跟随 301/302/303/307/308 的完整未超限响应保留在 Reply，由 Job 报
`RedirectNotFollowed`；底层失败优先。成功完成却无法确认目标时 Job 报 `InvalidRequest`。
目标未确认或按 Job 合同拒读时（含设备 Job 的 HTTP 错误页），现有 Reply 缓冲按实际
正文回调字节保留，硬限 1,048,576 B，含解压后的字节，整块放不下则追加前拒绝。
这一阶段不触发依赖消费者读取的软背压；用户暂停、上传暂停、取消和真实超时不受影响。
普通重定向超限为 `BodyTooLarge`，已确定 HTTP 错误保留原分类，native 仍是实际结果
（写拒绝通常为 23）。这是未读量预算，不是容器容量或进程峰值承诺。

Core 每个 native attempt 的 `rawHeaderData()` 硬限为 8,388,608 B，计入状态行、
分隔、1xx、CONNECT、重定向和 Trailer 的全部 header 回调；换 attempt 重新计量。
超限完整块追加前拒绝，保留已收完整前缀；无更优先错误时为 `BodyTooLarge`。
当前普通段字段索引换段释放，链累计只计数，不再以约 1 MiB 的链累计提前中止。
该预算不是总内存承诺，也不是任意输入下与 native 停止点无条件相同的承诺；
预算内的五跳基准须一致，依赖升级需重新核对单段、累计和 Trailer 路径。

普通 Core 消费者无需功能宏即可调用 `setResolveOverride({QStringLiteral("host:443:127.0.0.1")})`。
只接受 host:port:IPv4，端口 1–65535；各字段首尾空白去除，空列表清除覆盖。
主机使用 Qt `QUrl::toAce()` 规则规范化，getter 返回与编码 URL 匹配的 ACE 形式。
例如 `bücher.invalid:443:127.0.0.1` 与 `xn--bcher-kva.invalid:443:127.0.0.1`
返回同一条目；大小写、合法 Unicode 组合形式与 Qt URL 保持一致，ASCII 内部名称仍可用。
主机编码失败或结果为空同样返回 `InvalidArgument`，不接受内部空白和控制字符。
列表中任何空项、非法项或 libcurl 扩展语法均原子拒绝并保留旧值；调用方必须检查结果。
请求副本独立，RESOLVE 列表原样适配到 `CURLOPT_RESOLVE`，重复 host/port 由后项生效。
原 URL、HTTP Host 和 TLS 验证主机保持原域名，不改写成连接目标。

`resolveIsolation()` 默认是 `QCNetworkResolveIsolation::Isolated`；
`setResolveIsolation()` 接受 `Isolated` 或 `NativeShared`，非法枚举原子拒绝。
策略与列表互不清除，清空列表也不重置策略：

- **Isolated**：完整有效规则等价的请求可共享域内 DNS/连接缓存；不同规则和无覆盖请求
  不跨域复用。域有界回收，活跃、重试和持久传输所需资源不会提前释放。
- **NativeShared**：显式选择同线程固定 CURLM 的原生共享语义，不按列表或 manager 再隔离
  DNS/连接；同线程不同 manager 也可能观察到暖缓存。清除覆盖不等于 flush。

异步与 Blocking Extras 使用相同原生选项和地址族约束，但 Blocking 每次使用独立 easy，
没有跨调用 multi 缓存，不能把异步暖缓存行为外推到同步调用。
内部 `connectTo` 单独映射 `CURLOPT_CONNECT_TO`，可与 RESOLVE 同时生效；RESOLVE 匹配
实际本地解析目标，代理远端解析不能由它强制替换。必要选项或资源失败直接拒绝传输，
不丢弃配置、改用系统 DNS 或从 Isolated 降级为 NativeShared。

原生传输终态的 `httpStatusCode()` 采用 `CURLINFO_RESPONSE_CODE`；代理 CONNECT 被拒绝、
尚未收到目标响应时为 0，不把代理的 403 冒充目标状态。原始头仍可用于诊断。
其余高级网络路径 API 继续是内部测试能力，安装 target 不导出整组宏。

这些 Public 接口（含 Preview）遵循[版本与兼容政策](../dev/release/versioning-and-compatibility.md)：从 2.1 起，同 `major.minor` 后续 patch 向后兼容源码、受支持 shared ABI、安装消费与公开行为，跨 minor 不保证兼容。它们不自动接管消费方的上层重试。
