from __future__ import annotations

from dataclasses import replace
import json
from pathlib import Path
import subprocess
import sys
from types import SimpleNamespace

import pytest

from tests.libcurl_consistency import run_gate
from tests.libcurl_consistency.pytest_support.qcurl_runner import run_qt_test


def _cfg(tmp_path: Path) -> run_gate.GateConfig:
    return run_gate.GateConfig(
        repo_root=tmp_path,
        qcurl_build_dir=tmp_path / "build",
        curl_build_dir=tmp_path / "build" / "curl",
        capability_manifest=tmp_path / "capabilities.json",
        suite="p0",
        build=False,
        with_ext=False,
        junit_xml=tmp_path / "reports" / "junit.xml",
        json_report=tmp_path / "reports" / "report.json",
        qt_timeout_s=90,
    )


def test_parse_junit_counts_handles_missing_file(tmp_path) -> None:
    result = run_gate._parse_junit_counts(tmp_path / "missing.xml")

    assert result["exists"] is False
    assert result["tests"] == 0


def test_parse_junit_counts_reports_parse_failure(tmp_path) -> None:
    junit = tmp_path / "junit.xml"
    junit.write_text("<testsuite>", encoding="utf-8")

    result = run_gate._parse_junit_counts(junit)

    assert result["exists"] is True
    assert "parse_error" in result


def test_parse_junit_counts_reads_testsuite_attributes(tmp_path) -> None:
    junit = tmp_path / "junit.xml"
    junit.write_text('<testsuite tests="3" failures="1" errors="0" skipped="2"/>', encoding="utf-8")

    assert run_gate._parse_junit_counts(junit) == {
        "exists": True,
        "tests": 3,
        "failures": 1,
        "errors": 0,
        "skipped": 2,
    }


def test_artifact_schema_check_finds_missing_required_fields(tmp_path) -> None:
    cfg = _cfg(tmp_path)
    artifact_dir = tmp_path / "curl" / "tests" / "http" / "gen" / "artifacts" / "p0" / "case"
    artifact_dir.mkdir(parents=True)
    bad = artifact_dir / "baseline.json"
    bad.write_text(json.dumps({"schema": "qcurl-lc/artifacts@v1"}), encoding="utf-8")

    result = run_gate._postflight_artifacts_schema_check(cfg, since_ts=0.0)

    assert result["scanned_files"] == 1
    assert result["violations"]
    assert result["violations"][0]["reason"] == "runner missing or invalid"


def test_redaction_scan_detects_sensitive_token(tmp_path) -> None:
    cfg = _cfg(tmp_path)
    report = tmp_path / "reports" / "leak.txt"
    report.parent.mkdir()
    report.write_text("Authorization: Bearer abc\n", encoding="utf-8")

    result = run_gate._postflight_redaction_scan(cfg, since_ts=0.0)

    assert result["scanned_files"] == 1
    assert result["violations"]


def test_http3_preflight_required_records_missing_toolchain(tmp_path) -> None:
    cfg = _cfg(tmp_path)
    gate_env: dict[str, str] = {}

    result = run_gate._evaluate_http3_preflight(
        replace(cfg, with_ext=True),
        gate_env,
        require_http3_enabled=True,
    )

    assert "missing_h3_server" in result["violations"]
    assert "missing_curl_bin" in result["violations"]
    overrides = result["planner_overrides"]
    assert overrides["test_ext_http3_success_h3.py"]["enabled"] is False


def test_preflight_required_inputs_fails_before_empty_pytest_plan(tmp_path) -> None:
    cfg = _cfg(tmp_path)
    report: dict[str, object] = {}
    gate_env = {"QCURL_QTTEST": str(tmp_path / "build" / "tests" / "missing")}

    with pytest.raises(RuntimeError, match="QCURL_QTTEST binary missing"):
        run_gate._preflight_required_inputs(cfg, gate_env, [], report)


def test_run_gate_script_help_imports_helpers_from_repo_root() -> None:
    script = Path(__file__).with_name("run_gate.py")

    proc = subprocess.run(
        [sys.executable, str(script), "--help"],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )

    assert proc.returncode == 0
    assert "--suite" in proc.stdout


def test_http_observe_server_script_help_imports_helpers_from_repo_root() -> None:
    script = Path(__file__).with_name("http_observe_server.py")

    proc = subprocess.run(
        [sys.executable, str(script), "--help"],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )

    assert proc.returncode == 0
    assert "observable HTTP server" in proc.stdout


_QT_PASSED = (
    "PASS   : TestLibcurlConsistency::initTestCase()\n"
    "PASS   : TestLibcurlConsistency::testCase()\n"
    "PASS   : TestLibcurlConsistency::cleanupTestCase()\n"
    "Totals: 3 passed, 0 failed, 0 skipped, 0 blacklisted, 1ms\n"
)


def _run_qt_output_fixture(tmp_path, monkeypatch, output: str, returncode: int = 0):
    monkeypatch.setenv("QCURL_LC_ARTIFACTS_DIR", str(tmp_path / "artifacts"))
    monkeypatch.delenv("QCURL_LC_OUT_DIR", raising=False)
    return run_qt_test(
        env=SimpleNamespace(gen_dir=tmp_path, test_timeout=10),
        suite="runner",
        case="completed_case",
        qt_executable=Path(sys.executable),
        args=["-c", f"import sys; print({output!r}, end=''); sys.exit({returncode})"],
        request_meta={"method": "GET", "url": "http://example.test/"},
        response_meta={"status": 200, "http_version": "http/1.1", "body": b"ok"},
    )


def test_qt_runner_accepts_completed_case_with_diagnostic_statistics(tmp_path, monkeypatch) -> None:
    output = _QT_PASSED + "ThreadSanitizer: Matched 1 suppressions (pid=123):\n"

    result = _run_qt_output_fixture(tmp_path, monkeypatch, output)

    payload = json.loads(result["path"].read_text(encoding="utf-8"))
    assert payload["response"]["body_len"] == 2
    assert payload["stdout"] == output.splitlines()


@pytest.mark.parametrize(
    "output",
    [
        "",
        "testCase()\n",
        _QT_PASSED.replace("TestLibcurlConsistency::testCase()", "OtherTest::testCase()"),
        _QT_PASSED.replace("3 passed", "2 passed"),
        _QT_PASSED.replace("0 failed", "1 failed"),
        _QT_PASSED.replace("0 skipped", "1 skipped"),
        _QT_PASSED.replace("0 blacklisted", "1 blacklisted"),
        _QT_PASSED.replace(", 0 blacklisted", ""),
        _QT_PASSED + "Totals: 3 passed, 0 failed, 0 skipped, 0 blacklisted, 2ms\n",
    ],
    ids=[
        "empty", "functions-only", "wrong-target", "incomplete-run", "failure",
        "skip", "blacklist", "partial-totals", "duplicate-totals",
    ],
)
def test_qt_runner_rejects_missing_or_incomplete_execution(tmp_path, monkeypatch, output) -> None:
    with pytest.raises(RuntimeError):
        _run_qt_output_fixture(tmp_path, monkeypatch, output)

    assert not list((tmp_path / "artifacts").rglob("qcurl.json"))


def test_qt_runner_preserves_nonzero_exit_even_after_pass_output(tmp_path, monkeypatch) -> None:
    with pytest.raises(RuntimeError, match=r"Qt Test failed \(66\)"):
        _run_qt_output_fixture(tmp_path, monkeypatch, _QT_PASSED, returncode=66)


@pytest.mark.parametrize(
    "stdout,stderr,expected",
    [
        ([], ["curlcode=56 http_code=0"], (56, 0, None)),
        (["curlcode=48 http_code=0 stage=configuration"], [], (48, 0, "configuration")),
        ([], ["forced unsupported option: CURLOPT_PROXY_SSL_CIPHER_LIST"], (None, None, "configuration")),
        ([], [], None),
        ([], ["curlcode=28 http_code=0", "curlcode=28 http_code=0"], None),
        (["curlcode=0 http_code=200"], ["curlcode=0 http_code=200"], None),
        ([], ["curlcode=-1 http_code=0"], None),
        ([], ["curlcode=28"], None),
        ([], ["curlcode=true http_code=0"], None),
    ],
)
def test_native_diagnostics_requires_actual_unique_output(stdout, stderr, expected) -> None:
    from tests.libcurl_consistency.pytest_support.artifacts import read_native_diagnostics

    result = {"payload": {"stdout": stdout, "stderr": stderr, "exit_code": 7}}
    if expected is None:
        with pytest.raises(AssertionError):
            read_native_diagnostics(result)
    else:
        diagnostics = read_native_diagnostics(result)
        assert (diagnostics["curlcode"], diagnostics["http_code"], diagnostics["stage"]) == expected
        assert diagnostics["network_error"] is None


def _diagnostic_pair(contract="native"):
    from tests.libcurl_consistency.pytest_support.artifacts import apply_error_namespaces

    kind, native, qcurl = {
        "native": ("tls", (56, 0), (56, 0, 1056)),
        "direct_cancel": ("cancel", (42, 200), (None, 200, 42)),
        "url_preflight": ("url", (3, 0), (None, 0, 3)),
        "proxy_tls_configuration": ("proxy_tls", (None, None), (None, 0, 3)),
    }[contract]
    result = []
    for runner, values in (("libcurl", native), ("qcurl", qcurl)):
        payload = {
            "schema": "qcurl-lc/artifacts@v1", "runner": runner,
            "request": {"method": "GET", "url": "/", "headers": {},
                        "body_len": 0, "body_sha256": ""},
            "response": {"status": values[1] or 0, "http_version": "http/1.1", "headers": {},
                         "body_len": 0, "body_sha256": ""},
        }
        apply_error_namespaces(
            payload, kind=kind, http_status=values[1], curlcode=values[0],
            http_code=values[1], network_error=values[2] if runner == "qcurl" else None,
            stage="configuration" if contract == "proxy_tls_configuration" and runner == "libcurl" else None,
            contract=contract,
        )
        result.append(payload)
    return result


@pytest.mark.parametrize(
    "field,value",
    [("curlcode", "missing"), ("http_code", "missing"), ("http_status", "missing"),
     ("stage", "missing"), ("network_error", "missing"), ("curlcode", True),
     ("curlcode", "56"), ("curlcode", -1), ("curlcode", None),
     ("network_error", False), ("stage", ""), ("stage", 35)],
)
def test_diagnostic_schema_and_compare_reject_common_missing_fields(tmp_path, field, value) -> None:
    from tests.libcurl_consistency.pytest_support.compare_sections import _compare_errors
    from tests.libcurl_consistency.pytest_support.gate_postflight import _artifact_violations

    baseline, qcurl = _diagnostic_pair()
    assert _compare_errors(baseline, qcurl) == []
    for payload in (baseline, qcurl):
        if value == "missing":
            payload["observed"]["error"].pop(field)
        else:
            payload["observed"]["error"][field] = value
    path = tmp_path / "qcurl.json"
    path.write_text(json.dumps(qcurl), encoding="utf-8")
    reasons = _artifact_violations(path, tmp_path, "qcurl-lc/artifacts@v1")
    assert any(f"observed.error.{field}" in item["reason"] for item in reasons)
    assert any(f"observed.error.{field}" in diff for diff in _compare_errors(baseline, qcurl))


@pytest.mark.parametrize("contract", ["native", "direct_cancel", "url_preflight", "proxy_tls_configuration"])
@pytest.mark.parametrize("mutation", ["native_code", "qt_code", "label_only", "labels_with_wrong_code", "stage", "namespaces"])
def test_diagnostic_contracts_keep_native_code_and_label_checks(contract, mutation) -> None:
    from tests.libcurl_consistency.pytest_support.compare_sections import _compare_errors

    baseline, qcurl = _diagnostic_pair(contract)
    assert _compare_errors(baseline, qcurl) == []
    if mutation == "native_code":
        baseline["observed"]["error"]["curlcode"] = 28
    elif mutation == "qt_code":
        qcurl["observed"]["error"]["curlcode"] = 28
    elif mutation == "label_only":
        qcurl["derived"]["error"]["kind"] = "timeout"
    elif mutation == "labels_with_wrong_code":
        qcurl["observed"]["error"]["curlcode"] = 28
        for payload in (baseline, qcurl):
            payload["derived"]["error"]["kind"] = "tls"
    elif mutation == "stage":
        baseline["observed"]["error"]["stage"] = "configuration"
        qcurl["observed"]["error"]["stage"] = "transfer"
    else:
        for payload in (baseline, qcurl):
            payload.pop("observed")
            payload.pop("derived")
    assert _compare_errors(baseline, qcurl)


@pytest.mark.parametrize("case,section", [
    ("p2_fixed_http_errors/lc_status_404_http_1.1", "error"),
    ("p2_pause_resume_strict/p2_pause_resume_strict_h2", "pause_resume_strict"),
    ("p2_backpressure_contract/p2_backpressure_contract_h2", "backpressure_contract"),
    ("p2_tls_tunnel/lc_tls_tunnel_https_success", "tls"),
])
def test_postflight_uses_case_contract_when_both_sides_drop_section(tmp_path, case, section):
    from tests.libcurl_consistency.test_compare_unit import _payload
    from tests.libcurl_consistency.pytest_support.compare import compare_artifacts
    from tests.libcurl_consistency.pytest_support.gate_postflight import _artifact_violations
    directory = tmp_path / case
    directory.mkdir(parents=True)
    paths = []
    for name, runner in (("baseline", "libcurl"), ("qcurl", "qcurl")):
        data = _payload()
        data.update(schema="qcurl-lc/artifacts@v1", runner=runner)
        # JSON 的自述不能把一个必需观测改称 smoke 或删去合同。
        data["gate_evidence"] = {"pytest_nodeid": "forged", "required_fields": []}
        path = directory / f"{name}.json"
        path.write_text(json.dumps(data), encoding="utf-8")
        paths.append(path)
        reasons = _artifact_violations(path, tmp_path, "qcurl-lc/artifacts@v1")
        assert any(section in item["reason"] for item in reasons), reasons
    assert not compare_artifacts(*paths)[0]


def test_manifest_recompares_actual_pair_with_planned_node_contract(tmp_path):
    from tests.libcurl_consistency.test_compare_unit import _payload
    from tests.libcurl_consistency.pytest_support.artifacts import apply_error_namespaces
    from tests.libcurl_consistency.pytest_support.contract_map import comparison_contract
    from tests.libcurl_consistency.pytest_support.gate_artifact_manifest import scan_artifacts
    node = "tests/libcurl_consistency/test_p2_fixed_http_errors.py::test_p2_fixed_http_errors[404]"
    case = "p2_fixed_http_errors/lc_status_404_http_1.1"
    directory = tmp_path / case
    directory.mkdir(parents=True)
    for name, runner in (("baseline", "libcurl"), ("qcurl", "qcurl")):
        data = _payload()
        data.update(schema="qcurl-lc/artifacts@v1", runner=runner)
        data["response"]["status"] = 404
        data["gate_evidence"] = {"run_id": "unit", "execution_token": "token", "pytest_nodeid": node}
        apply_error_namespaces(data, kind="http", http_status=404, http_code=404,
                               curlcode=0, network_error=401 if runner == "qcurl" else None)
        (directory / f"{name}.json").write_text(json.dumps(data), encoding="utf-8")
    violations = []
    scan_artifacts(tmp_path, run_id="unit", execution_token="token", expected_identity={},
                   planned_nodeids={node}, file_evidence_types={},
                   node_contracts={node: comparison_contract(node, case)}, violations=violations)
    assert any(item["code"] == "artifact_observation_mismatch"
               and "network_error" in item["detail"] for item in violations), violations


@pytest.mark.parametrize("authenticated", [True, False])
def test_proxy_connect_challenge_preserves_connection_for_authentication(tmp_path, authenticated):
    import base64
    import socket
    import threading
    from tests.libcurl_consistency.http_proxy_server import ProxyServer

    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen()
    listener.settimeout(2)
    target = f"127.0.0.1:{listener.getsockname()[1]}"
    proxy = ProxyServer("127.0.0.1", 0, tmp_path / "proxy.jsonl",
                        username="local", password="local-fixture")
    client, connection = socket.socketpair()
    client.settimeout(2)
    worker = threading.Thread(target=proxy._handle_conn, args=(connection, ("local", 0)))
    worker.start()
    upstream = None
    try:
        client.sendall(f"CONNECT {target} HTTP/1.1\r\nHost: {target}\r\n\r\n".encode())
        status, headers = proxy._read_request_head(client)
        assert status.startswith("HTTP/1.1 407")
        assert headers.get("Connection", "").lower() != "close"
        value = "local:local-fixture" if authenticated else "local:wrong-fixture"
        token = base64.b64encode(value.encode()).decode()
        client.sendall((f"CONNECT {target} HTTP/1.1\r\nHost: {target}\r\n"
                        f"Proxy-Authorization: Basic {token}\r\n\r\n").encode())
        status, _ = proxy._read_request_head(client)
        assert status.startswith("HTTP/1.1 200" if authenticated else "HTTP/1.1 407")
        if authenticated:
            upstream, _ = listener.accept()
            upstream.settimeout(2)
            client.sendall(b"independent-tunnel-bytes")
            assert upstream.recv(32) == b"independent-tunnel-bytes"
    finally:
        client.close()
        if upstream is not None:
            upstream.close()
        listener.close()
        worker.join(timeout=3)
    assert not worker.is_alive()
    records = [json.loads(line) for line in (tmp_path / "connect_events.jsonl").read_text().splitlines()]
    assert [row["status"] for row in records] == [407, 200 if authenticated else 407]


@pytest.mark.parametrize("mutation", ["missing_peak", "overflow", "pause_order", "paused_growth"])
def test_postflight_rejects_internal_flow_contradictions(tmp_path, mutation):
    from tests.libcurl_consistency.test_compare_unit import _backpressure_payload, _strict_pause_payload
    from tests.libcurl_consistency.pytest_support.gate_postflight import _artifact_violations
    backpressure = mutation in {"missing_peak", "overflow"}
    payload = _backpressure_payload() if backpressure else _strict_pause_payload()
    case = ("p2_backpressure_contract/p2_backpressure_contract_h2" if backpressure
            else "p2_pause_resume_strict/p2_pause_resume_strict_h2")
    path = tmp_path / case / "qcurl.json"
    path.parent.mkdir(parents=True)
    payload.update(schema="qcurl-lc/artifacts@v1", runner="qcurl")
    path.write_text(json.dumps(payload), encoding="utf-8")
    assert not _artifact_violations(path, tmp_path, payload["schema"])
    if mutation == "missing_peak":
        payload["backpressure_contract"].pop("peak_buffered_bytes")
    elif mutation == "overflow":
        payload["backpressure_contract"]["peak_buffered_bytes"] = 32769
    else:
        events = payload["pause_resume_strict"]["events"]
        if mutation == "pause_order":
            events[3]["type"], events[4]["type"] = events[4]["type"], events[3]["type"]
        else:
            events[4]["bytes_delivered_total"] += 1
    path.write_text(json.dumps(payload), encoding="utf-8")
    assert _artifact_violations(path, tmp_path, payload["schema"])
