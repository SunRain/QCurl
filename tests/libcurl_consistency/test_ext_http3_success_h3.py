"""在相同显式 TLS 校验输入下验证 HTTP/3 正例。"""

from __future__ import annotations

import json
import os
import re
import shutil
import uuid
from pathlib import Path

import pytest

from tests.libcurl_consistency.pytest_support.artifacts import (
    apply_error_namespaces,
    build_request_semantic,
    read_native_diagnostics,
    write_json,
)
from tests.libcurl_consistency.pytest_support.baseline import run_libtest_case
from tests.libcurl_consistency.pytest_support.capability_manifest import guard_planned_test
from tests.libcurl_consistency.pytest_support.compare import assert_artifacts_match
from tests.libcurl_consistency.pytest_support.observed import nghttpx_observed_for_id
from tests.libcurl_consistency.pytest_support.qcurl_runner import (
    read_qcurl_diagnostics,
    require_qcurl_qttest,
    run_qt_test,
)
from tests.libcurl_consistency.pytest_support.service_logs import (
    collect_service_logs_for_case,
    should_collect_service_logs,
)


if os.environ.get("QCURL_LC_EXT", "").strip() != "1":
    pytest.skip("HTTP/3 success coverage is ext-only", allow_module_level=True)


_SUITE = "ext_http3_version_policy"
_CASE = "lc_http3_success_h3"


def _native_protocol_observation(payload: dict) -> dict:
    matches = []
    for line in payload["stdout"]:
        match = re.fullmatch(
            r"requested_http_version=(\S+) negotiated_http_version=(\S+)", line.strip()
        )
        if match:
            matches.append(match)
    assert len(matches) == 1, "原生端必须输出唯一的实际请求和协商协议"
    return {"requested": matches[0][1], "observed": matches[0][2]}


def _run_native_h3(env, url: str, ca_cert_path: str) -> dict:
    result = run_libtest_case(
        env=env,
        suite=_SUITE,
        case=_CASE,
        client_name="cli_lc_http",
        args=["-V", "h3", "--secure", "--cainfo", ca_cert_path, url],
        request_meta={"method": "GET", "url": url, "headers": {}, "body": b""},
        response_meta={"status": 0, "http_version": None, "headers": {}, "body": None},
        download_count=1,
    )
    # 后续 LocalClient 运行会重建目录，保留本次实际正文和响应头供回溯。
    raw_dir = Path(result["path"]).parent / "baseline_run"
    raw_dir.mkdir(parents=True, exist_ok=True)
    for name in ("download_0.data", "response_headers_0.data"):
        shutil.copyfile(Path(env.gen_dir) / "cli_lc_http" / name, raw_dir / name)
    return result


def _record_h3_response(result, diagnostics: dict, protocol: dict, observed) -> None:
    assert diagnostics["curlcode"] == 0, diagnostics
    assert diagnostics["http_code"] == observed.status == 200, diagnostics
    assert protocol["requested"] == "h3", protocol
    assert protocol["observed"] == observed.http_version == "h3", protocol
    payload = result["payload"]
    if payload["runner"] == "qcurl":
        assert diagnostics["network_error"] == 0, diagnostics
    payload["request"] = build_request_semantic(
        observed.method, observed.url, dict(observed.headers), b""
    )
    payload["response"]["status"] = diagnostics["http_code"]
    payload["response"]["http_version"] = protocol["observed"]
    payload["protocol"] = protocol
    payload["diagnostics"] = diagnostics
    apply_error_namespaces(
        payload,
        kind="none",
        http_status=diagnostics["http_code"],
        curlcode=diagnostics["curlcode"],
        http_code=diagnostics["http_code"],
        network_error=diagnostics["network_error"],
        stage=diagnostics["stage"],
    )
    write_json(result["path"], payload)


def test_ext_http3_success_h3(env, lc_logs):
    guard_planned_test("test_ext_http3_success_h3.py")
    if not env.have_h3():
        pytest.fail("capability planner should exclude HTTP/3 success when env.have_h3() is false")
    qt_path = require_qcurl_qttest()
    ca_cert_path = str(Path(env.ca.cert_file).resolve())
    trace = f"lc_{uuid.uuid4().hex[:8]}_http3_success"
    baseline_req_id = f"{trace}__baseline"
    qcurl_req_id = f"{trace}__qcurl"
    url = f"https://localhost:{env.https_port}/data-1m"
    qcurl_url = f"{url}?id={qcurl_req_id}"
    access_log = Path(lc_logs["nghttpx_access_log"])
    try:
        baseline = _run_native_h3(env, f"{url}?id={baseline_req_id}", ca_cert_path)
        _record_h3_response(
            baseline,
            read_native_diagnostics(baseline),
            _native_protocol_observation(baseline["payload"]),
            nghttpx_observed_for_id(access_log, baseline_req_id, require_range=False),
        )
        qcurl = run_qt_test(
            env=env,
            suite=_SUITE,
            case=_CASE,
            qt_executable=qt_path,
            request_meta={"method": "GET", "url": qcurl_url, "headers": {}, "body": b""},
            response_meta={"status": 0, "http_version": None, "headers": {}, "body": None},
            download_count=1,
            case_env={
                "QCURL_LC_CASE_ID": "ext_http3_success",
                "QCURL_LC_PROTO": "h3",
                "QCURL_LC_REQ_ID": qcurl_req_id,
                "QCURL_LC_HTTPS_PORT": str(env.https_port),
                "QCURL_LC_DOCNAME": "data-1m",
                "QCURL_LC_CA_CERT_PATH": ca_cert_path,
            },
        )
        protocol = json.loads(
            (qcurl["run_dir"] / "http_version_policy.json").read_text(encoding="utf-8")
        )
        _record_h3_response(
            qcurl,
            read_qcurl_diagnostics(qcurl),
            protocol,
            nghttpx_observed_for_id(access_log, qcurl_req_id, require_range=False),
        )
        assert_artifacts_match(baseline["path"], qcurl["path"])
    except Exception:
        if should_collect_service_logs():
            collect_service_logs_for_case(
                env,
                suite=_SUITE,
                case=_CASE,
                logs=lc_logs,
                meta={"baseline_req_id": baseline_req_id, "qcurl_req_id": qcurl_req_id},
            )
        raise
