"""
P2：TLS pinned public key 语义一致性。

复用 curl testenv 当前生成的服务端证书，不在运行时调用 openssl。
"""

from __future__ import annotations

import base64
import uuid
from pathlib import Path

import pytest
from cryptography import x509
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives import serialization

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
from tests.libcurl_consistency.pytest_support.capability_manifest import guard_planned_test
from tests.libcurl_consistency.pytest_support.compare import assert_artifacts_match
from tests.libcurl_consistency.pytest_support.tls_trace import isolate_tls_environment
from tests.libcurl_consistency.pytest_support.qcurl_runner import (
    read_qcurl_diagnostics,
    require_qcurl_qttest,
    run_qt_test,
)
from tests.libcurl_consistency.pytest_support.service_logs import collect_service_logs_for_case, should_collect_service_logs


def _tls_boundary(*, proto: str) -> dict[str, object]:
    return {
        "scheme": "https",
        "http_version": proto,
        "proxy_mode": "direct",
        "alpn": proto,
        "sni": "localhost",
        "client_cert": False,
        "pinning": "sha256_public_key",
        "verify_peer": True,
        "verify_host": True,
        "ca_cert": True,
    }


def _boundary_key(boundary: dict[str, object]) -> str:
    return ";".join(f"{key}={boundary[key]}" for key in sorted(boundary))


def _make_ctbp_payload(*, proto: str, mode: str) -> dict[str, object]:
    boundary = _tls_boundary(proto=proto)
    payload: dict[str, object] = {
        "schema": "qcurl-lc/ctbp@v1",
        "kind": "tls_boundary",
        "boundary": boundary,
        "boundary_key": _boundary_key(boundary),
        "expected_result": "pass" if mode == "match" else "tls_error",
    }
    if mode != "match":
        payload["expected_error_kind"] = "tls"
    return payload


def _pinned_public_key_for_cert(cert_path: Path) -> str:
    """Return libcurl-compatible sha256 public-key pin for the active test certificate."""
    try:
        cert = x509.load_pem_x509_certificate(cert_path.read_bytes())
        public_key_der = cert.public_key().public_bytes(
            serialization.Encoding.DER,
            serialization.PublicFormat.SubjectPublicKeyInfo,
        )
        digest = hashes.Hash(hashes.SHA256())
        digest.update(public_key_der)
        return "sha256//" + base64.b64encode(digest.finalize()).decode("ascii")
    except Exception as exc:
        pytest.fail(f"failed to derive pinned public key from {cert_path}: {exc}")


def _mutate_pinned(pinned: str) -> str:
    prefix = "sha256//"
    if not pinned.startswith(prefix):
        return "sha256//AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="
    b64 = pinned[len(prefix) :]
    if not b64:
        return "sha256//AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="
    chars = list(b64)
    for index in range(len(chars) - 1, -1, -1):
        if chars[index] == "=":
            continue
        chars[index] = "A" if chars[index] != "A" else "B"
        return prefix + "".join(chars)
    return "sha256//AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="


@pytest.mark.parametrize("mode", ["match", "mismatch"])
def test_p2_tls_pinned_public_key(mode: str, env, lc_logs, lc_observe_https, tmp_path, monkeypatch):
    isolate_tls_environment(monkeypatch)
    guard_planned_test(Path(__file__).name)
    qt_path = require_qcurl_qttest()

    collect_logs = should_collect_service_logs()
    port = int(lc_observe_https["port"])
    ca_cert = str(lc_observe_https["ca_cert"])
    observe_log = Path(str(lc_observe_https["log_file"]))
    pinned = _pinned_public_key_for_cert(Path(str(lc_observe_https["cert"])))

    if mode == "mismatch":
        pinned = _mutate_pinned(pinned)

    suite = "p2_tls"
    proto = "http/1.1"
    case_variant = f"lc_tls_pinned_public_key_{mode}"

    trace_base = f"lc_{uuid.uuid4().hex[:8]}_tls_pinned_{mode}"
    baseline_req_id = f"{trace_base}__baseline"
    qcurl_req_id = f"{trace_base}__qcurl"

    url = f"https://localhost:{port}/cookie"
    req_meta = {"method": "GET", "url": url, "headers": {}, "body": b""}
    if mode == "match":
        resp_meta = {"status": 200, "http_version": proto, "headers": {}, "body": b"cookie-ok\n"}
    else:
        resp_meta = {"status": 0, "http_version": "tls", "headers": {}, "body": None}

    try:
        baseline_args = ["-V", proto, "--secure", "--cainfo", ca_cert, "--pinned-public-key", pinned, url]
        baseline_marker = begin_tls_observation(observe_log)
        baseline = run_libtest_case(
            env=env,
            suite=suite,
            case=case_variant,
            client_name="cli_lc_http",
            args=baseline_args,
            request_meta=req_meta,
            response_meta=resp_meta,
            allowed_exit_codes={0, 6} if mode == "match" else {0, 6, 7},
        )
        if int(baseline["payload"].get("exit_code") or 0) == 6:
            pytest.fail("gate/planner should have excluded pinned public key case for this runtime")
        native_diagnostics = read_native_diagnostics(baseline)
        attach_tls_evidence(baseline, observe_log, baseline_marker, native_diagnostics)
        if mode != "match":
            # 从原生执行记录读取实际 pinning 诊断，不从用例名称推导。
            assert native_diagnostics["curlcode"] == 90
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
            "QCURL_LC_CASE_ID": "p2_tls_pinned_public_key_match" if mode == "match" else "p2_tls_pinned_public_key_mismatch",
            "QCURL_LC_PROTO": proto,
            "QCURL_LC_REQ_ID": qcurl_req_id,
            "QCURL_LC_OBSERVE_HTTPS_PORT": str(port),
            "QCURL_LC_CA_CERT_PATH": ca_cert,
            "QCURL_LC_PINNED_PUBLIC_KEY": pinned,
        }
        qcurl_marker = begin_tls_observation(observe_log)
        qcurl = run_qt_test(
            env=env,
            suite=suite,
            case=case_variant,
            qt_executable=qt_path,
            args=[],
            request_meta=req_meta,
            response_meta=resp_meta,
            case_env=qcurl_env,
        )
        qcurl_diagnostics = read_qcurl_diagnostics(qcurl)
        attach_tls_evidence(qcurl, observe_log, qcurl_marker, qcurl_diagnostics)
        if mode != "match":
            assert qcurl_diagnostics["curlcode"] == 90
            assert qcurl_diagnostics["http_code"] == 0
            assert baseline["payload"]["derived"]["tls_stages"]["origin_tls"]["outcome"] == "pin_rejected"
            assert qcurl["payload"]["derived"]["tls_stages"]["origin_tls"]["outcome"] == "pin_rejected"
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
                    "case_id": "p2_tls_pinned_public_key",
                    "mode": mode,
                    "baseline_req_id": baseline_req_id,
                    "qcurl_req_id": qcurl_req_id,
                    "observe_https_port": port,
                    "cert": str(lc_observe_https["cert"]),
                },
            )
        raise
