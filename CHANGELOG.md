# QCurl Changelog

记录 QCurl 当前版本和历史版本。历史说明保留当时的交付与兼容范围，维护资料见[历史索引](docs/dev/archive/README.md)。

<a id="current-release"></a>
## [2.4.0]

2.4.0 开启新的兼容线。**从 2.3 或更早版本升级须调整受影响的调用，并重新编译、链接所有下游。** 重点检查重定向、代理、请求头和取消通知，详见[迁移到 2.4](docs/user/migration-2.4.md)。

### 版本与公开接口

- `PROJECT_VERSION=2.4.0`；Core 与 Other Extras 使用 `VERSION 2.4.0`、`SOVERSION 2.4`，CMake 包继续采用 `SameMinorVersion`，Arch 完整开发包为 `qcurl 2.4.0-1`。不提供旧 SONAME 兼容链接。
- Reply 错误信号由 `error(NetworkError)` 改为 `errorOccurred(NetworkError)`，保留无参 `error() const` 查询。
- 请求头保留顺序和重复项。改用 `rawHeaders()` 遍历字段对，使用 `appendRawHeader()` 追加；`setRawHeader()` 替换全部同名项。
- 用 `finalResponseRetryAfter()` 查询最终响应建议（毫秒），用 `libcurlRetryAfterSeconds()` 查询原生传输结果（秒）。Core 和 Blocking 的 `diagnosticCurlCode()` 返回 `std::optional<int>`，缺值与成功码零不同。
- 库自产开发者日志、公开错误描述、校验说明及 Diagnostics 摘要统一固定英文，不随 locale 或应用翻译器变化；原生／调用方文本保留来源及既有脱敏，与 WebSocket Close reason 共用的协议错误文本不翻译，协议与业务字节不变。错误分类、状态和成功时空错误规则不变；依赖旧中文措辞或直接显示中文提示的下游按[诊断文本迁移](docs/user/migration-2.4.md#开发者诊断与公开错误文本)调整。
- Range 起止值统一为 `qint64`。Happy Eyeballs 与本地端口范围 setter 返回 `QCNetworkConfigUpdateResult`，非法输入保留旧值，新增显式 clear；这些高级接口的 opt-in 边界不变。
- HTTP header 和 content-encoding 常量改为 constexpr view；非平凡公开默认实参移到 out-of-line 重载。需要 owning 值或指定函数指针的调用方须相应调整。
- 公共非模板隐式共享值类型的 `noexcept` 移动构造、移动赋值和成员 `swap()` 在库内定义，保留 Qt 共享类型声明和必要的头内转发。可能触发写时复制的公开写操作移除 `noexcept`。四个缓存值额外支持移后默认读取与再次写入。
- TestSupport 捕获的 connect/receive-idle/total timeout 统一为 `set*TimeoutMs(qint64)` + `clear*TimeoutMs()`；Request 与 scheduler equality 改为 hidden friend。WebSocket 属性统一稳定性标记，logger 不再可拷贝/移动。
- 最低依赖保持 Qt 6.10.3、libcurl 8.14.1、CMake 3.16、GCC 11 / C++17；Core 不增加 `Qt6::CorePrivate`。

### 行为与边界

- 请求默认不跟随重定向，需要时显式调用 `setFollowLocation(true)`。两个下载 Job 对未跟随的 301/302/303/307/308 返回 `RedirectNotFollowed`，不向目标写入重定向正文；普通 Reply 保留真实 HTTP 响应。
- 未配置代理时沿用 libcurl 的环境代理和绕过规则。显式 `None` 强制直连，显式指定有效代理则强制使用该端点。
- 503 与 429 自动重试采用最终普通响应段的末条 `Retry-After` 建议。建议在字段到达时固定，上限为 21,600 秒；不继承中间段或 Trailer，不替代重试资格、延迟上限与总预算。
- 按 URL 导出 cookie 时，非空且不是 https/wss 的协议不匹配 Secure cookie；未指定协议仍只按域/路径筛选。
- Core 每次原生传输的原始响应头累计上限为 8 MiB，包含中间段及 Trailer；超限时整块拒绝，无更高优先级错误时返回 `BodyTooLarge`。上传设备销毁后不再被误判为可重放空正文。
- 修复同步槽销毁、seek 回调重入、重试 flow 解除通知和 mock 已终态后继续计时；完善原生句柄解绑、share 生命周期和诊断退出收尾。
- 缓存 key 尊重空 raw header 覆盖，元数据同名头替换去重，空磁盘目录拒绝；减少已确认热点的重复正文 I/O、解析和临时分配。
- Blocking 支持未知长度顺序设备的单次流式 POST；失败时保留允许保留的正文和普通响应头。Core 与 Blocking 的接收量统一按网络正文传输字节统计。Multipart 长度和 seek 边界严格校验；WebSocket Closing 时继续处理同批次 Close。
- `QCNetworkDiagnostics::checkSSL()` 返回实际协商的 TLS 版本，握手成功后的断连不再被误报为握手失败。
- `QCNetworkCancelToken` 在所属线程析构时同步停止关联的未终态 Reply，但不在析构内发送 Reply 业务信号。仅对本次取消且存活的 Reply，在事件循环继续时延迟发布 `stateChanged(Cancelled) → cancelled → finished`。Reply 提前销毁或被同步槽删除时，停止余下通知。
- token 仍只借用 Reply，不改 parent、不持有 Reply 强引用；析构不发 token 自身的 `cancelled` / `requestCompleted`。创建完成后在 Reply 所属线程显式调用 `cancel()` 通常同步发出终态信号；创建期间取消则立即生效，最外层创建流程退出后排队通知。终态及 Scheduler 计账不重复。存活 middleware 和 download/resumable Job 的收尾恢复沿用 Reply `finished`，不新增公共开关或兼容路径。
- 延迟通知不保证任意父对象析构栈已退出；owner 析构主动推进 nested event loop 前须断开或失效化业务观察。事件循环停止不保证通知必达，资源仍由原 owner 清理。升级责任见[取消与生命周期迁移](docs/user/migration-2.4.md#cancel-token-destruction)。

### 交付与兼容范围

- 正式验收使用四棵独立构建树，覆盖 GCC/Clang 测试、HTTP/3 一致性、shared/static 安装消费、首版 ABI 参考捕获与独立回验。具体环境、实际结果及未运行项见随包验证记录。
- 2.4 首版参考用于后续同线补丁比较，不证明与 2.3 的二进制兼容性。详见[2.4.0 发布合同](docs/dev/release/2.4.0-release-contract.md)。
- 缓存容器与 LoggerHandle 分配结构大改未纳入本次交付。

<a id="2.3.0-release"></a>
## [2.3.0] - 2026-12-03

2.3.0 开启新兼容线，包含 `v2.2.1` 之后的 25 个请求、缓存、下载、WebSocket、日志与诊断主题修复。升级须调整受影响调用并重建下游，见[迁移到 2.3](docs/user/migration-2.3.md)。

### 版本与公开接口

- 两运行库采用 `VERSION 2.3.0`、`SOVERSION 2.3`，包使用 `SameMinorVersion`。最低依赖保持 Qt 6.10.3、libcurl 8.14.1、CMake 3.16、GCC 11 / C++17。
- WebSocket 重连策略四个数值 setter 返回 `UpdateResult`，增加 `[[nodiscard]]` 并移除 `noexcept`。非法输入保留原值，延迟与关闭握手超时限制在 `INT_MAX` 毫秒内。
- 缓存身份包含正文解码方式，磁盘格式为 v5，旧 v4 条目失效重建。

### 请求、重试和缓存

- 保留原始头字节，允许单字节 Range，在发送前拒绝非法请求字段、代理 host 结构及越界 multi 连接限制。
- 阻塞流式 POST 对齐缓冲请求的重定向、最终响应头与 cookie 变化。Multipart 副本可并发编码，文件读取失败保留原表单。
- Cookie 在解绑前持久化，SSL session 共享切换保留 cookie。取消重入和静默终止释放调度槽位。
- 退避计算复杂度有界，覆盖递减与溢出。用户暂停跨重试保留，恢复中的重入操作继续生效。
- OnlyCache 未命中直接失败，HEAD 按最终字段失效旧 GET。年龄和 304 新鲜度按本次 HTTP 交换计算。
- 缓存后端回调可安全销毁相关对象，排队执行与显式执行只启动一次。下载成功前排空正文，续传失败恢复原输出长度。

### WebSocket、日志和诊断

- 撤销失效原生传输借用，统一重连终态并保留等待中的池 lease。致命 multi 驱动错误完成受影响域的清理。
- 修正发送背压、零进展帧、原生失败、控制帧边界和 UTF-8 处理。接收预算耗尽后排队续读，任务绑定连接代次。
- 握手复用端点 TLS 策略，连接池维护回调后重新检查连接资格、idle 代次和保活期限。
- 自定义日志回调异常返回 `CallbackFailed`，队列继续处理后续记录。修正 Ping、Traceroute 和反向 DNS 分类，补齐诊断摘要 URL 脱敏。
- 公共头说明隐式共享 `noexcept` 写入遇到分配失败时的终止行为。

### 本次验证与交付范围

- 发布验收采用 release-shared 与 release-static 两树，验证实际安装、四组件 consumer、生命周期、shared 动态符号、首版 snapshot 参考和文档。
- 追加 GCC/Clang 完整本地测试树、libcurl consistency all+ext 与 HTTP/3 服务端验收。网络路径夹具使用独立主机名，避免 NativeShared DNS 覆盖在端口复用时干扰其他数据行。consistency 依赖锁补充提供 `free_tcp_port` 的 AnyIO 插件。
- 本次 sanitizer、ASan、UBSan、LSan、TSan、UCE nightly 和两个显式 opt-in 外网 smoke 均未运行。
- 真实结果、依赖环境和资产校验随发布材料提供，验收条件见[2.3.0 发布合同](docs/dev/release/2.3.0-release-contract.md)。

<a id="2.2.1-release"></a>
## [2.2.1]

2.2.1 是 2.2 兼容线首个 patch 候选，只承载诊断档位与日志关联改动。`v2.2.0` 只有 tag、本地构建与消费验证，没有正式发布资产，因此本条目吸收 `v2.2.0` tag 之后的诊断默认输出调整；一旦 2.2.0 或 2.2.1 正式分发，同类默认输出改变须进入下一 minor。**本条目不是 tag、Release 或正式验收通过证明。**

### 版本与交付

- `PROJECT_VERSION=2.2.1`；两个运行库使用 `SOVERSION 2.2` / `VERSION 2.2.1`，实体为 `libQCurl.so.2.2.1` 和 `libQCurlOtherExtras.so.2.2.1`，SONAME 不变，不提供 `.so.2.1` / `.so.2` 兼容链接。
- 安装包继续使用 `SameMinorVersion`，consumer 仍可请求最低 `2.2.0`；使用 `RedactedUrl` 的下游应提高到 `2.2.1`。Arch 完整开发包为 `qcurl 2.2.1-1`。
- 唯一当前 authority 为 [2.2.1 发布合同](docs/dev/release/2.2.1-release-contract.md)，候选使用 `--abi-mode current`，first/latest 指向已核对的 `v2.2.0` 首版参考；`snapshot` 只属于 2.2.0 首版。

### 新增能力：私密 URL 诊断档位

- Core 公共枚举 `QCNetworkDiagnosticQueryPolicy` 增加 opt-in `RedactedUrl`：初始与重定向 URL 统一显示 `[REDACTED URL]`，trace 文本/头与内建 middleware 错误自由文本只输出固定标记；保留类型、可靠关联 ID、HTTP 状态和传输统计。
- 不改变传输字节、cache key、`operator==`、raw accessor 和错误回调收到的原始文本；默认档位仍是 `Redacted`，`Full` 语义不变。
- 完成日志改用活动 transfer record 的数值 token 关联，不再输出 QObject，避免应用设置的 `objectName()` 经调试输出泄漏。
- 内建 middleware 错误日志始终输出 `NetworkError` 数值分类与 HTTP 状态，即使失败未进入网络 attempt；错误回调前快照日志字段，回调销毁 manager/reply 仍能收到原始错误文本。

### 行为与源码边界

- 既有日志文本变化：middleware 错误行改为 `error=<int> status=<int> <脱敏文本>`，完成日志改为 `Transfer token: …`；依赖旧格式的日志解析须同步调整。
- 新增枚举取值使无 `default` 的穷举 `switch` 在 `-Werror=switch` 下升级后编译失败，需要时补 `default` 分支。
- 不承诺降级组合：新客户端配合旧 `2.2.0` 库时 `RedactedUrl` 退化为 `Redacted`，私密地址仍可能进入日志。

### 发布证据边界

- 各提交只记录本机 Debug/shared 构建与定向用例；本条目不是发布资格证明。
- `v2.2.0` 首版参考须先由该 tag 的 release-shared 捕获并核对，否则 2.2.1 的 `current` 比较因参考缺失而阻断 final。
- 正式资格仍要求 clean C1 的 fresh 五树 full/final、独立 verifier、最低依赖实测和真实资产回验；本条目不记录 PASS。

<a id="2.2.0-release"></a>
## [2.2.0]

2.2.0 将 `v2.1.1` tag 之后的请求策略、传输生命周期和接收空闲超时作为新兼容线交付。**跨 2.1 → 2.2 不保证源码、ABI、安装消费或公开行为兼容，下游须核对迁移并重建。** 本条目不是 tag、Release 或正式验收通过证明。

### 版本与交付

- `PROJECT_VERSION=2.2.0`；两个运行库使用 `SOVERSION 2.2` / `VERSION 2.2.0`，实体为 `libQCurl.so.2.2.0` 和 `libQCurlOtherExtras.so.2.2.0`，不提供 `.so.2.1` / `.so.2` 兼容链接。
- 安装包继续使用 `SameMinorVersion`，consumer 请求最低 `2.2.0`；Arch 完整开发包为 `qcurl 2.2.0-1`。四逻辑组件、三物理库及 Qt 6.10.3 / libcurl 8.14.1 下限保持不变。
- 唯一 authority 是本线正式合同 [2.2.1 发布合同](docs/dev/release/2.2.1-release-contract.md)。首版使用 `snapshot` 捕获参考及独立 round-trip，不以 2.1 first/latest 作为本线历史输入。

### 新增能力：接收空闲超时

- Core 增加可选 `QCNetworkTimeoutConfig::receiveIdleTimeout()` / `setReceiveIdleTimeout()`，
  以及 reply 最终来源查询 `isReceiveIdleTimeout()`；连接后等待首字节和每次真实接收活动
  使用完整时限，保持显式 total/low-speed 的独立语义。
- 默认、空值和零禁用；负值及超过 2,147,483,647ms 的值发送前拒绝。共同配置首错在
  connect、total 之后检查 receive-idle，Blocking 仅拒绝生效正值且不发送请求。
- TestSupport capture 增加可选毫秒值查询/设置，保留原始配置意图。mock 接收等待可触发
  高层 timeout，但没有原生完成结果时诊断码仍为 0；重试或缓存回退成功不保留失败来源。
- 修复使用 libcurl CMake 配置包构建 shared 库时，将具体 `CURL::libcurl_shared` target
  泄漏到安装导出的问题；运行库依赖仍由原生链接记录，static 的显式依赖保持不变。

使用边界见[接收空闲配置](docs/user/configuration.md#接收空闲超时)。该能力默认关闭，独立于 connect/total/low-speed；新增接口本身不作为已完成 ABI 分析的证明。

### 请求策略与行为变化

Core async 与 Blocking Extras 共用内部请求策略，保持两个执行器和既有 public API。以下同时包含既有合同缺陷修复与有意的默认/失败语义变化；整体随 2.2 新线发布，不宣称 2.1 patch 兼容。

| 可观察变化 | 分类与依据 |
| --- | --- |
| Blocking 无代理/None 不再继承环境代理 | 修复违反既有用户配置及 2.0 以来默认直连合同的缺陷。 |
| Blocking 在 libcurl 8.14.1 下正确使用 HTTPS proxy，移除 enum 宏探测的 HTTP 回退 | 修复违反显式 HTTPS 类型含义的缺陷；旧实现真实线路发送明文，修复后发送 TLS ClientHello。 |
| 显式代理清空 `no_proxy`/`NO_PROXY`；HTTP/HTTPS 代理凭据使用 ANY 挑战协商 | 明确并改变原实现的路由/认证默认；先前正文没有完整承诺，不能据此宣称同线兼容。SOCKS 不据 HTTP 测试外推。 |
| 无效显式代理、负超时及超出原生类型范围的生效数值在发送前拒绝；纯值首错固定 | 收紧原先忽略/截断/延迟失败的行为。零 timeout 沿用 native 默认；如果此前合法调用依赖这些结果，须进入新版本线。 |
| 生效共同 redirect/Referer/encoding/限速/UNRESTRICTED_AUTH 设置失败由 warning 继续改为终止 | 有意改变失败语义，保留 HTTP/3 明确允许的降级；不可仅凭 ABI 无变化认定 patch 兼容。 |
| Blocking 隐式 HTTP 版本不再强制 HTTP/1.1；async 空 CA 不再扫描系统路径 | 有意改变协商/信任源默认，改为 libcurl/backend 默认；默认链/主机名验证保持开启，显式设置保持意图。 |
| 关闭重定向时不校验/设置 redirect-only 字段；raw header 含空值覆盖；敏感集合含 Set-Cookie | 生效性与授权条件集中；Set-Cookie/Proxy-Authorization 分类不构成通用敏感头过滤承诺。 |
| middleware 后非法快照不能被 cache/mock 命中掩盖；Blocking backing 覆盖 easy cleanup | 执行一致性与借用寿命修复，保留异步返回后单终态和调用线程合同。 |

### 生命周期与内部实现

- HTTP admission 使用 token 与 detached handle 管理传输所有权；transfer record 在 detach 前保活 easy handle、callback target 和 backing storage，避免取消、重入或 reply 销毁提前释放原生借用。
- Share/Cookie 状态和退出规则集中管理，TLS 配置独立封装；reply 按配置、生命周期、响应、body、flow、retry/cache 等职责编排，保持单次终态通知和调用线程合同。
- Blocking backing storage 保活到 easy cleanup 完成后，清理阶段仍可安全读取请求借用的数据。

正式行为见[用户配置](docs/user/configuration.md)，调用方调整见[迁移到 2.2](docs/user/migration-2.2.md)，内部边界见[binding 合同](docs/dev/architecture/libcurl-binding-contract.md#共同请求策略)。

### 发布证据边界

- 正式资格仍要求 clean C1 的 fresh 五树 full/final、独立 verifier、最低依赖实测和真实资产回验；本条目不记录 PASS。
- 首版 round-trip 成功只表示 `REFERENCE_VALIDATED` / `patchCompatibility=false`。后续 2.2 patch 才使用 `current` 比较本线首版及最近正式 patch 的源码、两库 ABI、旧二进制和公开行为。

<a id="2.1.1-release"></a>
## [2.1.1]

以下保留 2.1.1 tag 对应的候选说明；tag 存在不等于正式发布资产或验收已经完成。本线首版参考为 `v2.1.0`，以下“本候选”均指历史 2.1.1，不定义当前 2.2.0 的发布输入。历史资格以[2.1 合同](docs/dev/release/2.1.1-release-contract.md)及当时真实机器证据为准。

### 版本与交付

- `PROJECT_VERSION=2.1.1`；两个运行库使用 `SOVERSION 2.1` / `VERSION 2.1.1`，实体为 `libQCurl.so.2.1.1` 和 `libQCurlOtherExtras.so.2.1.1`，不改变本线 SONAME。
- Arch 本地完整包为 `qcurl 2.1.1-1`；`pkgver` 在 `prepare()` 阶段与 CMake 项目版本强制一致，包内检查覆盖 SONAME、符号链接、TestSupport 静态库和解包后的四组件 consumer。
- 本候选用 `current` 与指向 v2.1.0 首版参考的 first/latest 兼容证据；`snapshot` 只属于 2.1.0 首版，不能用于绕过 patch 比较。

### Breaking changes（相对 v2.1.0 tag）

- 内建日志与 trace 默认不再逐 key 显示非敏感 query 值，改为整段 `?[REDACTED]`；需要查看调用方初始 query 的调用方须显式设置为 `Full`。userinfo、fragment、敏感头、重定向目标和自由文本仍按原规则隐藏，策略随 reply 快照。

### 新增能力

- 请求级诊断 query 策略：新增 Core 公共头 `QCNetworkDiagnosticQueryPolicy.h`，默认隐藏 query，`Full` 只解开已确认的 caller 初始目标 query；策略不参与 `operator==`、缓存 key 和传输，raw accessor 不变。
- libcurl trace 收敛为 transfer-owned 有界流：按逻辑行累积后脱敏，单行最多 4,096 原始字节、单条输出最多 4,096 个 UTF-16 单元；超限、畸形分隔符和无法判界的续段一律 fail-closed 丢弃并输出固定标记。
- lib-ids 装饰核对：只接受与 `CURLINFO_XFER_ID` / `CONN_ID` 逐字段一致的非负 ID；caller 与 internal handle 分槽，internal 目标始终 `Redacted`，共享 12,288 字节原始预算。
- public-api 增加安装后 trace consumer：同一 manager 并发 h1/h2，覆盖 lib-ids on/off 四组，并核对实际加载的 QCurl/libcurl 来自安装 stage。

### 缺陷修复

- 修复 trace 把 callback 分块边界当作行边界、可拼出跨分块未脱敏头与 URL 的问题；Cookie/认证 TEXT 续段与缩进续行进入统一分类器，敏感头名缺合法分隔符时不再回退为普通文本。
- 修复 lib-ids 开启时 `[transfer-conn]` 装饰混入正文、无法用一条消息证明 trace 与实际传输对应的问题。

### 发布证据

- 各提交只记录当时的本机 Debug 构建与定向用例；2.1.1 的发布资格仍须由 clean C1 的 fresh full/final、独立 verify 和真实资产回验推导，本条目不记录 PASS。
- 后续 patch 使用 `current` 比较 v2.1.0 参考与候选，分别验证旧源码、旧二进制和公开行为；ABI 完整/残余分析固定比较两侧真实 ELF，snapshot 仍为必需归档与语义校验输入。

<a id="2.1.0-release"></a>
## [2.1.0]

2.1.0 建立 2.1 版本线并已创建 `v2.1.0` tag，但没有正式发布资产。以下条目以 `v2.0.0` 公共头、安装面与行为差异为依据，保留当时的政策、破坏性变更和首版参考口径。

### 版本与兼容政策

- 从 2.1.0 起，`major.minor` 是兼容版本线；同线后续 patch 保证全部已发布 Public 组件的源码、受支持 shared ABI、安装消费与公开行为向后兼容，包括 Preview。跨 minor 不保证兼容；这是自定义版本政策，不是 SemVer minor 兼容承诺。
- 两个运行库使用 `SOVERSION 2.1` / `VERSION 2.1.0`，包规则改为 `SameMinorVersion`。不提供历史 `.so.2` 兼容链接；从 2.0 升级须修改受影响源码并重建下游。
- 保留四个逻辑组件和三个物理库：Blocking 仍是实现内嵌 Core 的 INTERFACE target，Other Extras 独立，TestSupport 静态交付。首次 shared ABI 支持范围为 Linux x86_64 GCC/libstdc++ C++17、Release、未插桩、完整默认功能及匹配的依赖/ABI 配置，详见[长期政策](docs/dev/release/versioning-and-compatibility.md)。

### Breaking changes

- libcurl 最低版本从 `v2.0.0` 的 **7.85.0 提高至 8.14.1**，构建头、链接库与运行库统一执行；Qt 最低版本保持 6.10.3。运行库版本号不能替代 HTTP/3/QUIC 和 WebSocket 的实际能力检查。
- 删除 `ShareHandleConfig::shareDnsCache()` / `setShareDnsCache()`；显式 share 只控制 manager 的 Cookie/SSL session store。DNS/连接资源由 CURLM 传输域管理，不提供旧 share-DNS 兼容路径。
- 解析覆盖提升为普通 Core API，使用严格、原子校验的 `host:port:IPv4` 列表和 Qt ACE 主机规范化。曾使用内部高级路径开关的调用方须处理 `setResolveOverride()` 从链式 request 引用改为 `QCNetworkConfigUpdateResult`；无效列表保留旧状态。
- 新默认 `Isolated` 按完整有效解析覆盖隔离异步 DNS/连接资源；显式 `NativeShared` 才选择同线程原生共享域。空列表不清缓存、不重置策略，Blocking 不提供跨调用缓存。连接限额和缓存容量按每个 CURLM 应用，同线程合计可超过单域值，不能继续视作线程总配额。

### 新增能力

- RetryPolicy 增加累计计划等待与总耗时预算；非负可选值、默认不限，在决定下一次重试时检查，保留正在执行的传输和已有错误/输出。Reply 增加重试次数、累计计划等待，以及不依赖自动重试开启状态的 `retryAfterDelay()` 查询。
- 提供从当前工作区构建的 Arch Linux 完整开发包，覆盖四组件安装、最终归档检查与独立安装 consumer；本地产包不自动建立正式发布资格。

### 缺陷修复

- 原生终态保留 `CURLINFO_RESPONSE_CODE`，不把代理 CONNECT 的拒绝状态冒充目标响应；未收到目标响应时为 0。缓存命中正确恢复缓存元数据中的 HTTP 状态。
- 中间件注销立即使当前注册失效，已开始请求跳过尚未执行阶段；同地址重注册只参与新请求。处理回调中删除 manager、reply、job 的重入，以及下载设备写入中的取消/销毁，避免继续使用过期借用。
- WebSocket pool 在完成 future 前提交连接、容量和 lease 状态；清池先移除旧索引再通知，允许 owner-thread 同步 continuation 查询、再 acquire、clear 或销毁 pool，迟到通知不会复活旧 lease。
- 子项目构建的生成头与安装路径使用自身 build/source 边界；正式安装 consumer 与测试伴随库使用独立构建验证，避免把测试目标或顶层路径泄漏给下游。

### 发布证据

- 2.1 唯一 authority 是该线正式合同。首版 full/final 使用 `snapshot` 捕获两库 ABI、完整安装头、tuple 和四组件预编译 consumer，独立 round-trip 结果为 `REFERENCE_VALIDATED` / `patchCompatibility=false`，不能标成真实 patch 升级 PASS。后续 patch 使用 `current` 比较本线首版与最近正式 patch，并分别验证旧源码、旧二进制和公开行为。ABI 完整/残余分析固定比较两侧真实 ELF，避免 XML snapshot 对纯类方法/虚表变化的漏报；snapshot 仍为必需归档与语义校验输入。
- 延续五树产品资格；TSan 在 2.1 为独立非阻断诊断，缺少执行写 NOT_RUN，ASan/UBSan/LSan 和普通线程/生命周期验证仍为必需。文档、工具或局部测试结果不替代 clean C1 的 fresh final、独立 verifier 或实际资产回验。

具体调整与调用方义务见[迁移到 2.1](docs/user/migration-2.1.md)。

<a id="2.0.0"></a>
## [2.0.0]

以下为保留的 2.0 历史说明；其中 2.x 源码、ABI 非稳定及当时 gate 模式不适用于 2.1 新线。

本条目是 QCurl 2.0.0 的冻结发布说明。发布资格、tag、远端 Release 和资产状态以[正式发布合同](docs/dev/release/2.0.0-hard-break-release-contract.md)及其机器证据为准；本条目本身不构成 readiness 或发布证明。

### Core 与包交付

- 当前版本为 `2.0.0`，shared 库使用 `SOVERSION 2` / `libQCurl.so.2.0.0`。Core 在 2.x 内保证源码兼容，但 ABI 非稳定，下游每次更新都必须重新编译和链接。
- 保留 Core、Blocking Extras、Other Extras、Test Support 四个逻辑消费面，物理产物收敛为 Core、Other Extras 与静态 Test Support 三个库。Blocking Extras 的实现和符号并入 Core，显式 `QCurl::BlockingExtras` 变为 INTERFACE target，只需额外安装 `BlockingExtrasDevelopment`。
- Other Extras 仍独立编译；Diagnostics、WebSocket 为 Preview，Middleware Extras 为 Stable。Test Support 仅供开发，以上均不自动成为默认 Core。
- shared/static 安装与隔离 consumer 证据改由 `BUILD_TESTING=OFF` producer 产生；static 与测试开启的组合在 configure 时以 `QCURL_STATIC_TESTING_UNSUPPORTED：静态构建不支持测试` 拒绝。

### Breaking changes

- 相对 v1 有意打破源码与 ABI，不提供 alias、wrapper、shim、兼容开关或迁移窗口。2.0 不生成稳定 ABI baseline，动态符号 allowlist 只防止实现符号泄漏。
- `QCNetworkRequest(const QUrl &)` 改为 explicit，依赖隐式转换的调用须显式构造请求。
- 缓存策略移除有损 QMap overload，改用有序 raw headers，保留重复字段；缓存读取改为包含 method、规范化 URL、Vary 请求头和认证分区的结构化 key，清理返回结构化结果。
- 未配置代理或显式选择 None 时禁止继承环境代理；需要代理的程序须显式设置配置。合法自定义 HTTP method token 按原字节发送，请求头按大小写无关字段名替换。
- 协议限制改用 `QCNetworkProtocols` flags；HTTP 头名和 content encoding 提供命名常量，仍允许自定义字符串。
- 可失败的重定向/传输配置、RetryPolicy、连接池配置、logger 与 WebSocket 命令返回显式接受结果；无效输入拒绝且不修改旧状态。RetryPolicy 使用 validated factory，自动重试默认关闭，非 GET/HEAD 需要显式幂等键策略。
- logger 注入改为 opaque `QCNetworkLoggerHandle`；manager 和已创建 reply 分别保留快照。文件配置/日志写入返回 `QCNetworkLogResult`，不得忽略部分失败。
- cookie 异步操作只通过每次调用的 QFuture 返回结果，不再并行发出结果信号。`QCCookie` 是 v1 已有的 Core 值模型，不是本次新增迁移。
- WebSocket pool 的 acquire/preWarm 使用逐调用 QFuture；租借以纯值 LeaseId 表达，owner thread 临时 resolve，归还返回 LeaseResult；clearPool/setConfig 返回可检查的 bool 和可选错误输出，失败不改变池状态。

### 调度与传输

- lane 配置、调度通知、同步启动前取消及 Pending 的 defer/undefer/优先级控制统一经 manager；命令返回 `SchedulerCommandResult`，拒绝无副作用，借用 reply 与值快照的生命周期明确区分。
- scheduler 实现私有化，旧公开实现类型/配置统计类型、quantum、可配置 default lane、UnknownLaneMode 和旧带宽开关退出；按单一启动权重轮转。
- admission core 统一管理队列，修正 busy lane 删除、policy 重入、重复取消计数与极端权重算术；保留启动票据和原 multi 生命周期。admissionByteBudget 只延迟新请求启动，不提供 manager 聚合限速。
- 修正流式消费后透明重试与下载输出回滚边界，续传成功要求 identity 表示与完整长度一致。手动 libcurl 关闭由应用级 QCurlRuntime 协调，不支持动态卸载。
- 补充 WebSocket pool 四类公共信号及 acquire/release/clearPool 的同步重入覆盖，以及匹配、延迟、错误、缺失 Pong 和连接断开的本地 keepalive 用例；测试存在不等于当前候选已执行通过。

### 发布与证据边界

- release manifest 绑定唯一正式发布合同，而不是可变任务进度或历史审查；使用五棵显式 producer 树、full/final 验收和 `abiMode=none`。本次 2.0.0 的 TSan 为独立非阻断诊断，不计入 final 必需证据；ASan/UBSan/LSan 及线程安全合同不放宽，未取得 TSan 证据不宣称通过。操作命令只在[发布流程](docs/dev/release/release-procedure.md)维护。
- tag、GitHub Release、assets/checksums 不由本条目或本地 PASS 自动创建。SBOM、签名与 provenance 尚不是已交付能力。
- 稳定 ABI 合同与首份 baseline 为[Deferred 项目](docs/dev/release/stable-abi-contract-and-baseline.md)，不属于 2.0 发布阻断项。

调用方逐项升级见[迁移指南](docs/user/migration-2.0.md)，精确组件范围见[正式发布合同](docs/dev/release/2.0.0-hard-break-release-contract.md)。

## [1.0.0] - 2026-06-24

v1.0.0 已发布，是历史 Core ABI 基线；完整发布记录从[历史索引](docs/dev/archive/README.md)查阅。后续 2.0 hard-break 不提供 v1 兼容层。
