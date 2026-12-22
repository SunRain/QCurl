"""
扩展用例：验证收发限速配置链路不会崩溃、死锁或失去可取消性。
使用字节阈值触发取消，避免依赖时间断言。
"""

from __future__ import annotations

import os
import uuid
from pathlib import Path

import pytest

from tests.libcurl_consistency.pytest_support.artifacts import (
    apply_error_namespaces,
    read_native_diagnostics,
    build_request_semantic,
    write_json,
)
from tests.libcurl_consistency.pytest_support.baseline import run_libtest_case
from tests.libcurl_consistency.pytest_support.compare import assert_artifacts_match
from tests.libcurl_consistency.pytest_support.observed import observe_http_observed_for_id
from tests.libcurl_consistency.pytest_support.qcurl_runner import read_qcurl_diagnostics, run_qt_test
from tests.libcurl_consistency.pytest_support.service_logs import collect_service_logs_for_case, should_collect_service_logs


if os.environ.get("QCURL_LC_EXT", "").strip() != "1":
    pytest.skip("该扩展用例仅在 QCURL_LC_EXT=1 时启用", allow_module_level=True)


def _append_req_id(url: str, req_id: str) -> str:
    sep = "&" if "?" in url else "?"
    return f"{url}{sep}id={req_id}"


def test_ext_speed_limit_smoke_http_1_1(env, lc_logs, lc_observe_http):
    qt_bin = os.environ.get("QCURL_QTTEST")
    qt_path = Path(qt_bin).resolve() if qt_bin else None
    if not qt_path or not qt_path.exists():
        pytest.skip("当前环境未提供 QCURL_QTTEST 可执行文件，跳过该用例")

    collect_logs = should_collect_service_logs()
    port = int(lc_observe_http["port"])
    observe_log = Path(str(lc_observe_http["log_file"]))

    suite = "ext_speed_limit"
    proto = "http/1.1"
    case_variant = "ext_speed_limit_smoke_http_1.1"

    max_speed = 65536
    abort_after = 32768

    trace_base = f"lc_{uuid.uuid4().hex[:8]}_speed"
    baseline_req_id = f"{trace_base}__baseline"
    qcurl_req_id = f"{trace_base}__qcurl"

    url = f"http://localhost:{port}/slow_body/131072/4096/50"
    baseline_url = _append_req_id(url, baseline_req_id)
    qcurl_url = _append_req_id(url, qcurl_req_id)

    resp_meta = {"status": 200, "http_version": proto, "headers": {}, "body": None}

    try:
        observe_log.write_text("", encoding="utf-8")
        baseline = run_libtest_case(
            env=env,
            suite=suite,
            case=case_variant,
            client_name="cli_lc_http",
            args=[
                "-V",
                proto,
                "--max-recv-speed",
                str(max_speed),
                "--max-send-speed",
                str(max_speed),
                "--abort-after-bytes",
                str(abort_after),
                baseline_url,
            ],
            request_meta={"method": "GET", "url": baseline_url, "headers": {}, "body": b""},
            response_meta=resp_meta,
            download_count=1,
            allowed_exit_codes={0, 7},
        )

        native_diagnostics = read_native_diagnostics(baseline)
        curlcode, http_code = native_diagnostics["curlcode"], native_diagnostics["http_code"]
        assert curlcode == 42, f"baseline curlcode 期望为 42（ABORTED_BY_CALLBACK），实际为 {curlcode}"

        obs = observe_http_observed_for_id(observe_log, baseline_req_id)
        baseline["payload"]["request"] = build_request_semantic(obs.method, obs.url, dict(obs.headers), b"")
        baseline["payload"]["response"]["status"] = obs.status
        baseline["payload"]["response"]["http_version"] = proto
        baseline["payload"]["response"]["headers"] = obs.response_headers
        apply_error_namespaces(
            baseline["payload"],
            kind="cancel",
            http_status=native_diagnostics["http_code"],
            contract="direct_cancel",
            **native_diagnostics,
        )
        write_json(baseline["path"], baseline["payload"])

        observe_log.write_text("", encoding="utf-8")
        qcurl = run_qt_test(
            env=env,
            suite=suite,
            case=case_variant,
            qt_executable=qt_path,
            args=[],
            request_meta={"method": "GET", "url": qcurl_url, "headers": {}, "body": b""},
            response_meta=resp_meta,
            download_count=1,
            case_env={
                "QCURL_LC_CASE_ID": "ext_speed_limit_smoke",
                "QCURL_LC_PROTO": proto,
                "QCURL_LC_REQ_ID": qcurl_req_id,
                "QCURL_LC_OBSERVE_HTTP_PORT": str(port),
            },
        )

        obs = observe_http_observed_for_id(observe_log, qcurl_req_id)
        qcurl["payload"]["request"] = build_request_semantic(obs.method, obs.url, dict(obs.headers), b"")
        qcurl["payload"]["response"]["status"] = obs.status
        qcurl["payload"]["response"]["http_version"] = proto
        qcurl["payload"]["response"]["headers"] = obs.response_headers
        qcurl_diagnostics = read_qcurl_diagnostics(qcurl)
        apply_error_namespaces(
            qcurl["payload"],
            kind="cancel",
            http_status=qcurl_diagnostics["http_code"],
            contract="direct_cancel",
            curlcode=qcurl_diagnostics["curlcode"],
            http_code=qcurl_diagnostics["http_code"],
            network_error=qcurl_diagnostics["network_error"],
            stage=qcurl_diagnostics["stage"],
        )
        write_json(qcurl["path"], qcurl["payload"])

        assert baseline["payload"]["observed"]["error"]["curlcode"] == 42
        assert qcurl["payload"]["observed"]["error"]["curlcode"] is None
        assert qcurl_diagnostics["network_error"] == 42
        assert native_diagnostics["stage"] in (None, "transfer")
        assert qcurl_diagnostics["stage"] in (None, "transfer")
        assert_artifacts_match(baseline["path"], qcurl["path"])
    except Exception:
        if collect_logs:
            collect_service_logs_for_case(
                env,
                suite=suite,
                case=case_variant,
                logs=lc_logs,
                meta={
                    "case_id": "ext_speed_limit_smoke",
                    "proto": proto,
                    "observe_http_port": port,
                    "baseline_req_id": baseline_req_id,
                    "qcurl_req_id": qcurl_req_id,
                    "max_speed": max_speed,
                    "abort_after": abort_after,
                },
            )
        raise
