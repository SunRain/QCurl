# 发布操作

当前发布依据为 [2.3.0 发布合同](2.3.0-release-contract.md)。维护者选择 `release-shared` 和 `release-static` 两树验收，使用 `--tier release`。本轮不运行 sanitizer、ASan、UBSan、LSan 或 TSan。命令从仓库根目录执行。

## 准备候选

同步 CMake 版本、Arch 元数据、Doxygen 版本、CHANGELOG、迁移说明及 consumer 请求版本。形成干净提交，确认递归子模块 checkout 与 gitlink 一致。发布授权与目标仓库应明确。

两树使用真实 Qt 6.10.3 与 libcurl 8.14.1 独立前缀。SDK 可预先构建在本地忽略目录，设置路径时核对实际库版本。最低依赖和编译器要求见正式合同。

## 配置和构建

```bash
set -euo pipefail
: "${QT_MIN_PREFIX:?设置 Qt 6.10.3 安装前缀}"
: "${CURL_MIN_PREFIX:?设置 libcurl 8.14.1 安装前缀}"
B=build-v2.3.0-final
test ! -e "$B"
common=(
  -G Ninja -DCMAKE_INSTALL_LIBDIR=lib
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++
  -DBUILD_EXAMPLES=OFF -DBUILD_BENCHMARKS=OFF -DBUILD_TESTING=OFF
  -DQCURL_BUILD_LIBCURL_CONSISTENCY=OFF
  -DQCURL_FORCE_DISABLE_WEBSOCKET_SUPPORT=OFF
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  "-DCMAKE_PREFIX_PATH=$QT_MIN_PREFIX;$CURL_MIN_PREFIX"
  "-DCURL_ROOT=$CURL_MIN_PREFIX"
)
cmake -S . -B "$B/release-shared" "${common[@]}" \
  '-DCMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG -g' -DQCURL_BUILD_SHARED_LIBS=ON
cmake -S . -B "$B/release-static" "${common[@]}" -DQCURL_BUILD_SHARED_LIBS=OFF
for tree in release-shared release-static; do
  cmake --build "$B/$tree" --parallel 6
done
```

核对两树的 CMakeCache、Qt/libcurl 路径和实际 consumer loader。shared 的 DWARF 与交付 ELF 对应。两树 `BUILD_TESTING=OFF`，验证由安装 consumer 和生命周期程序完成。

## 两树验收与参考

```bash
gate=(python3 scripts/run_release_gate.py
  --tier release --stage final --abi-mode snapshot
  --authority docs/dev/release/2.3.0-release-contract.md
  --release-shared-build-dir "$B/release-shared"
  --release-static-build-dir "$B/release-static"
  --jobs 6
  --manifest "$B/release-shared/release/qa-manifest.json"
)
LC_ALL=C "${gate[@]}"
LC_ALL=C "${gate[@]}" --verify-manifest
python3 scripts/check_release_contract.py
```

`release` 包含完整安装、四组件消费、生命周期、动态符号、首版参考捕获与 round-trip、元数据和 Doxygen。所有步骤使用明确的 producer，独立 verifier 核对候选、命令、依赖及实际文件。

2.3.0 的首版参考分类为 `REFERENCE_VALIDATED`、`patchCompatibility=false`。后续 2.3 patch 改用 `current` 并提供本线 first/latest 参考。兼容工具详见 [ABI 参考操作](stable-abi-contract-and-baseline.md)。

`full` 仍提供五树开发验收。2.3.0 的发布 manifest 使用 `release` 两树，普通 GCC/Clang 测试和专题验收单独归档。

## 追加测试验收

按[构建与测试](../build-and-test.md)配置独立的 GCC、Clang shared 测试树，启用 WebSocket 和固定 bundled curl。准备 httpbin、Node/WebSocket 及锁定 Python 依赖。通过 `scripts/ctest_strict.py` 显式选择完整本地集合，记录注册和选中测试，要求零跳过。两个 opt-in 外网 smoke 排除在本地集合外。`qcurl_uce_infrastructure` 中的 sanitizer runner 单测也不执行，其余 UCE 基础设施单测单独运行并记录命令。

在 GCC 测试树准备支持 QUIC 的 nghttpx，按 [consistency 说明](../../../tests/libcurl_consistency/README.md)执行 `run_gate.py --suite all --with-ext` 并设置 `QCURL_REQUIRE_HTTP3=1`。清除环境代理对本地代理用例的干扰。保存 execution plan、JUnit、summary、preflight、运行依赖及 HTTP/3 原生/QCurl 响应证据，核对协议和正文一致。

两类测试的候选提交、实际依赖及结果随验证包提供。sanitizer、UCE nightly 和外网 smoke 在发布说明中列为未运行。

## 打包和回验

```bash
cpack --config "$B/release-shared/CPackConfig.cmake" -G TGZ -B "$B/packages/shared"
cpack --config "$B/release-static/CPackConfig.cmake" -G TGZ -B "$B/packages/static"
```

为 shared/static 包使用明确的不同资产名称。对最终归档分别解包，检查完整四组件、SONAME/符号链接及独立 consumer。源码归档由发布提交和固定子模块生成，包含构建所需的源码。另打包 Doxygen HTML、compatibility-reference 和本次验收记录。

只对真实文件计算 SHA256SUMS，并执行 `sha256sum --check`。发布资产至少包含 shared/static TGZ、源码、API 文档、compatibility-reference、验证记录与校验清单。Arch 完整包可按[打包说明](../../user/archlinux-packaging.md)单独生成和验证。

## 发布

核对目标仓库、release commit、发布说明和资产清单，创建 annotated `v2.3.0` tag，推送提交和 tag。用 CHANGELOG 及本次验证范围创建 Release，上传实际资产。下载所有资产回验 SHA256SUMS，并确认 tag 指向已验收提交。

最终交付说明实际依赖环境和两树结果，列明未运行的测试。远端授权或认证缺失时，保留已完成的本地候选和资产，单独报告远端发布状态。
