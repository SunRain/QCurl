#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Minimal HTTP/1.1 observation server for libcurl_consistency cases.

The route implementations live in pytest_support/observe_* modules; this file
only owns direct-script imports, CLI parsing, TLS setup, and server lifecycle.
"""

from __future__ import annotations

import argparse
import json
import logging
import socket
import ssl
import sys
import time
from pathlib import Path

if __package__ in {None, ""}:
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from tests.libcurl_consistency.pytest_support.observe_handler import Handler
from tests.libcurl_consistency.pytest_support.observe_handler import ObserveHTTPServer
from tests.libcurl_consistency.pytest_support.observe_logging import set_log_file
from tests.libcurl_consistency.pytest_support.artifacts import write_json


log = logging.getLogger(__name__)


class TlsEventLog:
    """仅记录连接里程碑及非敏感 SSL 错误属性，不记录证书或密钥内容。"""

    def __init__(self, request_log: Path, role: str):
        self.path = request_log.with_name("tls_events.jsonl")
        self.role = role
        self.connection = 0
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text("", encoding="utf-8")

    def _record(self, event: str, **fields: object) -> None:
        row = {
            "event": event,
            "connection": self.connection,
            "role": self.role,
            "monotonic_ns": time.monotonic_ns(),
            **fields,
        }
        with self.path.open("a", encoding="utf-8") as stream:
            stream.write(json.dumps(row, ensure_ascii=False) + "\n")

    def wrap_socket(self, context: ssl.SSLContext, conn: socket.socket,
                    address: tuple) -> ssl.SSLSocket | None:
        """在真实接入点采集；无 TLS 字节的 TCP 探测单独保留，不冒充握手失败。"""

        self.connection += 1
        self._record("tcp_accept", peer_port=int(address[1]))
        previous_timeout = conn.gettimeout()
        conn.settimeout(10.0)
        phase = "tcp"
        try:
            if not conn.recv(1, socket.MSG_PEEK):
                self._record("tcp_closed_without_tls")
                conn.close()
                return None
            phase = "tls"
            self._record("tls_start")
            wrapped = context.wrap_socket(conn, server_side=True)
        except OSError as exc:
            self._record(f"{phase}_failed", error_type=type(exc).__name__,
                         errno=exc.errno, ssl_library=getattr(exc, "library", None),
                         ssl_reason=getattr(exc, "reason", None))
            conn.close()
            raise
        cipher = wrapped.cipher()
        self._record("tls_ok", version=wrapped.version(),
                     cipher=cipher[0] if cipher else None,
                     client_cert=bool(wrapped.getpeercert()))
        wrapped.settimeout(previous_timeout)
        return wrapped


class TlsObserveHTTPServer(ObserveHTTPServer):
    """将 TLS 包装移到逐连接接入点，避免监听 socket 隐藏握手异常。"""

    tls_context: ssl.SSLContext
    tls_events: TlsEventLog

    def get_request(self):
        """跳过仅建立 TCP 后关闭的探测；实际 TLS 异常交回标准服务循环。"""

        while True:
            conn, address = super().get_request()
            wrapped = self.tls_events.wrap_socket(self.tls_context, conn, address)
            if wrapped is not None:
                return wrapped, address


def begin_tls_observation(request_log: Path) -> tuple[int, int]:
    """在启动单端客户端前取窗口；不用握手失败时尚不存在的请求 ID 归属。"""

    offset = request_log.stat().st_size if request_log.exists() else 0
    return time.monotonic_ns(), offset


def _read_jsonl(path: Path, offset: int = 0) -> list[dict] | None:
    try:
        with path.open("rb") as stream:
            stream.seek(offset)
            data = stream.read()
    except FileNotFoundError:
        if offset:
            raise AssertionError(f"TLS 证据窗口内日志消失：{path}")
        return []
    if data and not data.endswith(b"\n"):
        return None
    rows = [json.loads(line) for line in data.decode("utf-8").splitlines()]
    if any(not isinstance(row, dict) for row in rows):
        raise AssertionError(f"TLS 证据不是 JSON 对象：{path}")
    return rows


def _read_tls_window(request_log: Path, marker: tuple[int, int]) -> tuple[list, list]:
    previous = None
    stable = 0
    terminal = {"tcp_closed_without_tls", "tcp_failed", "tls_ok", "tls_failed"}
    for _ in range(100):
        rows = _read_jsonl(request_log.with_name("tls_events.jsonl"))
        requests = _read_jsonl(request_log, marker[1])
        if rows is not None and requests is not None:
            accepted = {row["connection"] for row in rows
                        if row["event"] == "tcp_accept" and row["monotonic_ns"] >= marker[0]}
            window = [row for row in rows if row["connection"] in accepted]
            completed = {row["connection"] for row in window if row["event"] in terminal}
            current = (window, requests)
            stable = stable + 1 if current == previous and accepted == completed else 0
            if stable >= 5:
                return current
            previous = current
        time.sleep(0.01)
    raise AssertionError(f"TLS 证据窗口尚未完整落盘：{request_log}")


def _server_window(request_log: Path, marker: tuple[int, int]) -> dict:
    events, requests = _read_tls_window(request_log, marker)
    connect_path = request_log.with_name("connect_events.jsonl")
    connect = _read_jsonl(connect_path) if connect_path.exists() else []
    if connect is None:
        raise AssertionError(f"CONNECT 证据窗口尚未完整落盘：{connect_path}")
    return {
        "complete": request_log.exists(),
        "tls_events": events if request_log.with_name("tls_events.jsonl").exists() else None,
        "requests": requests,
        "connect_events": [row for row in connect if row["monotonic_ns"] >= marker[0]],
    }


def attach_tls_evidence(result: dict, request_log: Path, marker: tuple[int, int],
                        diagnostic: dict, *, role: str = "origin",
                        extra_windows: dict | None = None) -> None:
    """保存各端原始窗口；客户端阶段只从该客户端实际 trace 得出。"""
    from tests.libcurl_consistency.pytest_support.tls_trace import client_tls_stages

    run_dir = Path(result["run_dir"])
    trace_path, route_path = run_dir / "tls_client_trace.jsonl", run_dir / "tls_client_route.json"
    if not trace_path.is_file() or not route_path.is_file():
        raise AssertionError(f"缺少独立客户端 TLS 证据：{run_dir}")
    trace = _read_jsonl(trace_path)
    if trace is None:
        raise AssertionError(f"客户端 TLS trace 不完整：{trace_path}")
    client = {"route": json.loads(route_path.read_text(encoding="utf-8")),
              "trace": trace, "complete": True}
    windows = {role: (request_log, marker), **(extra_windows or {})}
    servers = {name: _server_window(path, begin) for name, (path, begin) in windows.items()}
    payload = result["payload"]
    payload.setdefault("observed", {})["tls"] = {
        "client": client, "servers": servers, "diagnostic": diagnostic,
    }
    stages = client_tls_stages(client)
    derived = payload.setdefault("derived", {})
    derived["tls_stages"] = stages
    write_json(result["path"], payload)


def build_parser() -> argparse.ArgumentParser:
    """Create the observable server CLI parser."""

    parser = argparse.ArgumentParser(description="Run a minimal observable HTTP server for QCurl libcurl_consistency")
    parser.add_argument("--port", type=int, required=True, help="port to listen on")
    parser.add_argument("--log-file", type=str, required=True, help="JSONL file to write observations")
    parser.add_argument("--tls-cert", type=str, default="", help="启用 TLS：服务端证书 PEM 路径（可选）")
    parser.add_argument("--tls-key", type=str, default="", help="启用 TLS：服务端私钥 PEM 路径（可选）")
    parser.add_argument("--tls-client-ca", type=str, default="", help="要求客户端证书时使用的 CA PEM 路径")
    parser.add_argument("--tls-require-client-cert", action="store_true", help="要求 TLS 客户端证书")
    parser.add_argument("--tls-min", type=str, default="", help="TLS 最低版本，例如 tls1.2")
    parser.add_argument("--tls-max", type=str, default="", help="TLS 最高版本，例如 tls1.2")
    parser.add_argument("--bind-host", type=str, default="localhost", help="监听地址")
    return parser


def _tls_version(value: str) -> ssl.TLSVersion | None:
    versions = {
        "tls1.0": ssl.TLSVersion.TLSv1,
        "tls1.1": ssl.TLSVersion.TLSv1_1,
        "tls1.2": ssl.TLSVersion.TLSv1_2,
        "tls1.3": ssl.TLSVersion.TLSv1_3,
    }
    return versions.get(value.strip().lower())


def configure_tls(
    httpd: TlsObserveHTTPServer,
    cert_path: Path,
    key_path: Path,
    *,
    client_ca_path: Path | None = None,
    require_client_cert: bool = False,
    minimum: str = "",
    maximum: str = "",
    request_log: Path,
) -> None:
    """创建 TLS 上下文；真实握手结果在逐连接接入点记录。"""

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=str(cert_path), keyfile=str(key_path))
    minimum_version = _tls_version(minimum)
    maximum_version = _tls_version(maximum)
    if minimum and minimum_version is None:
        raise ValueError(f"unsupported TLS minimum version: {minimum}")
    if maximum and maximum_version is None:
        raise ValueError(f"unsupported TLS maximum version: {maximum}")
    if minimum_version is not None:
        ctx.minimum_version = minimum_version
    if maximum_version is not None:
        ctx.maximum_version = maximum_version
    if client_ca_path is not None:
        ctx.load_verify_locations(cafile=str(client_ca_path))
        ctx.verify_mode = ssl.CERT_REQUIRED if require_client_cert else ssl.CERT_OPTIONAL
    httpd.tls_context = ctx
    httpd.tls_events = TlsEventLog(request_log, "origin")


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()

    logging.basicConfig(format="%(asctime)s %(levelname)s %(message)s", level=logging.INFO)
    set_log_file(Path(args.log_file))

    if ":" in args.bind_host:
        ObserveHTTPServer.address_family = socket.AF_INET6
    server_type = TlsObserveHTTPServer if args.tls_cert and args.tls_key else ObserveHTTPServer
    httpd = server_type((args.bind_host, args.port), Handler)
    if args.tls_cert and args.tls_key:
        configure_tls(
            httpd,
            Path(args.tls_cert),
            Path(args.tls_key),
            client_ca_path=Path(args.tls_client_ca) if args.tls_client_ca else None,
            require_client_cert=args.tls_require_client_cert,
            minimum=args.tls_min,
            maximum=args.tls_max,
            request_log=Path(args.log_file),
        )
        log.info("observe https listen on https://localhost:%d", args.port)
    else:
        log.info("observe http listen on http://localhost:%d", args.port)

    try:
        httpd.serve_forever(poll_interval=0.2)
    finally:
        httpd.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
