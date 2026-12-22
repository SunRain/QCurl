"""
P2：TLS 校验成功/失败路径一致性。

比较 `verifyPeer`、`verifyHost` 和 `caCertPath` 相关的可观测结果。
"""

from __future__ import annotations

import uuid
from pathlib import Path

import pytest

from tests.libcurl_consistency.http_observe_server import (
    attach_tls_evidence,
    begin_tls_observation,
)
from tests.libcurl_consistency.pytest_support.artifacts import (
    apply_error_namespaces,
    read_native_diagnostics,
    write_json,
)
from tests.libcurl_consistency.pytest_support.baseline import run_libtest_case
from tests.libcurl_consistency.pytest_support.compare import assert_artifacts_match
from tests.libcurl_consistency.pytest_support.tls_trace import isolate_tls_environment
from tests.libcurl_consistency.pytest_support.qcurl_runner import (
    read_qcurl_diagnostics,
    require_qcurl_qttest,
    run_qt_test,
)
from tests.libcurl_consistency.pytest_support.service_logs import collect_service_logs_for_case, should_collect_service_logs


def _tls_boundary(*, proto: str, ca_cert: bool) -> dict[str, object]:
    return {
        "scheme": "https",
        "http_version": proto,
        "proxy_mode": "direct",
        "alpn": proto,
        "sni": "localhost",
        "client_cert": False,
        "pinning": "none",
        "verify_peer": True,
        "verify_host": True,
        "ca_cert": ca_cert,
    }


def _boundary_key(boundary: dict[str, object]) -> str:
    return ";".join(f"{key}={boundary[key]}" for key in sorted(boundary))


def _make_ctbp_payload(*, proto: str, mode: str) -> dict[str, object]:
    boundary = _tls_boundary(proto=proto, ca_cert=(mode == "success_with_ca"))
    payload: dict[str, object] = {
        "schema": "qcurl-lc/ctbp@v1",
        "kind": "tls_boundary",
        "boundary": boundary,
        "boundary_key": _boundary_key(boundary),
        "expected_result": "pass" if mode == "success_with_ca" else "tls_error",
    }
    if mode != "success_with_ca":
        payload["expected_error_kind"] = "tls"
    return payload


@pytest.mark.parametrize("mode", ["success_with_ca", "fail_no_ca"])
def test_p2_tls_verify(mode: str, env, lc_logs, lc_observe_https, tmp_path, monkeypatch):
    isolate_tls_environment(monkeypatch)
    qt_path = require_qcurl_qttest()

    collect_logs = should_collect_service_logs()
    port = int(lc_observe_https["port"])
    ca_cert = str(lc_observe_https["ca_cert"])
    observe_log = Path(str(lc_observe_https["log_file"]))

    suite = "p2_tls"
    proto = "http/1.1"
    case_variant = f"lc_tls_verify_{mode}"

    trace_base = f"lc_{uuid.uuid4().hex[:8]}_tls_{mode}"
    baseline_req_id = f"{trace_base}__baseline"
    qcurl_req_id = f"{trace_base}__qcurl"

    # 握手失败时可能没有 HTTP 请求；归属以串行执行窗口及真实连接事件为准。
    url = f"https://localhost:{port}/cookie"

    req_meta = {"method": "GET", "url": url, "headers": {}, "body": b""}
    if mode == "success_with_ca":
        resp_meta = {"status": 200, "http_version": proto, "headers": {}, "body": None}
    else:
        resp_meta = {"status": 0, "http_version": "tls", "headers": {}, "body": None}

    try:
        baseline_args = ["-V", proto, "--secure"]
        if mode == "success_with_ca":
            baseline_args.extend(["--cainfo", ca_cert])
        baseline_args.append(url)

        baseline_marker = begin_tls_observation(observe_log)
        baseline = run_libtest_case(
            env=env,
            suite=suite,
            case=case_variant,
            client_name="cli_lc_http",
            args=baseline_args,
            request_meta=req_meta,
            response_meta=resp_meta,
            download_count=1 if mode == "success_with_ca" else None,
            allowed_exit_codes={0, 7} if mode != "success_with_ca" else None,
        )

        native_diagnostics = read_native_diagnostics(baseline)
        attach_tls_evidence(baseline, observe_log, baseline_marker, native_diagnostics)
        if mode != "success_with_ca":
            # 从原生执行记录读取实际诊断，不用标签或预期值回填工件。
            assert native_diagnostics["curlcode"] == 60
            assert native_diagnostics["http_code"] == 0
            apply_error_namespaces(
                baseline["payload"],
                kind="tls",
                http_status=0,
                **native_diagnostics,
            )
        baseline["payload"]["ctbp"] = _make_ctbp_payload(proto=proto, mode=mode)
        write_json(baseline["path"], baseline["payload"])

        qcurl_env = {
            "QCURL_LC_CASE_ID": "p2_tls_verify_success" if mode == "success_with_ca" else "p2_tls_verify_fail_no_ca",
            "QCURL_LC_PROTO": proto,
            "QCURL_LC_REQ_ID": qcurl_req_id,
            "QCURL_LC_OBSERVE_HTTPS_PORT": str(port),
            "QCURL_LC_CA_CERT_PATH": ca_cert,
        }

        qcurl_marker = begin_tls_observation(observe_log)
        qcurl = run_qt_test(
            env=env,
            suite=suite,
            case=case_variant,
            qt_executable=qt_path,
            args=[],
            request_meta={"method": "GET", "url": url, "headers": {}, "body": b""},
            response_meta=resp_meta,
            download_count=1 if mode == "success_with_ca" else None,
            case_env=qcurl_env,
        )

        qcurl_diagnostics = read_qcurl_diagnostics(qcurl)
        attach_tls_evidence(qcurl, observe_log, qcurl_marker, qcurl_diagnostics)
        if mode != "success_with_ca":
            assert qcurl_diagnostics["curlcode"] == 60
            assert qcurl_diagnostics["http_code"] == 0
            # 客户端阶段由独立 trace 证明；服务端 TLS 活动不必为空。
            assert not baseline["payload"]["observed"]["tls"]["servers"]["origin"]["requests"]
            assert not qcurl["payload"]["observed"]["tls"]["servers"]["origin"]["requests"]
            assert baseline["payload"]["derived"]["tls_stages"]["origin_tls"]["outcome"] == "certificate_rejected"
            assert qcurl["payload"]["derived"]["tls_stages"]["origin_tls"]["outcome"] == "certificate_rejected"
            apply_error_namespaces(
                qcurl["payload"],
                kind="tls",
                http_status=0,
                **{
                    key: qcurl_diagnostics[key]
                    for key in ("curlcode", "http_code", "network_error", "stage")
                },
            )
        qcurl["payload"]["ctbp"] = _make_ctbp_payload(proto=proto, mode=mode)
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
                    "case_id": "p2_tls_verify",
                    "case_variant": case_variant,
                    "mode": mode,
                    "baseline_req_id": baseline_req_id,
                    "qcurl_req_id": qcurl_req_id,
                    "observe_https_port": port,
                },
            )
        raise
