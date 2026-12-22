# Http3Demo

Http3Demo demonstrates QCurl HTTP/3 requests and protocol negotiation.
HTTP/3 is a Core capability when the runtime libcurl and target server support it.

## Build

```bash
cmake -S . -B build -DBUILD_EXAMPLES=ON
cmake --build build --target Http3Demo
```

## Run

```bash
./build/examples/Http3Demo/Http3Demo
./build/examples/Http3Demo/Http3Demo 4
```

## Demos

1. Basic HTTP/3 request.
2. HTTP/3 fallback behavior.
3. `Http3Only` mode.
4. HTTP/1.1, HTTP/2, and HTTP/3 comparison for the selected environment.
5. Automatic HTTP version negotiation.

## Requirements

- Qt6 Core.
- QCurl Core.
- libcurl with HTTP/3 / QUIC support for HTTP/3-specific paths.
- A server and network path that allow HTTP/3.

## Notes

默认地址会访问外网。设置 `QCURL_HTTP3_TEST_URL` 可让五个入口及 `benchmark_http3` 使用指定的本地地址。
例如 `QCURL_HTTP3_TEST_URL=http://127.0.0.1:8935/get ./build/examples/Http3Demo/Http3Demo 4`。
选项 1、2 允许降级，选项 3 只接受 HTTP/3，选项 5 由 libcurl 协商。选项 4 每个版本请求三次，
只统计最终协议匹配的成功响应。请求失败时退出码为 1，比较模式会先跑完剩余请求。

Performance output is local evidence for the current environment only. Do not copy one-off timing numbers into public release claims.

## Related docs

- [HTTP 版本配置](../../docs/user/configuration.md#http-version)
- [当前发布合同](../../docs/dev/release/2.4.0-release-contract.md)
