"""P2：HTTPS proxy 的验证、CA、最低 TLS、密码套件和 Fail 策略成对证据。"""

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
from tests.libcurl_consistency.pytest_support.observed import proxy_observed_for_log
from tests.libcurl_consistency.pytest_support.qcurl_runner import (
    read_qcurl_diagnostics,
    require_qcurl_qttest,
    run_qt_test,
)


_TLS12_CIPHER = "ECDHE-RSA-AES256-GCM-SHA384"


@pytest.mark.parametrize(
    "mode",
    [
        "success",
        "success_no_peer",
        "success_no_host",
        "fail_no_ca",
        "fail_invalid_cipher",
        "fail_unsupported_policy",
    ],
)
def test_p2_https_proxy_tls(mode, env, lc_https_proxy, lc_observe_http, monkeypatch):
    isolate_tls_environment(monkeypatch)
    proxy_port = int(lc_https_proxy["port"])
    proxy_log = Path(str(lc_https_proxy["log_file"]))
    origin_port = int(lc_observe_http["port"])
    origin_log = Path(str(lc_observe_http["log_file"]))
    proxy_url = f"https://127.0.0.1:{proxy_port}"
    base_url = f"http://localhost:{origin_port}/cookie"
    trace = f"lc_{uuid.uuid4().hex[:8]}_proxy_tls_{mode}"
    baseline_id = f"{trace}__baseline"
    qcurl_id = f"{trace}__qcurl"
    suite = "p2_proxy_tls"
    case_variant = f"lc_https_proxy_tls_{mode}"
    expect_success = mode.startswith("success")
    verify_peer = mode != "success_no_peer"
    verify_host = mode != "success_no_host"
    response = {
        "status": 200 if expect_success else 0,
        "http_version": "http/1.1" if expect_success else "tls",
        "headers": {},
        "body": None,
    }

    baseline_args = [
        "-V",
        "http/1.1",
        "--proxy",
        proxy_url,
        "--proxy-type",
        "https",
        "--proxy-user",
        str(lc_https_proxy["username"]),
        "--proxy-pass",
        str(lc_https_proxy["password"]),
        "--proxy-secure",
        "--proxy-tls-min",
        "tls1.2",
        "--proxy-cipher-list",
        _TLS12_CIPHER,
    ]
    if not verify_peer:
        baseline_args.append("--proxy-no-verify-peer")
    if not verify_host:
        baseline_args.append("--proxy-no-verify-host")
    if mode != "fail_no_ca":
        baseline_args.extend(["--proxy-cainfo", str(lc_https_proxy["ca_cert"])])
    if mode == "fail_invalid_cipher":
        invalid_index = baseline_args.index(_TLS12_CIPHER)
        baseline_args[invalid_index] = "QCURL-INVALID-CIPHER"
    if mode == "fail_unsupported_policy":
        baseline_args.extend(["--force-unsupported-option", "CURLOPT_PROXY_SSL_CIPHER_LIST"])
    baseline_args.append(f"{base_url}?id={baseline_id}")

    proxy_log.write_text("", encoding="utf-8")
    baseline_marker = begin_tls_observation(proxy_log)
    baseline_origin_marker = begin_tls_observation(origin_log)
    baseline = run_libtest_case(
        env=env,
        suite=suite,
        case=case_variant,
        client_name="cli_lc_http",
        args=baseline_args,
        request_meta={"method": "GET", "url": base_url, "headers": {}, "body": b""},
        response_meta=response,
        download_count=1 if expect_success else None,
        allowed_exit_codes={0} if expect_success else {6, 7, 35, 58},
    )
    native_diagnostics = read_native_diagnostics(baseline)
    attach_tls_evidence(baseline, proxy_log, baseline_marker, native_diagnostics, role="proxy",
                        extra_windows={"origin": (origin_log, baseline_origin_marker)})
    contract = "proxy_tls_configuration" if mode == "fail_unsupported_policy" else None
    expected_http_code = None if mode == "fail_unsupported_policy" else (200 if expect_success else 0)
    assert native_diagnostics["http_code"] == expected_http_code
    if mode == "fail_unsupported_policy":
        assert native_diagnostics["curlcode"] is None, native_diagnostics
        assert native_diagnostics["stage"] == "configuration", native_diagnostics
        assert not any(
            event["event"] == "tls_start"
            for event in baseline["payload"]["observed"]["tls"]["servers"]["proxy"]["tls_events"]
        )
    apply_error_namespaces(
        baseline["payload"], kind="none" if expect_success else "proxy_tls",
        http_status=native_diagnostics["http_code"], contract=contract, **native_diagnostics,
    )
    if expect_success:
        baseline_proxy = proxy_observed_for_log(proxy_log, method="GET")

    proxy_log.write_text("", encoding="utf-8")
    qcurl_env = {
        "QCURL_LC_CASE_ID": "p2_proxy_tls_success" if expect_success else "p2_proxy_tls_failure",
        "QCURL_LC_PROTO": "http/1.1",
        "QCURL_LC_PROXY_PORT": str(proxy_port),
        "QCURL_LC_PROXY_HOST": "127.0.0.1",
        "QCURL_LC_PROXY_USER": str(lc_https_proxy["username"]),
        "QCURL_LC_PROXY_PASS": str(lc_https_proxy["password"]),
        "QCURL_LC_PROXY_TARGET_URL": f"{base_url}?id={qcurl_id}",
        "QCURL_LC_PROXY_TLS_MIN_VERSION": "tls1.2",
        "QCURL_LC_PROXY_TLS_CIPHER_LIST": _TLS12_CIPHER,
        "QCURL_LC_PROXY_TLS13_CIPHERS": "",
        "QCURL_LC_PROXY_VERIFY_PEER": "1" if verify_peer else "0",
        "QCURL_LC_PROXY_VERIFY_HOST": "1" if verify_host else "0",
    }
    if mode == "fail_invalid_cipher":
        qcurl_env["QCURL_LC_PROXY_TLS_CIPHER_LIST"] = "QCURL-INVALID-CIPHER"
    if mode == "fail_unsupported_policy":
        qcurl_env["QCURL_TEST_FORCE_CAPABILITY_ERROR"] = "CURLOPT_PROXY_SSL_CIPHER_LIST"
    if mode != "fail_no_ca":
        qcurl_env["QCURL_LC_PROXY_CA_CERT_PATH"] = str(lc_https_proxy["ca_cert"])
    qcurl_marker = begin_tls_observation(proxy_log)
    qcurl_origin_marker = begin_tls_observation(origin_log)
    qcurl = run_qt_test(
        env=env,
        suite=suite,
        case=case_variant,
        qt_executable=require_qcurl_qttest(),
        request_meta={"method": "GET", "url": base_url, "headers": {}, "body": b""},
        response_meta=response,
        download_count=1 if expect_success else None,
        case_env=qcurl_env,
    )
    qcurl_diagnostics = read_qcurl_diagnostics(qcurl)
    attach_tls_evidence(qcurl, proxy_log, qcurl_marker, qcurl_diagnostics, role="proxy",
                        extra_windows={"origin": (origin_log, qcurl_origin_marker)})
    if expect_success:
        assert qcurl_diagnostics["network_error"] == 0
    else:
        assert qcurl_diagnostics["network_error"] != 0
    if mode == "fail_unsupported_policy":
        assert qcurl_diagnostics["stage"] in (None, "configuration"), qcurl_diagnostics
        assert not any(
            event["event"] == "tls_start"
            for event in qcurl["payload"]["observed"]["tls"]["servers"]["proxy"]["tls_events"]
        )
        assert not qcurl["payload"]["observed"]["tls"]["servers"]["proxy"]["requests"]
        # Qt 尚无配置失败点采集；error=3 和没有连接只能约束行为，不能证明阶段。
        assert qcurl["payload"]["derived"]["tls_stages"]["proxy_tls"]["outcome"] is None
    if mode == "fail_no_ca":
        assert native_diagnostics["curlcode"] == 60, native_diagnostics
        assert qcurl_diagnostics["curlcode"] == 60, qcurl_diagnostics
        # 服务端可能已有 TLS 活动；证书拒绝阶段仅由该客户端 trace 证明。
        assert not baseline["payload"]["observed"]["tls"]["servers"]["proxy"]["requests"]
        assert not qcurl["payload"]["observed"]["tls"]["servers"]["proxy"]["requests"]
        assert baseline["payload"]["derived"]["tls_stages"]["proxy_tls"]["outcome"] == "certificate_rejected"
        assert qcurl["payload"]["derived"]["tls_stages"]["proxy_tls"]["outcome"] == "certificate_rejected"
    assert qcurl_diagnostics["http_code"] == (200 if expect_success else 0)
    apply_error_namespaces(
        qcurl["payload"], kind="none" if expect_success else "proxy_tls",
        http_status=qcurl_diagnostics["http_code"], contract=contract,
        curlcode=qcurl_diagnostics["curlcode"],
        http_code=qcurl_diagnostics["http_code"],
        network_error=qcurl_diagnostics["network_error"],
        stage=qcurl_diagnostics["stage"],
    )
    if expect_success:
        for result in (baseline, qcurl):
            stage = result["payload"]["derived"]["tls_stages"]["proxy_tls"]
            assert stage["outcome"] == "established", stage
            if mode == "success_no_peer":
                trace = result["payload"]["observed"]["tls"]["client"]["trace"]
                assert any(row["text"] == "SSL certificate verification failed, continuing anyway!"
                           for row in trace), trace
                assert stage["certificate_verified"] is False, stage
        qcurl_proxy = proxy_observed_for_log(proxy_log, method="GET")
        assert baseline_proxy.tls.get("version") == "TLSv1.2"
        assert qcurl_proxy.tls.get("version") == "TLSv1.2"
        assert baseline_proxy.tls.get("cipher") == _TLS12_CIPHER
        assert qcurl_proxy.tls.get("cipher") == _TLS12_CIPHER
        baseline["payload"]["transport"] = {"proxy_tls": baseline_proxy.tls}
        qcurl["payload"]["transport"] = {"proxy_tls": qcurl_proxy.tls}

    write_json(baseline["path"], baseline["payload"])
    write_json(qcurl["path"], qcurl["payload"])
    assert_artifacts_match(baseline["path"], qcurl["path"])


_TUNNEL_CASES = [(scheme, mode) for scheme in ("http", "https")
                 for mode in ("success", "connect_rejected", "origin_no_ca", "origin_http_error")]
_TUNNEL_CASES.append(("https", "proxy_no_ca"))


def _tunnel_options(proxy: dict, origin: dict, scheme: str, mode: str, url: str):
    secret = str(proxy["password"])
    if mode == "connect_rejected":
        secret = "incorrect-test-credential"
    endpoint = f"{scheme}://127.0.0.1:{proxy['port']}"
    args = ["-V", "http/1.1", "--secure", "--proxy", endpoint,
            "--proxy-type", scheme, "--proxy-user", str(proxy["username"]),
            "--proxy-pass", secret]
    config = {"QCURL_LC_CASE_ID": "p2_tls_tunnel", "QCURL_LC_TLS_TRACE": "1",
              "QCURL_LC_PROXY_SCHEME": scheme, "QCURL_LC_PROXY_HOST": "127.0.0.1",
              "QCURL_LC_PROXY_PORT": str(proxy["port"]),
              "QCURL_LC_PROXY_USER": str(proxy["username"]), "QCURL_LC_PROXY_PASS": secret,
              "QCURL_LC_CA_CERT_PATH": "", "QCURL_LC_PROXY_CA_CERT_PATH": ""}
    if mode != "origin_no_ca":
        args.extend(["--cainfo", str(origin["ca_cert"])])
        config["QCURL_LC_CA_CERT_PATH"] = str(origin["ca_cert"])
    if scheme == "https":
        args.append("--proxy-secure")
        if mode != "proxy_no_ca":
            args.extend(["--proxy-cainfo", str(proxy["ca_cert"])])
            config["QCURL_LC_PROXY_CA_CERT_PATH"] = str(proxy["ca_cert"])
    args.append(url)
    return args, config


def _check_tunnel_result(result: dict, diagnostic: dict, *, mode: str) -> None:
    expected_status = 404 if mode == "origin_http_error" else (200 if mode == "success" else 0)
    assert diagnostic["http_code"] == expected_status, diagnostic
    if mode in {"origin_no_ca", "proxy_no_ca"}:
        assert diagnostic["curlcode"] == 60, diagnostic
    elif mode == "connect_rejected":
        assert diagnostic["curlcode"] not in (None, 0), diagnostic
        stage = result["payload"]["derived"]["tls_stages"]["connect"]
        assert stage["http_code"] == 407, stage
    else:
        assert diagnostic["curlcode"] == 0, diagnostic
    result["payload"]["response"]["status"] = diagnostic["http_code"]
    result["payload"]["response"]["http_version"] = "http/1.1" if expected_status else None
    kind = "none" if mode == "success" else ("http" if expected_status else "tls")
    apply_error_namespaces(result["payload"], kind=kind, http_status=diagnostic["http_code"],
                           **{key: diagnostic[key] for key in
                              ("curlcode", "http_code", "network_error", "stage")})
    write_json(result["path"], result["payload"])


@pytest.mark.parametrize("scheme,mode", _TUNNEL_CASES,
                         ids=[f"{scheme}-{mode}" for scheme, mode in _TUNNEL_CASES])
def test_p2_tls_tunnel(scheme, mode, request, env, lc_observe_https, monkeypatch):
    """分开核外层、CONNECT、内层及 HTTP；阶段不是场景名称的另一种写法。"""
    isolate_tls_environment(monkeypatch)
    proxy = request.getfixturevalue("lc_https_proxy" if scheme == "https" else "lc_http_proxy")
    origin = lc_observe_https
    origin_log, proxy_log = Path(origin["log_file"]), Path(proxy["log_file"])
    target = "/status/404" if mode == "origin_http_error" else "/cookie"
    base_url = f"https://localhost:{origin['port']}{target}"
    token = uuid.uuid4().hex[:8]
    native_url, qcurl_url = f"{base_url}?id={token}__baseline", f"{base_url}?id={token}__qcurl"
    args, config = _tunnel_options(proxy, origin, scheme, mode, native_url)
    meta = {"method": "GET", "url": base_url, "headers": {}, "body": b""}
    response = {"status": 0, "http_version": None, "headers": {}, "body": None}
    case = f"lc_tls_tunnel_{scheme}_{mode}"
    origin_marker, proxy_marker = begin_tls_observation(origin_log), begin_tls_observation(proxy_log)
    baseline = run_libtest_case(env=env, suite="p2_tls_tunnel", case=case,
                               client_name="cli_lc_http", args=args, request_meta=meta,
                               response_meta=response, download_count=1, allowed_exit_codes={0, 7})
    native = read_native_diagnostics(baseline)
    attach_tls_evidence(baseline, origin_log, origin_marker, native,
                        extra_windows={"proxy": (proxy_log, proxy_marker)})
    _check_tunnel_result(baseline, native, mode=mode)
    origin_marker, proxy_marker = begin_tls_observation(origin_log), begin_tls_observation(proxy_log)
    config["QCURL_LC_TARGET_URL"] = qcurl_url
    qcurl = run_qt_test(env=env, suite="p2_tls_tunnel", case=case,
                       qt_executable=require_qcurl_qttest(), request_meta=meta,
                       response_meta=response, download_count=1, case_env=config)
    diagnostic = read_qcurl_diagnostics(qcurl)
    attach_tls_evidence(qcurl, origin_log, origin_marker, diagnostic,
                        extra_windows={"proxy": (proxy_log, proxy_marker)})
    _check_tunnel_result(qcurl, diagnostic, mode=mode)
    assert_artifacts_match(baseline["path"], qcurl["path"])
