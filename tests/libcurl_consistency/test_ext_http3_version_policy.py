"""HTTP/3 fallback 与 Http3Only 的双端实际输入和结果对读。"""

from __future__ import annotations

import json
import os
import re
import shutil
import uuid
from pathlib import Path
from urllib.parse import urlsplit, urlunsplit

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
from tests.libcurl_consistency.pytest_support.observed import observe_http_observed_for_id
from tests.libcurl_consistency.pytest_support.qcurl_runner import (
    read_qcurl_diagnostics,
    require_qcurl_qttest,
    run_qt_test,
)


if os.environ.get("QCURL_LC_EXT", "").strip() != "1":
    pytest.skip("HTTP/3 version policy is ext-only", allow_module_level=True)


_SUITE = "ext_http3_version_policy"
_VERSION_RE = re.compile(
    r"^requested_http_version=(?P<requested>[a-z0-9./-]+) "
    r"negotiated_http_version=(?P<observed>[a-z0-9./-]+)$"
)


def _strip_query_id(url: str) -> str:
    parts = urlsplit(url)
    query = "&".join(
        item for item in parts.query.split("&") if item.partition("=")[0] != "id"
    )
    return urlunsplit((parts.scheme, parts.netloc, parts.path, query, parts.fragment))


def _native_version_observation(payload: dict) -> dict:
    lines = payload.get("stdout")
    if not isinstance(lines, list) or not all(isinstance(line, str) for line in lines):
        raise AssertionError("native HTTP-version stdout missing or invalid")
    matches = [_VERSION_RE.fullmatch(line.strip()) for line in lines]
    matches = [match for match in matches if match is not None]
    if len(matches) != 1:
        raise AssertionError("native output must contain one actual HTTP-version observation")
    observed = matches[0]["observed"]
    return {
        "requested": matches[0]["requested"],
        "observed": None if observed == "none" else observed,
    }


def _observed_ids(log_path: Path, req_id: str) -> list[dict]:
    if not log_path.exists():
        raise AssertionError(f"HTTP observation log missing: {log_path}")
    return [
        row
        for line in log_path.read_text(encoding="utf-8").splitlines()
        if line.strip()
        for row in [json.loads(line)]
        if row.get("id") == req_id
    ]


def _run_native_policy(env, case: str, url: str, requested: str, server: dict) -> dict:
    tls_args = []
    if urlsplit(url).scheme == "https":
        tls_args = ["--secure", "--cainfo", str(server["ca_cert"])]
    result = run_libtest_case(
        env=env,
        suite=_SUITE,
        case=case,
        client_name="cli_lc_http",
        args=[
            "-V", requested, *tls_args,
            "--connect-timeout-ms", "1000", "--timeout-ms", "4000", url,
        ],
        request_meta={"method": "GET", "url": url, "headers": {}, "body": b""},
        response_meta={"status": 0, "http_version": None, "headers": {}, "body": None},
        download_count=1,
        allowed_exit_codes={0, 7},
    )
    # LocalClient 的目录下一次运行会重建，先保留本次实际正文与响应头。
    raw_dir = Path(result["path"]).parent / "baseline_run"
    raw_dir.mkdir(parents=True, exist_ok=True)
    for name in ("download_0.data", "response_headers_0.data"):
        shutil.copyfile(Path(env.gen_dir) / "cli_lc_http" / name, raw_dir / name)
    return result


def _run_qcurl_policy(env, case: str, url: str, requested: str, server: dict) -> dict:
    case_env = {
        "QCURL_LC_CASE_ID": (
            "ext_http3_only_failure_http_1_1"
            if requested == "h3-only"
            else "ext_http3_fallback_to_http_1_1"
        ),
        "QCURL_LC_PROTO": requested,
        "QCURL_LC_TARGET_URL": url,
    }
    if urlsplit(url).scheme == "https":
        case_env["QCURL_LC_CA_CERT_PATH"] = str(server["ca_cert"])
    return run_qt_test(
        env=env,
        suite=_SUITE,
        case=case,
        qt_executable=require_qcurl_qttest(),
        request_meta={"method": "GET", "url": url, "headers": {}, "body": b""},
        response_meta={"status": 0, "http_version": None, "headers": {}, "body": None},
        download_count=1,
        case_env=case_env,
    )


def _record_policy_response(result, diagnostics, policy, log_path: Path, req_id: str) -> None:
    payload = result["payload"]
    payload["diagnostics"] = diagnostics
    payload["protocol"] = policy
    payload["response"]["status"] = diagnostics["http_code"]
    payload["response"]["http_version"] = policy["observed"]
    if diagnostics["http_code"] == 0:
        assert policy["observed"] is None
        assert not _observed_ids(log_path, req_id)
        payload["request"]["url"] = _strip_query_id(payload["request"]["url"])
        apply_error_namespaces(
            payload,
            kind="protocol",
            http_status=diagnostics["http_code"],
            curlcode=diagnostics["curlcode"],
            http_code=diagnostics["http_code"],
            network_error=diagnostics["network_error"],
            stage=diagnostics["stage"],
            contract="native",
        )
    else:
        obs = observe_http_observed_for_id(log_path, req_id)
        assert diagnostics["http_code"] == obs.status == 200
        assert policy["observed"] == "http/1.1"
        payload["request"] = build_request_semantic(obs.method, obs.url, dict(obs.headers), b"")
        payload["response"]["headers"] = dict(obs.response_headers)
    write_json(result["path"], payload)


def _exercise_policy_case(env, server: dict, scheme: str, requested: str) -> None:
    case = f"lc_http3_policy_{scheme}_{requested}"
    trace = f"lc_{uuid.uuid4().hex[:8]}_{case}"
    baseline_id = f"{trace}__baseline"
    qcurl_id = f"{trace}__qcurl"
    log_path = Path(str(server["log_file"]))
    url = f"{scheme}://localhost:{int(server['port'])}/empty_200"

    baseline = _run_native_policy(env, case, f"{url}?id={baseline_id}", requested, server)
    native_diagnostics = read_native_diagnostics(baseline)
    native_policy = _native_version_observation(baseline["payload"])
    assert native_policy["requested"] == requested
    _record_policy_response(baseline, native_diagnostics, native_policy, log_path, baseline_id)

    qcurl = _run_qcurl_policy(env, case, f"{url}?id={qcurl_id}", requested, server)
    qcurl_diagnostics = read_qcurl_diagnostics(qcurl)
    qcurl_policy = json.loads(
        (qcurl["run_dir"] / "http_version_policy.json").read_text(encoding="utf-8")
    )
    assert qcurl_policy["requested"] == requested
    _record_policy_response(qcurl, qcurl_diagnostics, qcurl_policy, log_path, qcurl_id)

    if requested == "h3-only":
        # 这里是各端独立断言；预期值不参与采集或工件生成。
        expected_curlcode = 3 if scheme == "http" else 7
        assert native_diagnostics["curlcode"] == expected_curlcode
        assert qcurl_diagnostics["curlcode"] == expected_curlcode
        assert qcurl_diagnostics["network_error"] != 0
        assert native_diagnostics["http_code"] == qcurl_diagnostics["http_code"] == 0
        assert baseline["payload"]["response"]["body_len"] == 0
        assert qcurl["payload"]["response"]["body_len"] == 0
        assert not _observed_ids(log_path, baseline_id)
        assert not _observed_ids(log_path, qcurl_id)
    else:
        assert native_diagnostics["curlcode"] == 0
        assert qcurl_diagnostics["curlcode"] == 0
        assert qcurl_diagnostics["network_error"] == 0
    assert_artifacts_match(baseline["path"], qcurl["path"])


def test_ext_http3_fallback_and_only_failure_http_1_1(env, lc_observe_http, lc_observe_https):
    guard_planned_test("test_ext_http3_version_policy.py")
    for scheme, server in (("http", lc_observe_http), ("https", lc_observe_https)):
        for requested in ("h3", "h3-only"):
            _exercise_policy_case(env, server, scheme, requested)
