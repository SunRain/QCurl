"""
P2：固定 HTTP 错误码一致性。

比较 404 / 401 / 503 / 501 的状态码、响应字节和错误归一化字段。
"""

from __future__ import annotations

import base64
import json
import os
import shutil
import uuid
from pathlib import Path

import pytest

from tests.libcurl_consistency.pytest_support.artifacts import (
    apply_error_namespaces,
    build_request_semantic,
    read_native_diagnostics,
    sha256_bytes,
    write_json,
)
from tests.libcurl_consistency.pytest_support.baseline import run_libtest_case
from tests.libcurl_consistency.pytest_support.compare import assert_artifacts_match
from tests.libcurl_consistency.pytest_support.observed import (
    observe_http_observed_for_id,
    observe_http_observed_list_for_id,
)
from tests.libcurl_consistency.pytest_support.qcurl_runner import (
    read_qcurl_diagnostics,
    require_qcurl_qttest,
    run_qt_test,
)
from tests.libcurl_consistency.pytest_support.service_logs import collect_service_logs_for_case, should_collect_service_logs


def _append_req_id(url: str, req_id: str) -> str:
    sep = "&" if "?" in url else "?"
    return f"{url}{sep}id={req_id}"


def _501_response_items(observe_log: Path, req_id: str, artifact_path: Path, label: str) -> list[dict]:
    records = [
        json.loads(line)
        for line in observe_log.read_text(encoding="utf-8").splitlines()
        if line.strip()
    ]
    exchanges = [record for record in records if record.get("id") == req_id]
    if len(exchanges) != 2:
        raise AssertionError(f"501 服务端响应数不匹配：id={req_id}, got={len(exchanges)}")

    items: list[dict] = []
    for attempt, exchange in enumerate(exchanges, start=1):
        if exchange.get("attempt") != attempt:
            raise AssertionError(
                f"501 attempt 顺序不匹配：id={req_id}, got={exchange.get('attempt')}"
            )
        encoded = exchange.get("response_body_base64")
        if not isinstance(encoded, str):
            raise AssertionError(f"501 响应 {attempt} 缺少服务端实发字节：id={req_id}")
        try:
            body = base64.b64decode(encoded, validate=True)
        except ValueError as exc:
            raise AssertionError(f"501 响应 {attempt} 字节编码无效：id={req_id}") from exc
        if len(body) != exchange.get("response_body_len"):
            raise AssertionError(f"501 响应 {attempt} 长度与日志不一致：id={req_id}")
        if sha256_bytes(body) != exchange.get("response_body_sha256"):
            raise AssertionError(f"501 响应 {attempt} 摘要与日志不一致：id={req_id}")

        body_path = artifact_path.with_name(f"{label}_attempt_{attempt}.data")
        body_path.write_bytes(body)
        items.append({
            "status": int(exchange["status"]),
            "http_version": str(exchange["http_version"]).lower(),
            "headers": dict(exchange.get("response_headers") or {}),
            "body_len": len(body),
            "body_sha256": sha256_bytes(body),
        })
    if items[0]["body_sha256"] == items[1]["body_sha256"]:
        raise AssertionError(f"501 重试响应内容未区分：id={req_id}")
    return items


def _client_501_attempt(path: Path, attempt: int, *, artifact_dir: Path) -> dict:
    body = path.read_bytes()
    return {"attempt": attempt, "source": str(path.relative_to(artifact_dir)),
            "body_len": len(body), "body_sha256": sha256_bytes(body)}


@pytest.mark.parametrize("status_code", [404, 401, 503, 501])
def test_p2_fixed_http_errors(status_code: int, env, lc_logs, lc_observe_http, tmp_path):
    qt_path = require_qcurl_qttest()

    collect_logs = should_collect_service_logs()
    port = int(lc_observe_http["port"])
    observe_log = Path(str(lc_observe_http["log_file"]))

    suite = "p2_fixed_http_errors"
    proto = "http/1.1"
    case_variant = f"lc_status_{status_code}_http_1.1"

    trace_base = f"lc_{uuid.uuid4().hex[:8]}_status_{status_code}"
    baseline_req_id = f"{trace_base}__baseline"
    qcurl_req_id = f"{trace_base}__qcurl"

    url = f"http://localhost:{port}/status/{status_code}"
    baseline_url = _append_req_id(url, baseline_req_id)

    req_meta = {"method": "GET", "url": baseline_url, "headers": {}, "body": b""}
    resp_meta = {"status": status_code, "http_version": proto, "headers": {}, "body": None}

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
                baseline_url,
            ],
            request_meta=req_meta,
            response_meta=resp_meta,
            download_count=1,
        )

        obs = observe_http_observed_for_id(observe_log, baseline_req_id)
        observe_http_observed_list_for_id(observe_log, baseline_req_id, expected_count=1)
        baseline["payload"]["request"] = build_request_semantic(obs.method, obs.url, obs.headers, b"")
        baseline["payload"]["response"]["status"] = obs.status
        baseline["payload"]["response"]["http_version"] = proto
        baseline["payload"]["response"]["headers"] = obs.response_headers
        native_diagnostic = read_native_diagnostics(baseline)
        assert native_diagnostic["http_code"] == obs.status, "原生诊断与该端服务端状态不一致"
        baseline["payload"]["native_diagnostic"] = native_diagnostic
        apply_error_namespaces(
            baseline["payload"],
            kind="http",
            http_status=obs.status,
            **native_diagnostic,
        )
        write_json(baseline["path"], baseline["payload"])

        observe_log.write_text("", encoding="utf-8")
        qcurl_url = _append_req_id(url, qcurl_req_id)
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
                "QCURL_LC_CASE_ID": "p2_fixed_http_error",
                "QCURL_LC_PROTO": proto,
                "QCURL_LC_REQ_ID": qcurl_req_id,
                "QCURL_LC_OBSERVE_HTTP_PORT": str(port),
                "QCURL_LC_STATUS_CODE": str(status_code),
            },
        )

        obs = observe_http_observed_for_id(observe_log, qcurl_req_id)
        qcurl["payload"]["request"] = build_request_semantic(obs.method, obs.url, obs.headers, b"")
        qcurl["payload"]["response"]["status"] = obs.status
        qcurl["payload"]["response"]["http_version"] = proto
        qcurl["payload"]["response"]["headers"] = obs.response_headers
        qcurl_diagnostic = read_qcurl_diagnostics(qcurl)
        assert qcurl_diagnostic["http_code"] == obs.status, "QCurl 诊断与该端服务端状态不一致"
        qcurl["payload"]["diagnostics"] = qcurl_diagnostic
        apply_error_namespaces(
            qcurl["payload"],
            kind="http",
            http_status=obs.status,
            curlcode=int(qcurl_diagnostic["curlcode"]),
            http_code=int(qcurl_diagnostic["http_code"]),
            network_error=int(qcurl_diagnostic["network_error"]),
            stage=qcurl_diagnostic["stage"],
        )
        write_json(qcurl["path"], qcurl["payload"])

        if status_code == 501:
            expected = bytes.fromhex("0061feff6235303100")
            for result in (baseline, qcurl):
                body = Path(result["run_dir"]) / "download_0.data"
                assert body.read_bytes() == expected, "单次 501 必须公开读回精确 9B"
            # 原生共用目录会被后续 case 重建；保存本端实收原件，而非服务端发送值。
            shutil.copyfile(Path(baseline["run_dir"]) / "download_0.data",
                            baseline["path"].with_name("baseline_client_body.data"))
            observe_http_observed_list_for_id(observe_log, qcurl_req_id, expected_count=1)
        assert_artifacts_match(baseline["path"], qcurl["path"])
    except Exception:
        if collect_logs:
            collect_service_logs_for_case(
                env,
                suite=suite,
                case=case_variant,
                logs=lc_logs,
                meta={
                    "case_id": "p2_fixed_http_error",
                    "case_variant": case_variant,
                    "proto": proto,
                    "baseline_req_id": baseline_req_id,
                    "qcurl_req_id": qcurl_req_id,
                    "observe_http_port": port,
                    "status_code": status_code,
                },
            )
        raise


def test_p2_retry_501_sequence_http_1_1(env, lc_logs, lc_observe_http, tmp_path):
    qt_path = require_qcurl_qttest()

    collect_logs = should_collect_service_logs()
    port = int(lc_observe_http["port"])
    observe_log = Path(str(lc_observe_http["log_file"]))

    suite = "p2_fixed_http_errors"
    proto = "http/1.1"
    status_code = 501
    case_variant = "p2_retry_501_sequence_http_1.1"

    trace_base = f"lc_{uuid.uuid4().hex[:8]}_retry_501_seq"
    baseline_req_id = f"{trace_base}__baseline"
    qcurl_req_id = f"{trace_base}__qcurl"

    url = f"http://localhost:{port}/status/{status_code}"
    baseline_url = _append_req_id(url, baseline_req_id)
    qcurl_url = _append_req_id(url, qcurl_req_id)

    req_meta = {"method": "GET", "url": baseline_url, "headers": {}, "body": b""}
    resp_meta = {"status": status_code, "http_version": proto, "headers": {}, "body": None}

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
                "--repeat",
                "2",
                baseline_url,
            ],
            request_meta=req_meta,
            response_meta=resp_meta,
            download_count=1,
        )

        observed = observe_http_observed_list_for_id(observe_log, baseline_req_id, expected_count=2)
        baseline["payload"]["requests"] = [
            build_request_semantic(o.method, o.url, o.headers, b"") for o in observed
        ]
        baseline["payload"]["server_responses"] = _501_response_items(
            observe_log, baseline_req_id, baseline["path"], "baseline"
        )
        baseline_dir = baseline["path"].parent / "baseline_run"
        baseline_dir.mkdir(exist_ok=False)
        # 保留每次实际接收字节；后续 LocalClient 重建不应覆盖本轮原始证据。
        for name in ("download_0.data", "download_0_attempt_1.data", "download_0_attempt_2.data"):
            shutil.copyfile(Path(baseline["run_dir"]) / name, baseline_dir / name)
        for attempt in (1, 2):
            server_file = baseline["path"].with_name(f"baseline_attempt_{attempt}.data")
            client_file = baseline_dir / f"download_0_attempt_{attempt}.data"
            if not client_file.is_file():
                raise AssertionError(f"native 501 attempt {attempt} 客户端字节未采集：{client_file}")
            if client_file.read_bytes() != server_file.read_bytes():
                raise AssertionError(f"native 501 attempt {attempt} 客户端与服务端字节不一致")
        baseline_file = baseline_dir / "download_0.data"
        baseline_attempt_2 = baseline["path"].with_name("baseline_attempt_2.data")
        if baseline_file.read_bytes() != baseline_attempt_2.read_bytes():
            raise AssertionError("baseline 客户端最终响应不是第二次 501 的实收字节")
        baseline["payload"]["client_attempts"] = [
            _client_501_attempt(baseline_dir / f"download_0_attempt_{attempt}.data", attempt,
                                artifact_dir=baseline["path"].parent)
            for attempt in (1, 2)
        ]
        last = observed[-1]
        baseline["payload"]["request"] = build_request_semantic(last.method, last.url, last.headers, b"")
        baseline["payload"]["response"]["status"] = last.status
        baseline["payload"]["response"]["http_version"] = proto
        baseline["payload"]["response"]["headers"] = last.response_headers
        native_diagnostic = read_native_diagnostics(baseline)
        assert native_diagnostic["http_code"] == last.status, "原生诊断与该端末跳服务端状态不一致"
        baseline["payload"]["native_diagnostic"] = native_diagnostic
        apply_error_namespaces(
            baseline["payload"],
            kind="http",
            http_status=last.status,
            **native_diagnostic,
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
                "QCURL_LC_CASE_ID": "p2_retry_501_sequence",
                "QCURL_LC_PROTO": proto,
                "QCURL_LC_REQ_ID": qcurl_req_id,
                "QCURL_LC_OBSERVE_HTTP_PORT": str(port),
            },
        )

        observed = observe_http_observed_list_for_id(observe_log, qcurl_req_id, expected_count=2)
        qcurl["payload"]["requests"] = [
            build_request_semantic(o.method, o.url, o.headers, b"") for o in observed
        ]
        qcurl["payload"]["server_responses"] = _501_response_items(
            observe_log, qcurl_req_id, qcurl["path"], "qcurl"
        )
        qcurl_attempt_2 = qcurl["path"].with_name("qcurl_attempt_2.data")
        qcurl_file = Path(qcurl["run_dir"]) / "download_0.data"
        if qcurl_file.read_bytes() != qcurl_attempt_2.read_bytes():
            raise AssertionError("QCurl 客户端最终响应不是第二次 501 的实收字节")
        qcurl["payload"]["client_attempts"] = [
            {"attempt": 1, "source": None, "body_len": None, "body_sha256": None},
            _client_501_attempt(qcurl_file, 2, artifact_dir=qcurl["path"].parent),
        ]
        last = observed[-1]
        qcurl["payload"]["request"] = build_request_semantic(last.method, last.url, last.headers, b"")
        qcurl["payload"]["response"]["status"] = last.status
        qcurl["payload"]["response"]["http_version"] = proto
        qcurl["payload"]["response"]["headers"] = last.response_headers
        qcurl_diagnostic = read_qcurl_diagnostics(qcurl)
        assert qcurl_diagnostic["http_code"] == last.status, "QCurl 诊断与该端末跳服务端状态不一致"
        qcurl["payload"]["diagnostics"] = qcurl_diagnostic
        apply_error_namespaces(
            qcurl["payload"],
            kind="http",
            http_status=last.status,
            curlcode=int(qcurl_diagnostic["curlcode"]),
            http_code=int(qcurl_diagnostic["http_code"]),
            network_error=int(qcurl_diagnostic["network_error"]),
            stage=qcurl_diagnostic["stage"],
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
                    "case_id": "p2_retry_501_sequence",
                    "case_variant": case_variant,
                    "proto": proto,
                    "baseline_req_id": baseline_req_id,
                    "qcurl_req_id": qcurl_req_id,
                    "observe_http_port": port,
                    "status_code": status_code,
                    "expected_observed_count": 2,
                },
            )
        raise
