"""
P2：错误路径一致性。

覆盖连接拒绝、proxy 407 和 URL malformat 的可观测错误语义。
"""

from __future__ import annotations

import os
import uuid
from pathlib import Path
from urllib.parse import parse_qs, urlencode, urlsplit, urlunsplit

import pytest

from tests.libcurl_consistency.pytest_support.artifacts import (
    apply_error_namespaces,
    read_native_diagnostics,
    build_request_semantic,
    write_json,
)
from tests.libcurl_consistency.pytest_support.baseline import run_libtest_case
from tests.libcurl_consistency.pytest_support.compare import assert_artifacts_match
from tests.libcurl_consistency.pytest_support.qcurl_runner import (
    read_qcurl_diagnostics,
    require_qcurl_qttest,
    run_qt_test,
)
from tests.libcurl_consistency.pytest_support.service_logs import collect_service_logs_for_case, should_collect_service_logs


def _strip_query_id_keep_origin(url: str) -> str:
    parts = urlsplit(url)
    q = parse_qs(parts.query, keep_blank_values=True)
    q.pop("id", None)
    query = urlencode(q, doseq=True)
    return urlunsplit((parts.scheme, parts.netloc, parts.path, query, parts.fragment))


def _append_req_id(url: str, req_id: str) -> str:
    sep = "&" if "?" in url else "?"
    return f"{url}{sep}id={req_id}"

def _proxy_observed_for_id_any(proxy_log: Path, req_id: str) -> tuple[str, str, dict]:
    if not proxy_log.exists():
        raise AssertionError(f"proxy log 不存在: {proxy_log}")
    for raw in proxy_log.read_text(encoding="utf-8", errors="replace").splitlines():
        if not raw.strip():
            continue
        try:
            import json

            e = json.loads(raw)
        except Exception:
            continue
        if (e.get("id") or "") != req_id:
            continue
        method = str(e.get("method") or "").upper()
        target = str(e.get("target") or "")
        headers_in = e.get("headers") or {}
        headers = {str(k).lower(): str(v) for k, v in headers_in.items()}
        headers_allowlist: dict = {}
        for name in ("proxy-authorization", "proxy-connection"):
            v = headers.get(name)
            if v:
                headers_allowlist[name] = v
        url = target
        if method != "CONNECT":
            url = _strip_query_id_keep_origin(target)
        return method, url, headers_allowlist
    raise AssertionError(f"proxy log 无匹配记录：id={req_id}, file={proxy_log}")


def test_p2_error_connect_refused(env, lc_logs, free_tcp_port, tmp_path):
    qt_path = require_qcurl_qttest()

    collect_logs = should_collect_service_logs()
    suite = "p2_error_paths"
    proto = "http/1.1"
    case_variant = "p2_error_refused_http_1.1"

    url = f"http://localhost:{int(free_tcp_port)}/"
    resp_meta = {"status": 0, "http_version": proto, "headers": {}, "body": None}

    try:
        baseline = run_libtest_case(
            env=env,
            suite=suite,
            case=case_variant,
            client_name="cli_lc_http",
            args=[
                "-V",
                proto,
                "--connect-timeout-ms",
                "200",
                url,
            ],
            request_meta={"method": "GET", "url": url, "headers": {}, "body": b""},
            response_meta=resp_meta,
            download_count=1,
            allowed_exit_codes={0, 7},
        )
        native_diagnostics = read_native_diagnostics(baseline)
        curlcode, http_code = native_diagnostics["curlcode"], native_diagnostics["http_code"]
        apply_error_namespaces(
            baseline["payload"],
            kind="connect",
            http_status=native_diagnostics["http_code"],
            **native_diagnostics,
        )
        write_json(baseline["path"], baseline["payload"])

        qcurl = run_qt_test(
            env=env,
            suite=suite,
            case=case_variant,
            qt_executable=qt_path,
            args=[],
            request_meta={"method": "GET", "url": url, "headers": {}, "body": b""},
            response_meta=resp_meta,
            download_count=1,
            case_env={
                "QCURL_LC_CASE_ID": "p2_error_refused",
                "QCURL_LC_PROTO": proto,
                "QCURL_LC_TARGET_URL": url,
            },
        )
        qcurl_diagnostics = read_qcurl_diagnostics(qcurl)
        assert qcurl_diagnostics["network_error"] == 7, qcurl_diagnostics
        apply_error_namespaces(
            qcurl["payload"],
            kind="connect",
            http_status=qcurl_diagnostics["http_code"],
            curlcode=qcurl_diagnostics["curlcode"],
            http_code=qcurl_diagnostics["http_code"],
            network_error=qcurl_diagnostics["network_error"],
            stage=qcurl_diagnostics["stage"],
        )
        write_json(qcurl["path"], qcurl["payload"])

        assert_artifacts_match(baseline["path"], qcurl["path"])
    except Exception:
        if collect_logs:
            collect_service_logs_for_case(
                env,
                suite=suite,
                case=case_variant,
                logs=lc_logs,
                meta={
                    "case_id": "p2_error_refused",
                    "case_variant": case_variant,
                    "proto": proto,
                    "target_url": url,
                },
            )
        raise


def test_p2_error_url_malformat(env, lc_logs, tmp_path):
    qt_path = require_qcurl_qttest()

    collect_logs = should_collect_service_logs()
    suite = "p2_error_paths"
    proto = "http/1.1"
    case_variant = "p2_error_malformat_http_1.1"

    url = "http://"
    resp_meta = {"status": 0, "http_version": proto, "headers": {}, "body": None}

    try:
        baseline = run_libtest_case(
            env=env,
            suite=suite,
            case=case_variant,
            client_name="cli_lc_http",
            args=[
                "-V",
                proto,
                url,
            ],
            request_meta={"method": "GET", "url": url, "headers": {}, "body": b""},
            response_meta=resp_meta,
            download_count=1,
            allowed_exit_codes={0, 7},
        )
        native_diagnostics = read_native_diagnostics(baseline)
        curlcode, http_code = native_diagnostics["curlcode"], native_diagnostics["http_code"]
        apply_error_namespaces(
            baseline["payload"],
            kind="url",
            contract="url_preflight",
            http_status=native_diagnostics["http_code"],
            **native_diagnostics,
        )
        write_json(baseline["path"], baseline["payload"])

        qcurl = run_qt_test(
            env=env,
            suite=suite,
            case=case_variant,
            qt_executable=qt_path,
            args=[],
            request_meta={"method": "GET", "url": url, "headers": {}, "body": b""},
            response_meta=resp_meta,
            download_count=1,
            case_env={
                "QCURL_LC_CASE_ID": "p2_error_malformat",
                "QCURL_LC_PROTO": proto,
                "QCURL_LC_TARGET_URL": url,
            },
        )
        qcurl_diagnostics = read_qcurl_diagnostics(qcurl)
        assert qcurl_diagnostics["network_error"] == 3, qcurl_diagnostics
        apply_error_namespaces(
            qcurl["payload"],
            kind="url",
            contract="url_preflight",
            http_status=qcurl_diagnostics["http_code"],
            curlcode=qcurl_diagnostics["curlcode"],
            http_code=qcurl_diagnostics["http_code"],
            network_error=qcurl_diagnostics["network_error"],
            stage=qcurl_diagnostics["stage"],
        )
        write_json(qcurl["path"], qcurl["payload"])

        assert_artifacts_match(baseline["path"], qcurl["path"])
    except Exception:
        if collect_logs:
            collect_service_logs_for_case(
                env,
                suite=suite,
                case=case_variant,
                logs=lc_logs,
                meta={
                    "case_id": "p2_error_malformat",
                    "case_variant": case_variant,
                    "proto": proto,
                    "target_url": url,
                },
            )
        raise


def test_p2_error_proxy_407(env, lc_logs, lc_http_proxy, tmp_path):
    qt_path = require_qcurl_qttest()

    collect_logs = should_collect_service_logs()
    suite = "p2_error_paths"
    proto = "http/1.1"
    case_variant = "p2_error_proxy_407_http_1.1"

    proxy_port = int(lc_http_proxy["port"])
    proxy_log = Path(str(lc_http_proxy["log_file"]))
    proxy_url = f"http://localhost:{proxy_port}"

    trace_base = f"lc_{uuid.uuid4().hex[:8]}_proxy_407"
    baseline_req_id = f"{trace_base}__baseline"
    qcurl_req_id = f"{trace_base}__qcurl"

    target = _append_req_id(f"http://localhost:{int(env.http_port)}/", baseline_req_id)
    qcurl_target = _append_req_id(f"http://localhost:{int(env.http_port)}/", qcurl_req_id)

    resp_meta = {"status": 407, "http_version": proto, "headers": {}, "body": None}

    try:
        proxy_log.write_text("", encoding="utf-8")
        baseline = run_libtest_case(
            env=env,
            suite=suite,
            case=case_variant,
            client_name="cli_lc_http",
            args=[
                "-V",
                proto,
                "--proxy",
                proxy_url,
                target,
            ],
            request_meta={"method": "GET", "url": target, "headers": {}, "body": b""},
            response_meta=resp_meta,
            download_count=1,
        )
        native_diagnostics = read_native_diagnostics(baseline)
        curlcode, http_code = native_diagnostics["curlcode"], native_diagnostics["http_code"]
        method, url_no_id, hdrs = _proxy_observed_for_id_any(proxy_log, baseline_req_id)
        baseline["payload"]["requests"] = [build_request_semantic(method, url_no_id, hdrs, b"")]
        baseline["payload"]["response"]["status"] = 407
        baseline["payload"]["response"]["http_version"] = proto
        apply_error_namespaces(
            baseline["payload"],
            kind="http",
            http_status=native_diagnostics["http_code"],
            **native_diagnostics,
        )
        write_json(baseline["path"], baseline["payload"])

        proxy_log.write_text("", encoding="utf-8")
        qcurl = run_qt_test(
            env=env,
            suite=suite,
            case=case_variant,
            qt_executable=qt_path,
            args=[],
            request_meta={"method": "GET", "url": qcurl_target, "headers": {}, "body": b""},
            response_meta=resp_meta,
            download_count=1,
            case_env={
                "QCURL_LC_CASE_ID": "p2_error_proxy_407",
                "QCURL_LC_PROTO": proto,
                "QCURL_LC_PROXY_PORT": str(proxy_port),
                "QCURL_LC_PROXY_TARGET_URL": qcurl_target,
            },
        )
        method, url_no_id, hdrs = _proxy_observed_for_id_any(proxy_log, qcurl_req_id)
        qcurl["payload"]["requests"] = [build_request_semantic(method, url_no_id, hdrs, b"")]
        qcurl["payload"]["response"]["status"] = 407
        qcurl["payload"]["response"]["http_version"] = proto
        qcurl_diagnostics = read_qcurl_diagnostics(qcurl)
        assert qcurl_diagnostics["network_error"] == 407, qcurl_diagnostics
        apply_error_namespaces(
            qcurl["payload"],
            kind="http",
            http_status=qcurl_diagnostics["http_code"],
            curlcode=qcurl_diagnostics["curlcode"],
            http_code=qcurl_diagnostics["http_code"],
            network_error=qcurl_diagnostics["network_error"],
            stage=qcurl_diagnostics["stage"],
        )
        write_json(qcurl["path"], qcurl["payload"])

        assert_artifacts_match(baseline["path"], qcurl["path"])
    except Exception:
        if collect_logs:
            collect_service_logs_for_case(
                env,
                suite=suite,
                case=case_variant,
                logs=lc_logs,
                meta={
                    "case_id": "p2_error_proxy_407",
                    "case_variant": case_variant,
                    "proto": proto,
                    "proxy_port": proxy_port,
                    "baseline_req_id": baseline_req_id,
                    "qcurl_req_id": qcurl_req_id,
                },
            )
        raise
