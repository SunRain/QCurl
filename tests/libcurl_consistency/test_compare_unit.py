from __future__ import annotations

import hashlib
import json
from pathlib import Path

import pytest

from tests.libcurl_consistency.pytest_support.compare import compare_artifacts
from tests.libcurl_consistency.pytest_support.artifacts import (
    apply_error_namespaces,
    error_observation_violations,
)
from tests.libcurl_consistency.pytest_support.observed import (
    _strip_query_id,
    _strip_query_id_keep_origin,
    httpd_observed_list_for_id,
    nghttpx_observed_list_for_id,
)
from tests.libcurl_consistency.pytest_support.compare_sections import ordered_http_observations
from tests.libcurl_consistency.pytest_support.observe_raw_headers import (
    normalize_raw_response_lines,
    raw_response_fields,
)
from tests.libcurl_consistency.pytest_support.ws_baseline import assert_ws_event_contract, read_ws_events


def _payload() -> dict[str, object]:
    return {
        "request": {
            "method": "GET",
            "url": "http://example.test/",
            "headers": {"accept": "*/*"},
            "body_len": 0,
            "body_sha256": "",
            "headers_raw_lines": ["GET / HTTP/1.1", "Host: example.test"],
            "headers_raw_len": 36,
            "headers_raw_sha256": "raw-req",
            "headers_semantic": {"host": "example.test"},
        },
        "response": {
            "status": 200,
            "http_version": "HTTP/1.1",
            "headers": {"content-type": "text/plain"},
            "body_len": 2,
            "body_sha256": "body-hash",
            "headers_raw_lines": ["HTTP/1.1 200 OK"],
            "headers_raw_len": 15,
            "headers_raw_sha256": "raw-resp",
        },
    }


def _write(path: Path, payload: dict[str, object]) -> None:
    path.write_text(json.dumps(payload), encoding="utf-8")


def _compare_payloads(tmp_path, baseline, qcurl):
    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)
    return compare_artifacts(left, right)


def _strict_pause_payload() -> dict[str, object]:
    payload = _payload()
    payload["response"]["body_len"] = 1_048_576
    events = [
        ("start", 0),
        ("first_byte", 16_384),
        ("pause_req", 102_300),
        ("pause_effective", 114_504),
        ("resume_req", 114_504),
        ("resume_effective", 114_504),
        ("finished", 1_048_576),
    ]
    payload["pause_resume_strict"] = {
        "schema": "qcurl-lc/pause-resume-strict@v1",
        "proto": "h2",
        "pause_offset": 102_300,
        "resume_delay_ms": 200,
        "events": [
            {
                "type": event_type,
                "seq": index,
                "t_us": index * 1000,
                "bytes_delivered_total": byte_count,
                "bytes_written_total": byte_count,
            }
            for index, (event_type, byte_count) in enumerate(events, start=1)
        ],
    }
    return payload


def _backpressure_payload(peak: object = 32_768) -> dict[str, object]:
    payload = _payload()
    payload["backpressure_contract"] = {
        "schema": "qcurl-lc/backpressure@v1",
        "proto": "h2",
        "limit_bytes": 16_384,
        "resume_bytes": 8_192,
        "curl_max_write_size": 16_384,
        "peak_buffered_bytes": peak,
        "event_seq": ["bp_on", "bp_off"],
    }
    return payload


def test_query_id_removal_preserves_other_query_bytes() -> None:
    url = "https://example.test/echo?a=1&b=2&a=3&q=a%20b&space=a+b&id=case&tag=id=x#frag"

    assert _strip_query_id(url) == "/echo?a=1&b=2&a=3&q=a%20b&space=a+b&tag=id=x"
    assert _strip_query_id_keep_origin(url) == (
        "https://example.test/echo?a=1&b=2&a=3&q=a%20b&space=a+b&tag=id=x#frag"
    )


@pytest.mark.parametrize("proto", ["HTTP/1.1", "HTTP/2.0", "h3"])
@pytest.mark.parametrize("count", [1, 2])
def test_single_request_observation_rejects_extra_posts(tmp_path, proto, count) -> None:
    access_log = tmp_path / "access.log"
    line = f"2026-09-10T00:00:00Z|{proto}|POST|/echo?id=selected|200|-|8\n"
    access_log.write_text(
        line.replace("id=selected", "id=other") + line * count, encoding="utf-8"
    )
    observe = nghttpx_observed_list_for_id if proto == "h3" else httpd_observed_list_for_id

    if count != 1:
        with pytest.raises(AssertionError, match="got=2, expected=1"):
            observe(access_log, "selected", expected_count=1)
    else:
        observed = observe(access_log, "selected", expected_count=1)
        assert len(observed) == 1
        assert observed[0].method == "POST"
        assert observed[0].url == "/echo"


def test_raw_request_header_missing_on_one_side_is_a_diff(tmp_path) -> None:
    baseline = _payload()
    qcurl = _payload()
    del qcurl["request"]["headers_raw_lines"]  # type: ignore[index]

    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)

    ok, diffs = compare_artifacts(left, right)

    assert not ok
    assert "request.headers_raw_lines missing in one side" in diffs


def test_response_raw_header_mismatch_is_a_diff(tmp_path) -> None:
    baseline = _payload()
    qcurl = _payload()
    qcurl["response"]["headers_raw_sha256"] = "other"  # type: ignore[index]

    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)

    ok, diffs = compare_artifacts(left, right)

    assert not ok
    assert "response.headers_raw_sha256 mismatch: raw-resp != other" in diffs


def test_strict_pause_contract_rejects_missing_or_reordered_events(tmp_path) -> None:
    expected = [
        "start",
        "first_byte",
        "pause_req",
        "pause_effective",
        "resume_req",
        "resume_effective",
        "finished",
    ]
    for missing_event in expected:
        baseline = _strict_pause_payload()
        qcurl = _strict_pause_payload()
        baseline["pause_resume_strict"]["events"] = [
            event for event in baseline["pause_resume_strict"]["events"]
            if event["type"] != missing_event
        ]
        ok, diffs = _compare_payloads(tmp_path, baseline, qcurl)
        assert not ok
        assert any(f"event {missing_event} count mismatch" in diff for diff in diffs)

    for earlier, later in (("start", "first_byte"), ("pause_effective", "resume_req")):
        baseline = _strict_pause_payload()
        qcurl = _strict_pause_payload()
        events = baseline["pause_resume_strict"]["events"]
        indexes = [
            next(i for i, event in enumerate(events) if event["type"] == name)
            for name in (earlier, later)
        ]
        events[indexes[0]], events[indexes[1]] = events[indexes[1]], events[indexes[0]]
        ok, diffs = _compare_payloads(tmp_path, baseline, qcurl)
        assert not ok
        assert any("strict pause event sequence mismatch" in diff for diff in diffs)


def test_strict_pause_contract_rejects_paused_growth_and_bad_final_counts(tmp_path) -> None:
    baseline = _strict_pause_payload()
    qcurl = _strict_pause_payload()
    qcurl_events = qcurl["pause_resume_strict"]["events"]
    for event in qcurl_events[4:6]:
        event["bytes_delivered_total"] += 1
        event["bytes_written_total"] += 1

    ok, diffs = _compare_payloads(tmp_path, baseline, qcurl)
    assert not ok
    assert any("pause window bytes_written_total delta != 0" in diff for diff in diffs)

    for field in ("bytes_delivered_total", "bytes_written_total"):
        baseline = _strict_pause_payload()
        qcurl = _strict_pause_payload()
        qcurl["pause_resume_strict"]["events"][-1][field] -= 1
        ok, diffs = _compare_payloads(tmp_path, baseline, qcurl)
        assert not ok
        assert any(f"finished {field} mismatch" in diff for diff in diffs)


def test_strict_pause_contract_requires_one_mebibyte_final_body(tmp_path) -> None:
    baseline = _strict_pause_payload()
    qcurl = _strict_pause_payload()
    for payload in (baseline, qcurl):
        payload["response"]["body_len"] = 1024
        events = payload["pause_resume_strict"]["events"]
        events[-1]["bytes_delivered_total"] = 1024
        events[-1]["bytes_written_total"] = 1024

    ok, diffs = _compare_payloads(tmp_path, baseline, qcurl)

    assert not ok
    assert any("strict pause body_len mismatch" in diff for diff in diffs)


def test_required_flow_contracts_fail_when_both_sides_are_missing(tmp_path) -> None:
    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, _payload())
    _write(right, _payload())

    ok, diffs = compare_artifacts(
        left,
        right,
        required_fields={
            "pause_resume_strict.events": list,
            "backpressure_contract": dict,
        },
    )

    assert not ok
    assert "baseline pause_resume_strict.events missing" in diffs
    assert "qcurl pause_resume_strict.events missing" in diffs
    assert "baseline backpressure_contract missing" in diffs
    assert "qcurl backpressure_contract missing" in diffs


def test_empty_declared_flow_contracts_are_invalid(tmp_path) -> None:
    baseline = _payload()
    qcurl = _payload()
    baseline["pause_resume_strict"] = {}
    qcurl["pause_resume_strict"] = {}
    baseline["backpressure_contract"] = {}
    qcurl["backpressure_contract"] = {}

    ok, diffs = _compare_payloads(tmp_path, baseline, qcurl)

    assert not ok
    assert any("pause_resume_strict.events missing or empty" in diff for diff in diffs)
    assert any("backpressure_contract.schema mismatch" in diff for diff in diffs)


def test_backpressure_peak_boundary_and_invalid_values(tmp_path) -> None:
    ok, diffs = _compare_payloads(
        tmp_path,
        _backpressure_payload(32_768),
        _backpressure_payload(32_768),
    )
    assert ok, diffs

    for peak in (-1, "32768", True, 32_769, None):
        baseline = _backpressure_payload()
        qcurl = _backpressure_payload()
        if peak is None:
            del qcurl["backpressure_contract"]["peak_buffered_bytes"]
        else:
            qcurl["backpressure_contract"]["peak_buffered_bytes"] = peak
        ok, diffs = _compare_payloads(tmp_path, baseline, qcurl)
        assert not ok
        assert any(
            "qcurl backpressure_contract.peak_buffered_bytes" in diff for diff in diffs
        )


def test_cookiejar_missing_on_one_side_is_a_diff(tmp_path) -> None:
    baseline = _payload()
    qcurl = _payload()
    baseline["cookiejar"] = {"records": [{"name": "sid"}], "sha256": "cookie"}

    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)

    ok, diffs = compare_artifacts(left, right)

    assert not ok
    assert "cookiejar missing in one side" in diffs


def test_error_namespace_mismatch_is_a_diff(tmp_path) -> None:
    baseline = _payload()
    qcurl = _payload()
    baseline["observed"] = {"error": {"http_status": 417, "http_code": 417}}
    baseline["derived"] = {"error": {"kind": "http_error", "curlcode": 22}}
    qcurl["observed"] = {"error": {"http_status": 500, "http_code": 500}}
    qcurl["derived"] = {"error": {"kind": "http_error", "curlcode": 22}}

    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)

    ok, diffs = compare_artifacts(left, right)

    assert not ok
    assert "observed.error.http_status mismatch: 417 != 500" in diffs


def test_http_version_is_null_only_without_an_http_response(tmp_path) -> None:
    baseline = _payload()
    qcurl = _payload()
    for payload in (baseline, qcurl):
        payload["response"]["status"] = 0
        payload["response"]["http_version"] = None

    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)

    assert compare_artifacts(left, right)[0]

    for payload in (baseline, qcurl):
        payload["response"]["status"] = 200
        _write(left if payload is baseline else right, payload)

    ok, diffs = compare_artifacts(left, right)
    assert not ok
    assert "baseline response.http_version is null with an HTTP response" in diffs
    assert "qcurl response.http_version is null with an HTTP response" in diffs


def test_socks_protocol_and_pause_contracts_report_mismatches(tmp_path) -> None:
    baseline = _payload()
    qcurl = _payload()
    baseline["socks"] = {"version": 5, "cmd": 1, "atyp": 3, "dst": "example.test", "dst_port": 80, "rep": 0}
    qcurl["socks"] = {"version": 5, "cmd": 1, "atyp": 1, "dst": "127.0.0.1", "dst_port": 80, "rep": 0}
    baseline["protocol"] = {"requested": "h2", "observed": "h2"}
    qcurl["protocol"] = {"requested": "h2", "observed": "http/1.1"}
    baseline["pause_resume"] = {"pause_offset": 5, "pause_count": 1, "resume_count": 1, "event_seq": ["pause", "resume", "finished"]}
    qcurl["pause_resume"] = {"pause_offset": 6, "pause_count": 1, "resume_count": 1, "event_seq": ["pause", "resume", "finished"]}

    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)

    ok, diffs = compare_artifacts(left, right)

    assert not ok
    assert "atyp mismatch: 3 != 1" in diffs
    assert "observed mismatch: h2 != http/1.1" in diffs
    assert "pause_offset mismatch: 5 != 6" in diffs


def test_backpressure_and_upload_pause_resume_require_expected_schema(tmp_path) -> None:
    baseline = _payload()
    qcurl = _payload()
    baseline["backpressure_contract"] = {
        "schema": "qcurl-lc/backpressure@v1",
        "proto": "h2",
        "limit_bytes": 16384,
        "resume_bytes": 8192,
        "curl_max_write_size": 16384,
        "peak_buffered_bytes": 16_384,
        "event_seq": ["bp_on", "bp_off"],
    }
    qcurl["backpressure_contract"] = {
        "schema": "wrong",
        "proto": "h2",
        "limit_bytes": 16384,
        "resume_bytes": 8192,
        "curl_max_write_size": 16384,
        "peak_buffered_bytes": 16_384,
        "event_seq": ["bp_on", "bp_off"],
    }
    baseline["upload_pause_resume"] = {
        "schema": "qcurl-lc/upload-pause-resume@v1",
        "proto": "http/1.1",
        "payload_size": 4096,
        "zero_read_count": 1,
        "event_seq": ["pause", "resume"],
    }
    qcurl["upload_pause_resume"] = {
        "schema": "qcurl-lc/upload-pause-resume@v1",
        "proto": "http/1.1",
        "payload_size": 4096,
        "zero_read_count": 0,
        "event_seq": ["pause", "resume"],
    }

    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)

    ok, diffs = compare_artifacts(left, right)

    assert not ok
    assert "qcurl backpressure_contract.schema mismatch: 'wrong'" in diffs
    assert "qcurl upload_pause_resume.zero_read_count invalid: 0" in diffs


def test_required_fields_fail_when_both_sides_are_missing(tmp_path) -> None:
    baseline = _payload()
    qcurl = _payload()
    del baseline["request"]["headers_semantic"]  # type: ignore[index]
    del qcurl["request"]["headers_semantic"]  # type: ignore[index]

    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)

    ok, diffs = compare_artifacts(
        left,
        right,
        required_fields={"request.headers_semantic": dict},
    )

    assert not ok
    assert "baseline request.headers_semantic missing" in diffs
    assert "qcurl request.headers_semantic missing" in diffs


def test_required_fields_reject_legacy_error_fallback_and_bad_types(tmp_path) -> None:
    baseline = _payload()
    qcurl = _payload()
    baseline["error"] = {"http_status": 500}
    qcurl["error"] = {"http_status": 500}
    baseline["observed"] = {"error": {"http_status": 500}}
    qcurl["observed"] = {"error": {"http_status": "500"}}

    left = tmp_path / "baseline.json"
    right = tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)

    ok, diffs = compare_artifacts(
        left,
        right,
        required_fields={"observed.error.http_status": int},
    )

    assert not ok
    assert any("qcurl observed.error.http_status has invalid type" in diff for diff in diffs)


def test_error_namespace_producer_does_not_write_legacy_payload_error() -> None:
    payload = {}

    apply_error_namespaces(
        payload,
        kind="tls",
        http_status=0,
        curlcode=35,
        http_code=0,
        network_error=None,
        stage=None,
    )

    assert "error" not in payload
    assert payload["observed"]["error"] == {
        "http_status": 0,
        "curlcode": 35,
        "http_code": 0,
        "network_error": None,
        "stage": None,
    }
    assert payload["derived"]["error"] == {"kind": "tls"}


def test_http_sequence_negative_controls():
    from dataclasses import replace
    from tests.libcurl_consistency.pytest_support.observed import HttpdObserved

    first = HttpdObserved("GET", "/data", "h2", 200, {})
    second = HttpdObserved("GET", "/data", "h2", 206, {"range": "bytes=8-"})
    ordered_http_observations([first, second], proto="h2", range_resume=True)
    concurrent = [first, replace(first, url="/other")]
    assert ordered_http_observations(concurrent, proto="h2", range_resume=False) == (
        ordered_http_observations(list(reversed(concurrent)), proto="h2", range_resume=False)
    )
    for items in ([second, first], [first, replace(second, http_version="http/1.1")],
                  [first, replace(second, status=200)]):
        with pytest.raises(AssertionError):
            ordered_http_observations(items, proto="h2", range_resume=True)
    with pytest.raises(AssertionError):
        ordered_http_observations([first, replace(first, status=500)],
                                   proto="h2", range_resume=False)


def test_raw_header_capture_preserves_interleaved_lines_and_crlf() -> None:
    raw = (
        b"HTTP/1.1 200 OK\r\nX-Case: A\r\nDate: dynamic\r\n"
        b"x-case: b\r\nServer: dynamic\r\nX-Dupe: one\r\nX-Dupe: two\r\n\r\n"
    )
    expected = (
        b"HTTP/1.1 200 OK\r\nX-Case: A\r\nx-case: b\r\n"
        b"X-Dupe: one\r\nX-Dupe: two\r\n\r\n"
    )

    lines = normalize_raw_response_lines(raw)
    fields = raw_response_fields(lines)

    assert b"".join(line.encode("iso-8859-1") for line in lines) == expected
    assert fields["headers_raw_len"] == len(expected)
    assert fields["headers_raw_sha256"] == hashlib.sha256(expected).hexdigest()


def _write_event_fixture(path, triples, runner="libcurl"):
    # 仅生成反控输入；两端的实际工件必须由各自进程独立写出。
    events = [
        {"kind": kind, "opcode": opcode, "length": len(payload), "payload_hex": payload.hex(),
         "sequence": index, "direction": runner}
        for index, (kind, opcode, payload) in enumerate(triples, 1)
    ]
    path.write_text("".join(json.dumps(event) + "\n" for event in events), encoding="utf-8")
    return events


def test_ws_evidence_negative_controls(tmp_path: Path) -> None:
    path = tmp_path / "websocket_events.jsonl"
    valid = []
    for length in range(1, 11):
        for _ in range(2):
            payload = b"0123456789"[:length]
            valid.extend((("send", "BINARY", payload), ("receive", "BINARY", payload)))
    _write_event_fixture(path, valid)
    assert_ws_event_contract(read_ws_events(path, "libcurl"), "ws_data_small")

    legacy = []
    for length in (1, *range(1, 11)):
        payload = b"0123456789"[:length]
        legacy.extend((("send", "BINARY", payload), ("receive", "BINARY", payload)))
    variants = [legacy, [], valid[:-1], [valid[1], valid[0], *valid[2:]],
                [*valid[:-1], ("receive", "BINARY", b"x" * 10)]]
    for events in variants:
        _write_event_fixture(path, events)
        with pytest.raises(AssertionError, match="帧序列不匹配"):
            assert_ws_event_contract(read_ws_events(path, "libcurl"), "ws_data_small")

    for field, value in (("sequence", True), ("sequence", 2), ("length", True),
                         ("direction", "qcurl"), ("payload_hex", None)):
        events = _write_event_fixture(path, valid)
        events[0][field] = value
        path.write_text("".join(json.dumps(event) + "\n" for event in events), encoding="utf-8")
        with pytest.raises(AssertionError):
            read_ws_events(path, "libcurl")

    ping = [("receive", "CLOSE", b"\x03\xe8done"), ("send", "PONG", b""),
            ("receive", "PING", b"")]
    _write_event_fixture(path, ping)
    with pytest.raises(AssertionError, match="帧序列不匹配"):
        assert_ws_event_contract(read_ws_events(path, "libcurl"), "lc_ping")
    five = [("receive", "BINARY", b"bin"), ("receive", "TEXT", b"txt"),
            ("receive", "PING", b"ping"), ("send", "PONG", b"ping"),
            ("receive", "PONG", b"pong"), ("receive", "CLOSE", b"\x03\xe8close")]
    _write_event_fixture(path, five)
    with pytest.raises(AssertionError, match="帧序列不匹配"):
        assert_ws_event_contract(read_ws_events(path, "libcurl"), "lc_frame_types")


def test_proxy_tls_configuration_requires_actual_core_error() -> None:
    payload = {"runner": "qcurl"}
    apply_error_namespaces(
        payload,
        kind="proxy_tls",
        http_status=0,
        curlcode=None,
        http_code=0,
        network_error=3,
        stage="configuration",
        contract="proxy_tls_configuration",
    )
    assert not error_observation_violations(payload)

    payload["observed"]["error"]["network_error"] = 205
    assert any("network_error mismatch" in reason
               for reason in error_observation_violations(payload))


def test_complete_body_observations_reject_missing_fields() -> None:
    from importlib import import_module
    from types import SimpleNamespace

    digest = hashlib.sha256(b"data").hexdigest()
    empty_digest = hashlib.sha256(b"").hexdigest()
    invalid = [(None, digest), (True, digest), (-1, digest), (4, None),
               (4, "None"), (4, ""), (4, "x" * 64), (0, None), (0, digest)]
    for module_name in ("test_p1_redirect_302_303_308", "test_p1_upload_seek_constraints"):
        module = import_module(f"tests.libcurl_consistency.{module_name}")
        for length, checksum in invalid:
            record = SimpleNamespace(method="POST", url="/upload", headers={},
                                     body_len=length, body_sha256=checksum)
            with pytest.raises(AssertionError):
                module._requests_from_observed([record, record])
        for length, checksum in ((4, digest), (0, ""), (0, empty_digest)):
            record = SimpleNamespace(method="POST", url="/upload", headers={},
                                     body_len=length, body_sha256=checksum)
            observed = module._requests_from_observed([record])[0]
            assert (observed["body_len"], observed["body_sha256"]) == (length, checksum)


def test_final_redirect_response_keeps_empty_digest_and_rejects_missing() -> None:
    from tests.libcurl_consistency.test_p1_redirect_302_303_308 import _responses_from_observed
    from types import SimpleNamespace

    response = SimpleNamespace(status=308, response_headers={})
    digest = hashlib.sha256(b"").hexdigest()
    captured = _responses_from_observed([response], {"body_len": 0, "body_sha256": digest},
                                        "http/1.1")
    assert captured[0]["body_sha256"] == digest
    with pytest.raises(AssertionError):
        _responses_from_observed([response], {"body_len": 0, "body_sha256": None}, "http/1.1")


@pytest.mark.parametrize("control", ["http_mapping", "error", "pause", "backpressure", "tls"])
def test_review_negative_controls_use_test_contract(tmp_path, monkeypatch, control) -> None:
    """反控来自测试节点，而非待比较 JSON 自述的可选字段。"""
    baseline, qcurl = _payload(), _payload()
    prefix = "tests/libcurl_consistency/"
    if control in ("http_mapping", "error"):
        nodeid = prefix + "test_p2_fixed_http_errors.py::test_p2_fixed_http_errors[404]"
        for payload, runner in ((baseline, "libcurl"), (qcurl, "qcurl")):
            payload["runner"] = runner
            payload["response"]["status"] = 404
            apply_error_namespaces(payload, kind="http", http_status=404, http_code=404,
                                   curlcode=0, network_error=404 if runner == "qcurl" else None)
        if control == "http_mapping":
            qcurl["observed"]["error"]["network_error"] = 401
        else:
            for payload in (baseline, qcurl):
                for key in ("observed", "derived", "error_contract"):
                    payload.pop(key)
    elif control == "pause":
        nodeid = prefix + "test_p2_pause_resume_strict.py::test_p2_pause_resume_strict_h2"
    elif control == "backpressure":
        nodeid = prefix + "test_p2_backpressure_contract.py::test_p2_backpressure_contract_h2"
    else:
        nodeid = prefix + "test_p2_tls_verify.py::test_p2_tls_verify[success_with_ca]"
        for payload in (baseline, qcurl):
            payload["derived"] = {"tls_stage": "transfer"}
        qcurl["derived"]["tls_stage"] = "handshake"
    monkeypatch.setenv("PYTEST_CURRENT_TEST", nodeid + " (call)")
    ok, diffs = _compare_payloads(tmp_path, baseline, qcurl)
    assert not ok, (control, diffs)


_TLS_ROUTES = [("https", ""), ("https", "http"), ("https", "https"), ("http", "https")]


def _tls_payload(origin="https", proxy="", mode="success", runner="libcurl"):
    """仅为 oracle 单测构造原始输入；实际场景必须读取各自进程文件。"""
    from tests.libcurl_consistency.pytest_support.tls_trace import client_tls_stages
    trace, servers = [], {}
    tls_failed = mode in {"no_ca", "outer_no_ca"}
    stopped = False
    for role, applicable in (("proxy", proxy == "https"), ("origin", origin == "https")):
        if role == "proxy" and not proxy:
            continue
        events = [] if applicable else None
        server = {"complete": True, "tls_events": events, "requests": [], "connect_events": []}
        servers[role] = server
        if applicable and not stopped:
            event_role = "https_proxy" if role == "proxy" else "origin"
            events.extend({"connection": 1, "role": event_role, "event": event,
                           "monotonic_ns": index, "version": "TLSv1.2", "cipher": "TEST-CIPHER"}
                          for index, event in enumerate(("tcp_accept", "tls_start", "tls_ok")))
            trace.append({"kind": "text", "text": "TLSv1.2 (OUT), TLS handshake, Client hello (1):"})
            rejected = mode == ("outer_no_ca" if role == "proxy" else "no_ca")
            if rejected:
                trace.append({"kind": "text", "text": "SSL certificate problem: unable to get local issuer certificate"})
                stopped = True
            else:
                trace.extend([{"kind": "text", "text": "SSL connection using TLSv1.2 / TEST-CIPHER"},
                              {"kind": "text", "text": "SSL certificate verified via OpenSSL."}])
        if role == "proxy" and origin == "https" and not stopped:
            trace.extend([{"kind": "header_out", "text": "CONNECT <target> HTTP/1.1"},
                          {"kind": "header_in", "text": "HTTP/1.1 200 Connection established"}])
            server["connect_events"].append({"status": 200})
            server["requests"].append({"method": "CONNECT"})
    status = 0 if tls_failed else 200
    if not stopped:
        trace.extend([{"kind": "header_out", "text": "GET <target> HTTP/1.1"},
                      {"kind": "header_in", "text": "HTTP/1.1 200 OK"}])
        servers["origin"]["requests"].append({"status": 200})
    diagnostic = {"curlcode": 60 if tls_failed else 0, "http_code": status,
                  "network_error": (60 if tls_failed else 0) if runner == "qcurl" else None,
                  "stage": None}
    payload = _payload()
    payload.update(schema="qcurl-lc/artifacts@v1", runner=runner)
    payload["response"].update(status=status, http_version="http/1.1" if status else None)
    apply_error_namespaces(payload, kind="tls" if tls_failed else "none",
                           http_status=status, **diagnostic)
    source = "native.primary_easy.debug_callback" if runner == "libcurl" else "qcurl.reply.primary_easy.debug_callback"
    for row in trace:
        row["source"] = source
    client = {"route": {"origin_scheme": origin, "proxy_scheme": proxy,
                        "tunnel": bool(proxy and origin == "https")},
              "trace": trace, "complete": True}
    payload["observed"]["tls"] = {"client": client, "servers": servers, "diagnostic": diagnostic}
    payload["derived"]["tls_stages"] = client_tls_stages(client)
    return payload


@pytest.mark.parametrize("origin,proxy", _TLS_ROUTES)
def test_tls_four_routes_use_independent_trace(tmp_path, origin, proxy):
    from tests.libcurl_consistency.pytest_support.tls_evidence import tls_observation_violations
    payload = _tls_payload(origin, proxy)
    stages = payload["derived"]["tls_stages"]
    assert stages["proxy_tls"]["state"] == ("observed" if proxy == "https" else "not_applicable")
    assert stages["connect"]["state"] == ("observed" if proxy and origin == "https" else "not_applicable")
    assert stages["origin_tls"]["state"] == ("observed" if origin == "https" else "not_applicable")
    assert stages["origin_http"]["outcome"] == "response"
    assert not tls_observation_violations(payload, required_stages=list(stages))
    for mode in ("no_ca", "outer_no_ca"):
        if (mode == "no_ca" and origin != "https") or (mode == "outer_no_ca" and proxy != "https"):
            continue
        failed = _tls_payload(origin, proxy, mode)
        name = "proxy_tls" if mode == "outer_no_ca" else "origin_tls"
        assert failed["derived"]["tls_stages"][name]["outcome"] == "certificate_rejected"
        assert failed["observed"]["tls"]["diagnostic"]["curlcode"] == 60
        assert not tls_observation_violations(failed, required_stages=list(stages))


@pytest.mark.parametrize("mutation", ["derived", "client_trace", "server_tls", "server_http",
                                     "server_connect", "missing_server", "unknown_both"])
def test_tls_mutations_cannot_borrow_other_endpoint_evidence(tmp_path, mutation):
    from tests.libcurl_consistency.pytest_support.tls_trace import client_tls_stages
    node = "tests/libcurl_consistency/test_p2_https_proxy_tls.py::test_p2_tls_tunnel[https-success]"
    baseline, qcurl = _tls_payload("https", "https"), _tls_payload("https", "https", runner="qcurl")
    left, right = tmp_path / "baseline.json", tmp_path / "qcurl.json"
    _write(left, baseline)
    _write(right, qcurl)
    assert compare_artifacts(left, right, test_nodeid=node)[0]
    tls = qcurl["observed"]["tls"]
    if mutation == "derived":
        qcurl["derived"]["tls_stages"]["origin_tls"]["outcome"] = "certificate_rejected"
    elif mutation == "client_trace":
        tls["client"]["trace"][5]["text"] = "TLSv1.2 (OUT), TLS alert, close notify (256):"
    elif mutation == "server_tls":
        tls["servers"]["origin"]["tls_events"][-1]["event"] = "tls_failed"
    elif mutation == "server_http":
        tls["servers"]["origin"]["requests"][-1]["status"] = 404
    elif mutation == "server_connect":
        tls["servers"]["proxy"]["connect_events"][-1]["status"] = 407
    elif mutation == "missing_server":
        tls["servers"].pop("origin")
    else:
        for payload in (baseline, qcurl):
            client = payload["observed"]["tls"]["client"]
            client["trace"] = []
            payload["derived"]["tls_stages"] = client_tls_stages(client)
            assert payload["derived"]["tls_stages"]["origin_tls"]["outcome"] is None
    _write(left, baseline)
    _write(right, qcurl)
    assert not compare_artifacts(left, right, test_nodeid=node)[0]


@pytest.mark.parametrize("value", [None, 0, 8])
def test_qt_diagnostic_nullable_keys_and_units(tmp_path, value):
    from tests.libcurl_consistency.pytest_support.qcurl_runner import read_qcurl_diagnostics
    data = {"curlcode": value, "http_code": 0, "network_error": 0, "stage": None,
            "final_response_retry_after_ms": 8000 if value == 8 else value,
            "libcurl_retry_after_seconds": value}
    path = tmp_path / "diagnostics.json"
    _write(path, data)
    assert read_qcurl_diagnostics({"run_dir": tmp_path}) == data
    for key in ("curlcode", "stage", "final_response_retry_after_ms", "libcurl_retry_after_seconds"):
        missing = dict(data)
        missing.pop(key)
        _write(path, missing)
        with pytest.raises(RuntimeError, match="missing"):
            read_qcurl_diagnostics({"run_dir": tmp_path})
        invalid = {**data, key: False}
        _write(path, invalid)
        with pytest.raises(RuntimeError, match="invalid"):
            read_qcurl_diagnostics({"run_dir": tmp_path})


@pytest.mark.parametrize("mutation", ["public_first", "missing_null", "wrong_final", "server_order"])
def test_501_retry_keeps_unknown_first_client_body(tmp_path, mutation):
    from copy import deepcopy
    from tests.libcurl_consistency.pytest_support.retry_501_evidence import compare_retry_501
    first, second = bytes.fromhex("0061feff6235303100"), b"\x00retry-501-2\xff"
    server = [{"status": 501, "http_version": "http/1.1", "headers": {},
               "body_len": len(body), "body_sha256": hashlib.sha256(body).hexdigest()}
              for body in (first, second)]
    baseline, qcurl = _payload(), _payload()
    for payload, runner in ((baseline, "libcurl"), (qcurl, "qcurl")):
        payload["runner"] = runner
        payload["server_responses"] = deepcopy(server)
        payload["response"] = deepcopy(server[-1])
        payload["client_attempts"] = [
            {"attempt": index, "source": f"attempt_{index}.data",
             "body_len": row["body_len"], "body_sha256": row["body_sha256"]}
            for index, row in enumerate(server, 1)
        ]
    qcurl["client_attempts"][0] = {"attempt": 1, "source": None, "body_len": None, "body_sha256": None}
    assert not compare_retry_501(baseline, qcurl, required=True)
    if mutation == "public_first":
        qcurl["client_attempts"][0] = deepcopy(baseline["client_attempts"][0])
    elif mutation == "missing_null":
        qcurl["client_attempts"][0].pop("body_sha256")
    elif mutation == "wrong_final":
        qcurl["response"]["body_sha256"] = server[0]["body_sha256"]
    else:
        qcurl["server_responses"].reverse()
    assert compare_retry_501(baseline, qcurl, required=True)


def test_501_endpoint_emits_exact_binary_and_distinct_retry(tmp_path, monkeypatch):
    from io import BytesIO
    from types import SimpleNamespace
    from tests.libcurl_consistency.pytest_support import observe_methods

    observed = []
    monkeypatch.setattr(observe_methods, "write_observe_log",
                        lambda *_args, **kwargs: observed.append(kwargs))
    class Endpoint(observe_methods.ObserveMethodMixin):
        def __init__(self):
            self.path = "/status/501?id=unit"
            self.server = SimpleNamespace()
            self.wfile = BytesIO()
            self.status = None
            self.sent_headers = {}
        def send_response(self, status):
            self.status = status
        def send_header(self, key, value):
            self.sent_headers[key] = value
        def end_headers(self):
            pass

    endpoint = Endpoint()
    assert endpoint._handle_repeated_501()
    assert endpoint.status == 501
    assert endpoint.wfile.getvalue() == bytes.fromhex("0061feff6235303100")
    assert endpoint.sent_headers["Content-Length"] == "9"
    endpoint.wfile = BytesIO()
    assert endpoint._handle_repeated_501()
    assert endpoint.wfile.getvalue() != observed[0]["response_body"]
    assert [item["attempt"] for item in observed] == [1, 2]
    assert observed[1]["response_body"] == endpoint.wfile.getvalue()


@pytest.mark.parametrize("mutation", ["different_native", "no_server_reason", "no_client_trace", "wrong_native"])
def test_mtls_rejection_preserves_independent_55_56(tmp_path, mutation):
    from tests.libcurl_consistency.pytest_support.tls_trace import client_tls_stages
    from tests.libcurl_consistency.pytest_support.compare_sections import _compare_errors
    baseline, qcurl = _tls_payload(), _tls_payload(runner="qcurl")
    for payload, code in ((baseline, 55), (qcurl, 56)):
        tls = payload["observed"]["tls"]
        tls["servers"]["origin"]["requests"] = []
        tls["servers"]["origin"]["tls_events"][-1].update(
            event="tls_failed", ssl_reason="PEER_DID_NOT_RETURN_A_CERTIFICATE")
        tls["client"]["trace"] = tls["client"]["trace"][:-2]
        tls["client"]["trace"].append({"kind": "text", "text": "OpenSSL SSL_read: TLS alert certificate required",
                                       "source": tls["client"]["trace"][0]["source"]})
        payload["derived"]["tls_stages"] = client_tls_stages(tls["client"])
        diagnostic = {"curlcode": code, "http_code": 0, "stage": None,
                      "network_error": 1000 + code if payload["runner"] == "qcurl" else None}
        tls["diagnostic"] = diagnostic
        payload["response"].update(status=0, http_version=None)
        apply_error_namespaces(payload, kind="tls", http_status=0,
                               contract="mtls_missing_certificate", **diagnostic)
    assert not _compare_errors(baseline, qcurl, "mtls_missing_certificate")
    if mutation == "different_native":
        assert baseline["observed"]["error"]["curlcode"] == 55
        assert qcurl["observed"]["error"]["curlcode"] == 56
        return
    if mutation == "no_server_reason":
        qcurl["observed"]["tls"]["servers"]["origin"]["tls_events"][-1].pop("ssl_reason")
    elif mutation == "no_client_trace":
        qcurl["observed"]["tls"]["client"]["trace"] = []
    else:
        qcurl["observed"]["error"]["curlcode"] = 0
    assert _compare_errors(baseline, qcurl, "mtls_missing_certificate")


@pytest.mark.parametrize("record,valid", [
    ({"curlcode": None, "http_code": None, "libcurl_retry_after_seconds": None,
      "retry_after_query_code": None}, True),
    ({"curlcode": 0, "http_code": 503, "libcurl_retry_after_seconds": 8,
      "retry_after_query_code": 0}, True),
    ({"curlcode": 23, "http_code": 503, "libcurl_retry_after_seconds": None,
      "retry_after_query_code": 48}, True),
    ({"curlcode": None, "http_code": 0, "libcurl_retry_after_seconds": 0,
      "retry_after_query_code": 0}, False),
    ({"curlcode": 0, "http_code": 200, "libcurl_retry_after_seconds": None,
      "retry_after_query_code": 0}, False),
    ({"curlcode": 0, "http_code": 200, "libcurl_retry_after_seconds": 0}, False),
])
def test_native_retry_after_query_never_fills_from_final_response(record, valid):
    from tests.libcurl_consistency.pytest_support.diagnostics import native_diagnostic_violations
    assert bool(native_diagnostic_violations(record)) is not valid


def test_nested_tls_ambiguous_io_failure_is_not_assigned_to_origin():
    from tests.libcurl_consistency.pytest_support.tls_trace import client_tls_stages
    payload = _tls_payload("https", "https")
    client = payload["observed"]["tls"]["client"]
    previous = client_tls_stages(client)
    client["trace"].append({"kind": "text", "text": "OpenSSL SSL_read: connection reset by peer"})
    assert client_tls_stages(client) == previous


@pytest.mark.parametrize("failure_text", [
    "SSL certificate problem: unable to get local issuer certificate",
    "SSL certificate OpenSSL verify result: unable to get local issuer certificate (20)",
])
def test_tls_certificate_rejection_after_handshake_keeps_earlier_evidence(failure_text):
    from tests.libcurl_consistency.pytest_support.tls_trace import client_tls_stages
    client = {"route": {"origin_scheme": "https", "proxy_scheme": "", "tunnel": False},
              "complete": True, "trace": [
                  {"kind": "text", "text": "TLSv1.3 (OUT), TLS handshake, Client hello (1):"},
                  {"kind": "text", "text": "SSL connection using TLSv1.3 / TLS_AES_256_GCM_SHA384"},
                  {"kind": "text", "text": failure_text},
              ]}
    stages = client_tls_stages(client)
    tls = stages["origin_tls"]
    assert tls["outcome"] == "certificate_rejected"
    assert tls["certificate_verified"] is False
    assert tls["version"] == "TLSv1.3" and tls["cipher"] == "TLS_AES_256_GCM_SHA384"
    assert "client.trace[1]" in tls["source"] and "client.trace[2]" in tls["source"]
    assert stages["origin_http"]["state"] == "not_observed"


@pytest.mark.parametrize("text", [
    "URL https://invalid/failed setting cipher list: user-value",
    "X-User: SSL connection using TLSv1.3 / TLS_AES_256_GCM_SHA384",
    "URL https://invalid/SSL certificate problem: private-name",
    "user value TLSv1.3 (OUT), TLS handshake, Client hello (1):",
])
def test_tls_stage_rejects_markers_inside_user_text(text):
    from tests.libcurl_consistency.pytest_support.tls_trace import client_tls_stages
    client = {"route": {"origin_scheme": "https", "proxy_scheme": "", "tunnel": False},
              "complete": True, "trace": [{"kind": "text", "text": text}]}
    stages = client_tls_stages(client)
    assert stages["origin_tls"]["state"] == "unknown"
    assert stages["origin_tls"]["source"] == []
    assert stages["origin_http"]["state"] == "unknown"


@pytest.mark.parametrize("mutation", ["valid", "native_zero", "missing_error"])
def test_speed_limit_case_requires_real_direct_cancel_contract(tmp_path, mutation):
    directory = tmp_path / "ext_speed_limit" / "ext_speed_limit_smoke_http_1.1"
    directory.mkdir(parents=True)
    left, right = directory / "baseline.json", directory / "qcurl.json"
    for path, runner, code, high in ((left, "libcurl", 42, None), (right, "qcurl", None, 42)):
        payload = _payload()
        payload["runner"] = runner
        apply_error_namespaces(payload, kind="cancel", http_status=200, http_code=200,
                               curlcode=code, network_error=high, contract="direct_cancel")
        if mutation == "native_zero" and runner == "qcurl":
            payload["observed"]["error"]["curlcode"] = 0
        if mutation == "missing_error":
            for key in ("observed", "derived", "error_contract"):
                payload.pop(key)
        _write(path, payload)
    ok, diffs = compare_artifacts(left, right)
    assert ok is (mutation == "valid"), diffs


def _websocket_payload(tmp_path, scenario, runner):
    from tests.libcurl_consistency.pytest_support.ws_baseline import expected_ws_events
    events = _write_event_fixture(tmp_path / f"{runner}.jsonl",
                                  expected_ws_events(scenario), runner)
    received = b"".join(bytes.fromhex(event["payload_hex"]) for event in events
                        if event["kind"] == "receive")
    handshake = {"url": "/", "headers": {"upgrade": "websocket"}}
    return {
        "schema": "qcurl-lc/artifacts@v1", "runner": runner,
        "request": {"method": "unknown", **handshake,
                    "body_len": None, "body_sha256": "unknown"},
        "response": {"status": "unknown", "http_version": "unknown", "headers": {},
                     "body_len": len(received), "body_sha256": hashlib.sha256(received).hexdigest(),
                     "body_kind": "websocket_received_frame_payloads"},
        "observed": {"websocket_handshake": handshake, "handshake_count": 1,
                     "websocket_events": events},
    }


@pytest.mark.parametrize("scenario,case", [
    ("ws_pingpong_small", "p0_ws/test_20_02_pingpong_small"),
    ("ws_data_small", "p0_ws/test_20_04_data_small"),
    ("lc_ping", "ext_ws/lc_ext_ws_ping_2301"),
    ("lc_frame_types", "ext_ws/lc_ext_ws_frame_types_2700"),
])
@pytest.mark.parametrize("mutation", ["valid", "invented_http", "missing_events", "bad_frames",
                                      "missing_nullable", "wrong_body_hash"])
def test_websocket_static_contract(tmp_path, scenario, case, mutation):
    from tests.libcurl_consistency.pytest_support.gate_postflight import _artifact_violations
    directory = tmp_path / case
    directory.mkdir(parents=True)
    paths = [directory / f"{side}.json" for side in ("baseline", "qcurl")]
    for path, runner in zip(paths, ("libcurl", "qcurl")):
        payload = _websocket_payload(tmp_path, scenario, runner)
        if mutation == "invented_http":
            payload["request"].update(method="GET", body_len=0, body_sha256="")
            payload["response"].update(status=101, http_version="http/1.1")
        elif mutation == "missing_events":
            payload["observed"].pop("websocket_events")
        elif mutation == "bad_frames":
            payload["observed"]["websocket_events"].reverse()
        elif mutation == "missing_nullable":
            payload["request"].pop("body_len")
        elif mutation == "wrong_body_hash":
            payload["response"]["body_sha256"] = "invented"
        _write(path, payload)
    ok, diffs = compare_artifacts(*paths)
    reasons = [item for path in paths
               for item in _artifact_violations(path, tmp_path, "qcurl-lc/artifacts@v1")]
    if mutation == "valid":
        assert ok, diffs
        assert not reasons
    else:
        assert not ok
        assert reasons


@pytest.mark.parametrize("origin,proxy", _TLS_ROUTES)
@pytest.mark.parametrize("connected", [False, True])
def test_tls_verify_failure_continuing_keeps_handshake_fact(origin, proxy, connected):
    from tests.libcurl_consistency.pytest_support.tls_trace import client_tls_stages
    trace = []
    if connected:
        trace.append({"kind": "text", "source": "qcurl.reply.primary_easy.debug_callback",
                      "text": "SSL connection using TLSv1.2 / TEST-CIPHER"})
    trace.append({"kind": "text", "source": "qcurl.reply.primary_easy.debug_callback",
                  "text": "SSL certificate verification failed, continuing anyway!"})
    client = {"route": {"origin_scheme": origin, "proxy_scheme": proxy,
                        "tunnel": bool(proxy and origin == "https")},
              "trace": trace, "complete": True}
    if proxy == "http":
        trace[:0] = [
            {"kind": "header_out", "source": "qcurl.reply.primary_easy.debug_callback",
             "text": "CONNECT <target> HTTP/1.1"},
            {"kind": "header_in", "source": "qcurl.reply.primary_easy.debug_callback",
             "text": "HTTP/1.1 200"},
        ]
    stages = client_tls_stages(client)
    stage = stages["proxy_tls" if proxy == "https" else "origin_tls"]
    assert stage["certificate_verified"] is False
    assert stage["outcome"] == ("established" if connected else None)
    assert stage["state"] == ("observed" if connected else "unknown")
    assert stage["version"] == ("TLSv1.2" if connected else None)
    assert stage["cipher"] == ("TEST-CIPHER" if connected else None)
    assert stages["origin_http"]["state"] == "unknown"


@pytest.mark.parametrize("mutation", ["drop_both", "borrow_native", "borrow_qcurl"])
def test_tls_raw_source_cannot_be_missing_or_borrowed(tmp_path, mutation):
    from tests.libcurl_consistency.pytest_support.gate_postflight import _artifact_violations
    case = tmp_path / "p2_tls_policy" / "lc_tls_policy_mtls_success"
    case.mkdir(parents=True)
    paths = [case / f"{side}.json" for side in ("baseline", "qcurl")]
    payloads = [_tls_payload(runner=runner) for runner in ("libcurl", "qcurl")]
    sources = ("native.primary_easy.debug_callback", "qcurl.reply.primary_easy.debug_callback")
    for path, payload, source in zip(paths, payloads, sources):
        payload["transport"] = {"version": "TLSv1.2", "cipher": "TEST-CIPHER"}
        for row in payload["observed"]["tls"]["client"]["trace"]:
            row["source"] = source
        _write(path, payload)
    ok, diffs = compare_artifacts(*paths)
    assert ok, diffs
    for index, (path, payload) in enumerate(zip(paths, payloads)):
        for row in payload["observed"]["tls"]["client"]["trace"]:
            if mutation == "drop_both":
                row.pop("source")
            elif mutation == "borrow_native" and index == 1:
                row["source"] = sources[0]
            elif mutation == "borrow_qcurl" and index == 0:
                row["source"] = sources[1]
        _write(path, payload)
    assert not compare_artifacts(*paths)[0]
    assert any(_artifact_violations(path, tmp_path, "qcurl-lc/artifacts@v1") for path in paths)
