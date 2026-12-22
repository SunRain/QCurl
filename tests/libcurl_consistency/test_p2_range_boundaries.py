"""
P2: Range boundary cross proof through QCNetworkResumableDownloadJob.
"""

from __future__ import annotations

import hashlib
import json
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
from tests.libcurl_consistency.pytest_support.compare import assert_artifacts_match
from tests.libcurl_consistency.pytest_support.observed import observe_http_observed_for_id
from tests.libcurl_consistency.pytest_support.qcurl_runner import (
    read_qcurl_diagnostics,
    require_qcurl_qttest,
    run_qt_test,
)
from tests.libcurl_consistency.pytest_support.service_logs import collect_service_logs_for_case, should_collect_service_logs


_FULL_BODY = bytes((ord("a") + (i % 26)) for i in range(32))


def _append_req_id(url: str, req_id: str) -> str:
    sep = "&" if "?" in url else "?"
    return f"{url}{sep}id={req_id}"


def _sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _record_response_diagnostics(payload, diagnostics) -> None:
    status = diagnostics["http_code"]
    apply_error_namespaces(
        payload,
        kind="none" if status < 400 else "http_error",
        http_status=status,
        **{key: diagnostics[key]
           for key in ("curlcode", "http_code", "network_error", "stage")},
    )


@pytest.mark.parametrize(
    "case_id,scenario,existing_size,expected_status,expected_final,expect_error",
    [
        ("p2_range_n_dash_success", "n_dash", 8, 206, _FULL_BODY, False),
        ("p2_range_complete_416", "complete_416", 32, 416, _FULL_BODY, False),
        ("p2_range_mismatch_start", "mismatch_start", 8, 206, _FULL_BODY[:8], True),
    ],
)
def test_p2_range_boundaries(case_id, scenario, existing_size, expected_status, expected_final, expect_error, env, lc_observe_http, tmp_path):
    qt_path = require_qcurl_qttest()

    collect_logs = should_collect_service_logs()
    port = int(lc_observe_http["port"])
    observe_log = Path(str(lc_observe_http["log_file"]))

    suite = "p2_range_boundaries"
    proto = "http/1.1"
    case_variant = f"lc_{case_id}_http_1.1"

    trace_base = f"lc_{uuid.uuid4().hex[:8]}_{case_id}"
    baseline_req_id = f"{trace_base}__baseline"
    qcurl_req_id = f"{trace_base}__qcurl_job"
    qcurl_response_req_id = f"{trace_base}__qcurl_response"

    url = f"http://localhost:{port}/range_boundary?scenario={scenario}"
    baseline_url = _append_req_id(url, baseline_req_id)
    qcurl_url = _append_req_id(url, qcurl_req_id)
    qcurl_response_url = _append_req_id(url, qcurl_response_req_id)
    range_header = f"bytes={existing_size}-"
    qcurl_path = tmp_path / f"{case_id}.data"
    qcurl_path.write_bytes(_FULL_BODY[:existing_size])
    resp_meta = {"status": expected_status, "http_version": proto, "headers": {}, "body": None}
    if scenario == "mismatch_start":
        expected_response = _FULL_BODY[5:]
    elif expected_status == 206:
        expected_response = _FULL_BODY[existing_size:]
    else:
        expected_response = b""

    try:
        baseline = run_libtest_case(
            env=env,
            suite=suite,
            case=case_variant,
            client_name="cli_lc_http",
            args=["-V", proto, "--header", f"Range: {range_header}", baseline_url],
            request_meta={"method": "GET", "url": baseline_url, "headers": {"range": range_header}, "body": b""},
            response_meta=resp_meta,
            download_count=1,
            allowed_exit_codes={0},
        )
        obs = observe_http_observed_for_id(observe_log, baseline_req_id)
        assert obs.headers.get("range") == range_header
        assert obs.status == expected_status
        if expected_status == 206:
            assert "content-range" in obs.response_headers
        baseline["payload"]["request"] = build_request_semantic(obs.method, obs.url, dict(obs.headers), b"")
        native_diagnostics = read_native_diagnostics(baseline)
        assert native_diagnostics["curlcode"] == 0
        assert native_diagnostics["http_code"] == obs.status
        baseline["payload"]["response"]["status"] = native_diagnostics["http_code"]
        baseline["payload"]["response"]["http_version"] = proto
        baseline["payload"]["response"]["headers"] = dict(obs.response_headers)
        assert baseline["payload"]["response"]["body_len"] == len(expected_response)
        assert baseline["payload"]["response"]["body_sha256"] == _sha(expected_response)
        _record_response_diagnostics(baseline["payload"], native_diagnostics)
        write_json(baseline["path"], baseline["payload"])

        qcurl_response = run_qt_test(
            env=env,
            suite=suite,
            case=case_variant,
            qt_executable=qt_path,
            request_meta={
                "method": "GET",
                "url": qcurl_response_url,
                "headers": {"range": range_header},
                "body": b"",
            },
            response_meta=resp_meta,
            download_count=1,
            case_env={
                "QCURL_LC_CASE_ID": "p2_range_response",
                "QCURL_LC_PROTO": proto,
                "QCURL_LC_REQ_ID": qcurl_response_req_id,
                "QCURL_LC_TARGET_URL": qcurl_response_url,
                "QCURL_LC_RANGE_HEADER": range_header,
            },
        )
        obs = observe_http_observed_for_id(observe_log, qcurl_response_req_id)
        assert obs.headers.get("range") == range_header
        assert obs.status == expected_status
        qcurl_response["payload"]["request"] = build_request_semantic(
            obs.method, obs.url, dict(obs.headers), b""
        )
        response_result = json.loads(
            (qcurl_response["run_dir"] / "range_response.json").read_text(encoding="utf-8")
        )
        assert response_result["http_status"] == obs.status
        response_diagnostics = read_qcurl_diagnostics(qcurl_response)
        assert response_diagnostics["http_code"] == obs.status
        assert response_diagnostics["network_error"] == (
            expected_status if expected_status >= 400 else 0
        )
        assert response_diagnostics["curlcode"] == 0
        assert response_result["response_bytes_received"] == len(expected_response)
        qcurl_response["payload"]["response"]["status"] = response_result["http_status"]
        qcurl_response["payload"]["response"]["http_version"] = proto
        qcurl_response["payload"]["response"]["headers"] = dict(obs.response_headers)
        assert qcurl_response["payload"]["response"]["body_len"] == len(expected_response)
        assert qcurl_response["payload"]["response"]["body_sha256"] == _sha(expected_response)
        _record_response_diagnostics(qcurl_response["payload"], response_diagnostics)
        write_json(qcurl_response["path"], qcurl_response["payload"])
        assert_artifacts_match(baseline["path"], qcurl_response["path"])

        qcurl = run_qt_test(
            env=env,
            suite=suite,
            case=f"{case_variant}_job",
            qt_executable=qt_path,
            capture_only=True,
            case_env={
                "QCURL_LC_CASE_ID": case_id,
                "QCURL_LC_PROTO": proto,
                "QCURL_LC_REQ_ID": qcurl_req_id,
                "QCURL_LC_TARGET_URL": qcurl_url,
                "QCURL_LC_RESUME_PATH": str(qcurl_path),
            },
        )
        obs = observe_http_observed_for_id(observe_log, qcurl_req_id)
        assert obs.headers.get("range") == range_header
        assert obs.status == expected_status
        final_bytes = qcurl_path.read_bytes()
        assert final_bytes == expected_final
        job_result_path = qcurl["run_dir"] / "range_job.json"
        job_result = json.loads(job_result_path.read_text(encoding="utf-8"))
        job_diagnostics = read_qcurl_diagnostics(qcurl)
        assert job_diagnostics["http_code"] == obs.status
        assert job_diagnostics["network_error"] == int(job_result["reply_error"])
        assert job_result["diagnostic_curl_code"] is None or type(job_result["diagnostic_curl_code"]) is int
        assert job_diagnostics["curlcode"] == job_result["diagnostic_curl_code"]
        received = job_result["response_bytes_received"]
        if expect_error:
            # Job 可在响应头阶段拒绝，不能要求它收完原始响应正文。
            assert 0 <= received <= len(expected_response)
        else:
            assert received == len(expected_response)
        assert int(job_result["http_status"]) == expected_status
        assert (int(job_result["job_error"]) != 0) is expect_error
        job_result.update({
            "scenario": scenario,
            "existing_size": existing_size,
            "final_size": len(final_bytes),
            "final_sha256": _sha(final_bytes),
            "response_status": obs.status,
            "response_bytes_received": received,
        })
        write_json(job_result_path, job_result)
        assert len(final_bytes) == len(expected_final)
    except Exception:
        if collect_logs:
            collect_service_logs_for_case(
                env,
                suite=suite,
                case=case_variant,
                logs={"observe_http_log": observe_log},
                meta={
                    "case_id": case_id,
                    "baseline_req_id": baseline_req_id,
                    "qcurl_req_id": qcurl_req_id,
                    "observe_http_port": port,
                },
            )
        raise
