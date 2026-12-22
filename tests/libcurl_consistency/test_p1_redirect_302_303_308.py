"""
P1: 302/303/308 redirect method and body observable consistency.
"""

from __future__ import annotations

import os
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
from tests.libcurl_consistency.pytest_support.compare import assert_artifacts_match
from tests.libcurl_consistency.pytest_support.observed import (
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


def _validated_body_fields(body_len: object, body_sha256: object, *, source: str) -> tuple[int, str]:
    """只接受服务端已完整读取正文的原始长度和摘要。"""
    if type(body_len) is not int or body_len < 0:
        raise AssertionError(f"{source} 正文长度缺失或非法：{body_len!r}")
    if not isinstance(body_sha256, str):
        raise AssertionError(f"{source} 正文摘要缺失或非法：{body_sha256!r}")
    if body_len == 0:
        # 空正文可能记录为空串或空字节的摘要；缺失仍是 None，不能归零。
        if body_sha256 not in ("", sha256_bytes(b"")):
            raise AssertionError(f"{source} 空正文摘要非法：{body_sha256!r}")
        return body_len, body_sha256
    if len(body_sha256) != 64 or any(
        char not in "0123456789abcdefABCDEF" for char in body_sha256
    ):
        raise AssertionError(f"{source} 正文摘要非法：{body_sha256!r}")
    return body_len, body_sha256


def _validated_request_body(observed) -> tuple[int, str]:
    return _validated_body_fields(
        observed.body_len,
        observed.body_sha256,
        source=f"服务端请求 {observed.method} {observed.url}",
    )


def _requests_from_observed(observed_list) -> list[dict]:
    requests = []
    for obs in observed_list:
        body_len, body_sha256 = _validated_request_body(obs)
        requests.append({
            **build_request_semantic(obs.method, obs.url, {}, b""),
            "body_len": body_len,
            "body_sha256": body_sha256,
        })
    return requests


def _responses_from_observed(observed_list, final_response, proto: str) -> list[dict]:
    out = []
    for idx, obs in enumerate(observed_list):
        is_last = idx == len(observed_list) - 1
        if is_last:
            body_len, body_sha256 = _validated_body_fields(
                final_response.get("body_len"),
                final_response.get("body_sha256"),
                source="客户端最终响应",
            )
        else:
            body_len, body_sha256 = 0, ""
        out.append({
            "status": int(obs.status),
            "http_version": proto,
            "headers": dict(obs.response_headers),
            "body_len": body_len,
            "body_sha256": body_sha256,
        })
    return out


@pytest.mark.parametrize(
    "case_id,status,method,post_redir,body_kind,expected_methods,allowed_exit_codes",
    [
        ("p1_redirect_302_post_to_get", 302, "POST", "default", "inline", ["POST", "GET"], {0}),
        ("p1_redirect_303_post_to_get", 303, "POST", "default", "inline", ["POST", "GET"], {0}),
        ("p1_redirect_308_post_seekable", 308, "POST", "all", "seekable", ["POST", "POST"], {0}),
        ("p1_redirect_308_put_seekable", 308, "PUT", "all", "seekable", ["PUT", "PUT"], {0}),
        ("p1_redirect_308_post_nonseekable", 308, "POST", "all", "nonseekable", ["POST"], {7}),
    ],
)
def test_p1_redirect_302_303_308_method_body(case_id, status, method, post_redir, body_kind, expected_methods, allowed_exit_codes, env, lc_observe_http):
    from tests.libcurl_consistency.pytest_support.baseline import run_libtest_case

    qt_path = require_qcurl_qttest()

    collect_logs = should_collect_service_logs()
    port = int(lc_observe_http["port"])
    observe_log = Path(str(lc_observe_http["log_file"]))

    suite = "p1_redirect_302_303_308"
    proto = "http/1.1"
    case_variant = f"lc_{case_id}_http_1.1"
    upload_size = 4096 if "nonseekable" in body_kind else 32
    body = b"x" * upload_size

    trace_base = f"lc_{uuid.uuid4().hex[:8]}_{case_id}"
    baseline_req_id = f"{trace_base}__baseline"
    qcurl_req_id = f"{trace_base}__qcurl"

    url = f"http://localhost:{port}/redir_{status}"
    baseline_url = _append_req_id(url, baseline_req_id)
    qcurl_url = _append_req_id(url, qcurl_req_id)
    resp_meta = {"status": 200, "http_version": proto, "headers": {}, "body": None}

    args = ["-V", proto, "--follow", "--max-redirs", "10", "--method", method]
    if post_redir != "default":
        args.extend(["--post-redir", post_redir])
    if body_kind == "inline":
        args.extend(["--data-size", str(upload_size)])
    else:
        args.extend(["--stream-body", "--data-size", str(upload_size)])
        if body_kind == "seekable":
            args.append("--seekable-body")
    args.append(baseline_url)

    try:
        observe_log.write_text("", encoding="utf-8")
        baseline = run_libtest_case(
            env=env,
            suite=suite,
            case=case_variant,
            client_name="cli_lc_http",
            args=args,
            request_meta={"method": method, "url": baseline_url, "headers": {}, "body": body},
            response_meta=resp_meta,
            download_count=1,
            allowed_exit_codes=allowed_exit_codes,
        )
        obs_list = observe_http_observed_list_for_id(observe_log, baseline_req_id, expected_count=len(expected_methods))
        assert [o.method for o in obs_list] == expected_methods
        baseline["payload"]["requests"] = _requests_from_observed(obs_list)
        baseline["payload"]["responses"] = _responses_from_observed(obs_list, baseline["payload"]["response"], proto)
        baseline["payload"]["request"] = baseline["payload"]["requests"][0]
        baseline["payload"]["response"]["status"] = obs_list[-1].status
        baseline["payload"]["response"]["http_version"] = proto
        baseline["payload"]["response"]["headers"] = dict(obs_list[-1].response_headers)
        if body_kind == "nonseekable":
            native_diagnostic = read_native_diagnostics(baseline)
            curlcode = int(native_diagnostic["curlcode"])
            http_code = int(native_diagnostic["http_code"])
            if (curlcode, http_code) != (65, 308):
                raise AssertionError(f"baseline diagnostic mismatch: {curlcode}/{http_code} (want 65/308)")
            if int(obs_list[0].body_len) != upload_size or obs_list[0].status != 308:
                raise AssertionError("baseline 308 must retain the server-received body and status")
            baseline["payload"]["native_diagnostic"] = native_diagnostic
            apply_error_namespaces(
                baseline["payload"],
                kind="redirect_replay",
                http_status=obs_list[-1].status,
                **native_diagnostic,
            )
        write_json(baseline["path"], baseline["payload"])

        observe_log.write_text("", encoding="utf-8")
        qcurl = run_qt_test(
            env=env,
            suite=suite,
            case=case_variant,
            qt_executable=qt_path,
            request_meta={"method": method, "url": qcurl_url, "headers": {}, "body": body},
            response_meta=resp_meta,
            download_count=1,
            case_env={
                "QCURL_LC_CASE_ID": case_id,
                "QCURL_LC_PROTO": proto,
                "QCURL_LC_REQ_ID": qcurl_req_id,
                "QCURL_LC_OBSERVE_HTTP_PORT": str(port),
                "QCURL_LC_UPLOAD_SIZE": str(upload_size),
            },
        )
        obs_list = observe_http_observed_list_for_id(observe_log, qcurl_req_id, expected_count=len(expected_methods))
        assert [o.method for o in obs_list] == expected_methods
        qcurl["payload"]["requests"] = _requests_from_observed(obs_list)
        qcurl["payload"]["responses"] = _responses_from_observed(obs_list, qcurl["payload"]["response"], proto)
        qcurl["payload"]["request"] = qcurl["payload"]["requests"][0]
        qcurl["payload"]["response"]["status"] = obs_list[-1].status
        qcurl["payload"]["response"]["http_version"] = proto
        qcurl["payload"]["response"]["headers"] = dict(obs_list[-1].response_headers)
        if body_kind == "nonseekable":
            qcurl_diagnostic = read_qcurl_diagnostics(qcurl)
            if (qcurl_diagnostic["curlcode"], qcurl_diagnostic["http_code"]) != (65, status):
                raise AssertionError(
                    f"QCurl {status} own diagnostic must independently be 65/{status}"
                )
            if qcurl_diagnostic["network_error"] != 203:
                raise AssertionError(
                    f"QCurl {status} Blocking error must be ReplayNotSupported (203)"
                )
            if int(obs_list[0].body_len) != upload_size or obs_list[0].status != 308:
                raise AssertionError("QCurl 308 must retain the server-received body and status")
            qcurl["payload"]["native_diagnostic"] = qcurl_diagnostic
            qcurl["payload"]["diagnostics"] = qcurl_diagnostic
            apply_error_namespaces(
                qcurl["payload"],
                kind="redirect_replay",
                http_status=obs_list[-1].status,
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
                logs={"observe_http_log": observe_log},
                meta={
                    "case_id": case_id,
                    "baseline_req_id": baseline_req_id,
                    "qcurl_req_id": qcurl_req_id,
                    "observe_http_port": port,
                },
            )
        raise
