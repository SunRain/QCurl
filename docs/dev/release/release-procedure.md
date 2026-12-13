# 发布操作

当前发布依据为 [2.4.0 发布合同](2.4.0-release-contract.md)。未来正式发布使用五棵物理独立 producer 树和 `--tier full --stage final`，不能用两树 `--tier release` 的包与参考检查替代完整发布资格。命令从仓库根目录执行。

**本页是未来正式发布的操作要求，不是本轮开发整改的执行清单。** 本轮不捕获正式 ABI snapshot、不执行 round-trip，也不发布 tag、Release 或资产；正式发布另行授权，并在候选冻结后执行下述步骤。snapshot / round-trip 仍是首版正式发布要求，不得用本轮开发验收替代。两条流程均不因文档存在而自动获得“已通过”状态。

本轮开发整改不执行 sanitizer 或 UCE nightly，不等于未来正式发布豁免这些证据。正式五树验收仍要求 ASan/UBSan/LSan、GCC/Clang 测试与 UCE nightly；TSan 是独立非阻断诊断，不属于五树必需集合，未运行须如实记为 NOT_RUN。

## 准备候选

同步 CMake 版本、Arch 元数据、Doxygen 版本、CHANGELOG、迁移说明及 consumer 请求版本。形成干净提交，确认递归子模块 checkout 与 gitlink 一致。发布授权与目标仓库应明确。

两棵 OFF 发布树使用真实 Qt 6.10.3 与 libcurl 8.14.1 独立前缀；三棵 ON 测试树使用同一 Qt 前缀和固定 bundled curl，不能冒充最低 libcurl 的运行证据。SDK 可预先构建在本地忽略目录，设置路径时核对实际库版本。最低依赖和编译器要求见正式合同。

| tree ID | 配置 | 正式验收职责 |
| --- | --- | --- |
| `release-shared` | GCC、Release、shared、`BUILD_TESTING=OFF` | 完整安装、四组件 consumer、生命周期、动态符号、ABI 参考、元数据与 Doxygen |
| `release-static` | GCC、Release、static、`BUILD_TESTING=OFF` | 完整安装、四组件 consumer 与生命周期 |
| `test-shared-gcc` | GCC、Release、shared、`BUILD_TESTING=ON` | 严格 QtTest、完整 CTest、public-api、libcurl consistency、能力检查与 UCE nightly |
| `test-shared-clang` | Clang、Release、shared、`BUILD_TESTING=ON` | 交叉编译器完整 CTest 与 public-api |
| `asan-ubsan-lsan` | Clang、RelWithDebInfo、shared、`BUILD_TESTING=ON` | 独立 ASan/UBSan/LSan 检测及完整失败退出、泄漏证据 |

五树目录不得共用物理路径或复用其他候选的产物。准备 httpbin、Node/WebSocket、锁定 Python 依赖、strace 及支持 QUIC 的 nghttpx，入口见[构建与测试](../build-and-test.md)、[UCE 启动前提](../uce/README.md#启动前提与命令)和[consistency 说明](../../../tests/libcurl_consistency/README.md)。缺少正式必需环境时保留未完成状态，不删减选中步骤。

## 配置和构建

```bash
set -euo pipefail
: "${QT_MIN_PREFIX:?设置 Qt 6.10.3 安装前缀}"
: "${CURL_MIN_PREFIX:?设置 libcurl 8.14.1 安装前缀}"
B=build-v2.4.0-final
test ! -e "$B"
release_common=(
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
cmake -S . -B "$B/release-shared" "${release_common[@]}" \
  '-DCMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG -g' -DQCURL_BUILD_SHARED_LIBS=ON
cmake -S . -B "$B/release-static" "${release_common[@]}" -DQCURL_BUILD_SHARED_LIBS=OFF

test_common=(
  -G Ninja -DCMAKE_INSTALL_LIBDIR=lib
  -DBUILD_EXAMPLES=OFF -DBUILD_BENCHMARKS=OFF -DBUILD_TESTING=ON
  -DQCURL_BUILD_SHARED_LIBS=ON -DQCURL_BUILD_LIBCURL_CONSISTENCY=ON
  -DQCURL_FORCE_DISABLE_WEBSOCKET_SUPPORT=OFF
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  "-DCMAKE_PREFIX_PATH=$QT_MIN_PREFIX"
  "-DQt6_DIR=$QT_MIN_PREFIX/lib/cmake/Qt6"
)
cmake -S . -B "$B/test-shared-gcc" "${test_common[@]}" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++
cmake -S . -B "$B/test-shared-clang" "${test_common[@]}" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
sanitizer_flags='-fsanitize=address,undefined,leak -fno-omit-frame-pointer'
cmake -S . -B "$B/asan-ubsan-lsan" "${test_common[@]}" \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DQCURL_SANITIZER_PROFILE=asan-ubsan-lsan \
  "-DCMAKE_C_FLAGS=$sanitizer_flags" "-DCMAKE_CXX_FLAGS=$sanitizer_flags" \
  "-DCMAKE_EXE_LINKER_FLAGS=$sanitizer_flags" "-DCMAKE_SHARED_LINKER_FLAGS=$sanitizer_flags"
for tree in release-shared release-static test-shared-gcc test-shared-clang; do
  cmake --build "$B/$tree" --parallel 6
done
```

核对五树的 CMakeCache、编译器、Qt/libcurl 路径和功能开关。`release-shared` 的 DWARF 必须与交付 ELF 对应，两棵 OFF 树由安装 consumer 和生命周期程序验证，不运行 CTest。第五棵树必须先配置，以便 gate 校验其 Clang/shared/ON/profile 能力；正式 gate 中的 sanitizer runner 再按既有 profile 配置、构建并执行检测，不能仅凭配置成功声称检测通过。

## 五树验收与参考

在同一 shell 中继承已准备的本地服务环境，并确认 HTTP/3 客户端与服务端能力。以下命令会执行完整正式验收，包括 sanitizer、UCE nightly、ABI snapshot 与 round-trip；**本轮开发整改不得执行此块**。

```bash
gate=(python3 scripts/run_release_gate.py
  --tier full --stage final --abi-mode snapshot
  --authority docs/dev/release/2.4.0-release-contract.md
  --release-shared-build-dir "$B/release-shared"
  --release-static-build-dir "$B/release-static"
  --test-shared-gcc-build-dir "$B/test-shared-gcc"
  --test-shared-clang-build-dir "$B/test-shared-clang"
  --asan-ubsan-lsan-build-dir "$B/asan-ubsan-lsan"
  --jobs 6
  --manifest "$B/release-shared/release/qa-manifest.json"
)
LC_ALL=C QCURL_LC_EXT=1 QCURL_REQUIRE_HTTP3=1 "${gate[@]}"
LC_ALL=C QCURL_LC_EXT=1 QCURL_REQUIRE_HTTP3=1 "${gate[@]}" --verify-manifest
python3 scripts/check_release_contract.py
```

`full` 包含 shared/static 完整安装、四组件消费与生命周期、GCC/Clang 测试、public-api、libcurl consistency all+ext、动态符号、首版参考捕获与 round-trip、ASan/UBSan/LSan、能力检查、UCE nightly、元数据和 Doxygen。所有步骤使用明确的 producer，独立 verifier 核对候选、authority、命令、依赖、必需 gate/artifact 和实际文件。必需步骤未执行、失败、跳过或证据缺失都不能成为正式 PASS。

2.4.0 的首版参考通过独立 round-trip 后分类为 `REFERENCE_VALIDATED`、`patchCompatibility=false`，不能据此宣布与 2.3 ABI 兼容。后续 2.4 patch 改用 `current` 并提供本线 first/latest 参考。兼容工具详见 [ABI 参考操作](stable-abi-contract-and-baseline.md)。

工具仍保留两树 `--tier release`，其执行范围只含包、参考和文档等子集，不含完整 GCC/Clang 测试、sanitizer 与 UCE nightly。即使该子集通过，也不满足 2.4.0 的五树正式发布合同；不得将 2.3 的历史发布范围当作本线的默认豁免。

## 测试结果与证据核对

GCC/Clang shared 测试树保留 WebSocket 和固定 bundled curl，保存 CTest 注册与实际选中集合、退出码和 JUnit。严格 QtTest 与 UCE 的必需集合非空，失败、错误、跳过和 disabled 均不得当作通过；不能通过排除失败目标、sanitizer runner 单测或 required artifact 来改变正式集合。两个 opt-in 外网 smoke 不属于默认本地集合；显式执行时单独披露其环境和真实结果。

GCC 测试树的 consistency 由正式 gate 执行 `run_gate.py --suite all --with-ext`，继承 `QCURL_REQUIRE_HTTP3=1`。清除环境代理对本地代理用例的干扰。保存 execution plan、JUnit、summary、preflight、运行依赖及 HTTP/3 原生/QCurl 响应证据，核对协议和正文一致。

ASan/UBSan/LSan 报告须来自第五棵树的真实构建与执行，泄漏检测和失败退出保持启用；UCE nightly 须保留当前候选对应的完整归档与独立校验。普通线程、生命周期回归不可被 sanitizer 结果替代。TSan 独立诊断的 NOT_RUN 不阻断五树集合，但已确认的产品缺陷仍须处理。

五树的候选提交、authority、依赖与真实结果随验证包提供；任一必需项未运行时，应说明正式资格尚未完成，不能仅将其列入发布说明后继续宣布合格。候选或构建输入变化后重新取得匹配证据，不拼接旧候选的局部 PASS。

## 打包和回验

```bash
cpack --config "$B/release-shared/CPackConfig.cmake" -G TGZ -B "$B/packages/shared"
cpack --config "$B/release-static/CPackConfig.cmake" -G TGZ -B "$B/packages/static"
```

为 shared/static 包使用明确的不同资产名称。对最终归档分别解包，检查完整四组件、SONAME/符号链接及独立 consumer。源码归档由发布提交和固定子模块生成，包含构建所需的源码。另打包 Doxygen HTML、compatibility-reference 和本次验收记录。

只对真实文件计算 SHA256SUMS，并执行 `sha256sum --check`。发布资产至少包含 shared/static TGZ、源码、API 文档、compatibility-reference、验证记录与校验清单。Arch 完整包可按[打包说明](../../user/archlinux-packaging.md)单独生成和验证。

## 发布

另行取得发布授权后，核对目标仓库、release commit、发布说明和资产清单，创建新的 annotated `v2.4.0` tag，推送提交和 tag；不移动或重写历史 tag。用 CHANGELOG 及本次验证范围创建 Release，上传实际资产。下载所有资产回验 SHA256SUMS，并确认 peeled commit 指向已验收提交；annotated tag object 本身不是源码 commit。

最终交付说明实际依赖环境、五树 full/final 与独立 verifier 结果，列明独立诊断或 opt-in 项目的真实状态。远端授权或认证缺失时，保留已完成的本地候选和资产，单独报告远端发布状态。
