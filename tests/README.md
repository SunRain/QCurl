# QCurl 测试套件

本目录维护测试代码、测试资产与证据映射。长期运行命令统一维护在 `docs/dev/build-and-test.md`；本文只做目录导航、证据类型和关键入口说明。

## 目录结构

- `tests/qcurl/`：QCurl QtTest、httpbin 启停脚本、WebSocket evidence server、TLS fixtures 和本地测试数据。
- `tests/libcurl_consistency/`：QCurl 与 libcurl 的外部可观测一致性测试，入口是 `run_gate.py`。
- `tests/public_api/`：public/install surface guardrails，包括逐头 self-compile、surface manifest、staging install、export contract 和 isolated consumer smoke。
- `tests/coverage-map.yaml`：按 QCurl surface 记录代表 gate、证据类型和测试入口。

## 证据类型

- `contract`：强合同。失败表示被覆盖的产品或安装面合同不成立。
- `regression`：历史缺陷或边界回归。失败应阻断对应 gate。
- `smoke`：粗粒度健康检查。它不能替代强合同证据。
- `diagnostic`：定位辅助。默认不作为发布合同证明。

维护者需要判断“某个 API 或行为由哪些测试证明”时，先查 `tests/coverage-map.yaml`，再进入对应 CTest、pytest 或 public API gate。

## LABELS 与 skip 口径

本仓库的门禁原则是 **未执行 = 无证据 = 必须失败**。除显式 opt-in 的 `external_*` 集合外，QtTest 目标一旦被选中执行，就不应通过 `QSKIP` 逃避证据。

关键分层：

| 标签 / 集合 | 作用 | 口径 |
| --- | --- | --- |
| `offline` | 默认离线 gate | skip=fail |
| `env` / `httpbin` | 依赖本地 httpbin 的集成证据 | suite preflight 先检查环境，缺前置即失败 |
| `local_port` / `node` / `websocket` | 本地端口、Node、WebSocket evidence server | suite preflight fail-closed |
| `capability` / `http2` | 能力前置用例 | 选中后必须真实执行 |
| `external_network` / `external_heavy` | 公网探测或大体量外部 smoke | 显式 opt-in，允许 QSKIP |

静态守卫：

- `scripts/check_qcurl_label_matrix.py` 校验 preflight 与 LABELS 的一致性。
- `scripts/check_skip_contract.py` 防止非 `external_*` 目标关闭 skip=fail。
- `tests/test_coverage_maps.py` 校验 coverage map 与 CMake / libcurl consistency gate policy 对齐。

`tst_QCNetworkDiagnosticsLocal` 的正向查询要求 localhost 可解析为回环地址。系统反向查询受本机 hosts/PTR 配置影响，验证超时内恰好一次完成及结果结构。成功结果须包含非数字名称，失败结果须包含诊断。名称与错误分类由 `reverseDnsLookupResult()` 的受控数据验证，CI 和 suite preflight 没有设置反向名称映射。

## TLS 证书：本地回归与公网 smoke

`tst_QCNetworkDiagnosticsLocal::testCheckSSLLocalFixture()` 是确定性产品回归：使用本地
TLS 服务和固定证书，覆盖可信有效证书、过期叶证书和未信任自签名证书。客户端只信任
夹具 CA，保持 `VerifyPeer`，失败必须报告对应的 `CertificateExpired` 或
`SelfSignedCertificate`，不能以任意握手失败、超时或空错误列表代替。测试结束后恢复
原有信任配置；该目标不依赖公网，选中后不允许跳过。

证书位于 `tests/qcurl/testdata/http2/diagnostics-*.crt`，复用仓内公开的测试密钥
`localhost.key`，仅用于测试。CA、有效叶证书和自签名证书的固定有效期为
2000-01-01 至 2100-01-01，过期叶证书为 2000-01-01 至 2001-01-01；叶证书均包含
`localhost` SAN，避免把主机名错误或 CA 过期误认成目标错误。

`tst_QCNetworkDiagnostics` 中的 badssl 检查仍属 `external_network` smoke，必须显式
设置 `QCURL_ALLOW_EXTERNAL_NETWORK=1`。公网换证、TLS 代理、出口阻断或超时导致的
`QSKIP` 只表示当前没有外部证据，不代表产品通过或失败，也不能替代上述本地回归。
本地回归通过不等于公网 smoke 已完成；二者分别报告。

## Public API 安装面门禁

Public API gate 覆盖：

- 每个安装头作为第一个 include 单独编译。
- public header 规则扫描。
- staging install 头集合、导出合同和 isolated consumer smoke。
- Blocking Extras / Test Support / Other Extras 的 opt-in install / consumer smoke 与 default Core 负向 consumer。

机器可读 public surface 真源是 `tests/public_api/surface_manifest.json`。当改动 public headers、`QCURL_INSTALL_HEADERS` 或 install/export 合同时，运行命令以 `docs/dev/build-and-test.md` 的 Public API 章节为准。

## libcurl_consistency

`tests/libcurl_consistency/run_gate.py` 是一致性测试唯一受支持的取证入口。它会统一处理 capabilities、pytest 规划、schema 校验、redaction 和 gate report。裸 `pytest` 只能用于本地诊断，不能单独作为通过证据。

持续维护规则见 [build-and-test](../docs/dev/build-and-test.md#maintenance-rules)；[旧状态板](../docs/dev/archive/topics/libcurl-consistency.md)仅作只读历史，不再作为更新或任务输出目标。

## 证据工件

常见工件类型：

- CTest / QtTest 终端输出。
- `build/libcurl_consistency/reports/gate_<suite>.json`。
- `build/libcurl_consistency/reports/junit_<suite>.xml`。
- `build/libcurl_consistency/reports/capabilities.json`。
- `curl/tests/http/gen/artifacts/<suite>/<case>/...`。
- `build/evidence/uce/<run-id>/manifest.json`、对应 tarball 与包外 archive envelope（当前 UCE acceptance 归档门禁；fresh 候选证据闭合前不视为旧门禁删除证明）。

## 命令 SSOT

日常构建、httpbin、QtTest、public API 与 libcurl consistency 命令见：

- `docs/dev/build-and-test.md`

候选发布命令见 [release procedure](../docs/dev/release/release-procedure.md)，UCE 启动与归档见 [UCE](../docs/dev/uce/README.md)。

测试门禁可证明边界和非证明边界见：

- [日常测试判据](../docs/dev/build-and-test.md#判据与证据)与 [UCE 证据边界](../docs/dev/uce/README.md#5-可证与不可证边界)。
