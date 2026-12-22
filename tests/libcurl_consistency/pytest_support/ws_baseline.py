"""采集既有 WebSocket 样本的独立 JSONL 证据，不预填握手事实。"""

from __future__ import annotations

import json
import os
import subprocess
from pathlib import Path
from typing import TYPE_CHECKING, Dict, List

from .artifacts import (
    ARTIFACTS_SCHEMA,
    artifact_path,
    artifacts_root,
    ensure_case_dir,
    sha256_bytes,
    write_json,
)
from .observed import parse_ws_handshake_log, ws_observed_for_id

if TYPE_CHECKING:
    from testenv import Env


WS_EVENTS_FILE = "websocket_events.jsonl"


def expected_ws_events(scenario: str) -> List[tuple[str, str, bytes]]:
    """定义既有输入的消息合同；不得用此函数生成任一端观测工件。"""

    if scenario == "ws_data_small":
        events = []
        for length in range(1, 11):
            for _ in range(2):
                payload = b"0123456789"[:length]
                events.extend((("send", "BINARY", payload), ("receive", "BINARY", payload)))
        return events
    if scenario == "ws_pingpong_small":
        return [("send", "PING", b"x" * 125), ("receive", "PONG", b"x" * 125)]
    if scenario == "lc_ping":
        return [
            ("receive", "PING", b""),
            ("send", "PONG", b""),
            ("receive", "CLOSE", b"\x03\xe8done"),
        ]
    if scenario == "lc_frame_types":
        return [
            ("receive", "TEXT", b"txt"),
            ("receive", "BINARY", b"bin"),
            ("receive", "PING", b"ping"),
            ("send", "PONG", b"ping"),
            ("receive", "PONG", b"pong"),
            ("receive", "CLOSE", b"\x03\xe8close"),
        ]
    raise ValueError(f"未知 WebSocket 样本：{scenario}")


def _validate_ws_event(event: object, runner: str, sequence: int, label: str) -> None:
    if not isinstance(event, dict):
        raise AssertionError(f"WebSocket 事件不是对象：{label}")
    if type(event.get("sequence")) is not int or event["sequence"] != sequence:
        raise AssertionError(f"WebSocket sequence 不连续：{label}")
    if event.get("direction") != runner or event.get("kind") not in {"send", "receive"}:
        raise AssertionError(f"WebSocket 事件来源/方向错误：{label}")
    if event.get("opcode") not in {"TEXT", "BINARY", "PING", "PONG", "CLOSE"}:
        raise AssertionError(f"WebSocket opcode 无效：{label}")
    length, encoded = event.get("length"), event.get("payload_hex")
    if type(length) is not int or length < 0 or not isinstance(encoded, str):
        raise AssertionError(f"WebSocket 载荷字段无效：{label}")
    try:
        payload = bytes.fromhex(encoded)
    except ValueError as exc:
        raise AssertionError(f"WebSocket payload_hex 无效：{label}") from exc
    if len(payload) != length or payload.hex() != encoded:
        raise AssertionError(f"WebSocket 载荷长度/编码不匹配：{label}")


def read_ws_events(path: Path, runner: str) -> List[Dict]:
    """严格读取独立记录；拒绝缺字段、布尔数值、错序编号和错误载荷长度。"""

    events: List[Dict] = []
    for sequence, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        try:
            event = json.loads(line)
        except json.JSONDecodeError as exc:
            raise AssertionError(f"WebSocket JSONL 无效：{path}:{sequence}") from exc
        _validate_ws_event(event, runner, sequence, f"{path}:{sequence}")
        events.append(event)
    return events


def assert_ws_event_contract(events: List[Dict], scenario: str) -> None:
    """核对实测事件的边界、发送/接收顺序及逐条载荷，包括双方共同缺字段的情形。"""

    actual = [(event["kind"], event["opcode"], bytes.fromhex(event["payload_hex"])) for event in events]
    expected = expected_ws_events(scenario)
    if actual != expected:
        raise AssertionError(f"WebSocket {scenario} 帧序列不匹配：actual={actual!r}, expected={expected!r}")


def ws_baseline_binary(qt_executable: Path) -> Path:
    """定位本轮原生客户端；缺失时不隐式换用其他客户端或旧版输入。"""

    override = os.environ.get("QCURL_LC_WS_BASELINE", "").strip()
    path = Path(override).resolve() if override else qt_executable.with_name("qcurl_lc_ws_baseline")
    if not path.is_file():
        raise FileNotFoundError(f"WebSocket baseline 可执行不存在：{path}")
    return path


def attach_ws_case_evidence(result: Dict, handshake_log: Path, req_id: str, scenario: str) -> Dict:
    """绑定一条实际握手和该端 JSONL；不采信共享解析器中预设的 GET。"""

    handshakes = [entry for entry in parse_ws_handshake_log(handshake_log) if entry.get("id") == req_id]
    if len(handshakes) != 1:
        raise AssertionError(f"WebSocket 握手记录数不匹配：{len(handshakes)} != 1")
    handshake = ws_observed_for_id(handshake_log, req_id)
    payload = result["payload"]
    record_path = Path(result["run_dir"]) / WS_EVENTS_FILE
    events = read_ws_events(record_path, payload["runner"])
    assert_ws_event_contract(events, scenario)
    received = b"".join(bytes.fromhex(event["payload_hex"]) for event in events if event["kind"] == "receive")
    payload["request"] = {
        "method": "unknown", "url": handshake.url, "headers": handshake.headers,
        "body_len": None, "body_sha256": "unknown",
    }
    payload["response"] = {
        "status": "unknown", "http_version": "unknown", "headers": {},
        "body_len": len(received), "body_sha256": sha256_bytes(received),
        "body_kind": "websocket_received_frame_payloads",
    }
    payload["observed"] = {
        "websocket_handshake": {"url": handshake.url, "headers": handshake.headers},
        "handshake_count": len(handshakes),
        "websocket_events": events,
    }
    payload["unknown"] = [
        "request.method", "request.body_len", "request.body_sha256",
        "response.status", "response.http_version", "response.headers",
        "automatic_control_transmit_events",
    ]
    payload["derived"] = {
        "send_record_meaning": "API accepted" if payload["runner"] == "qcurl"
        else "curl_ws_send completed",
    }
    write_json(result["path"], payload)
    return payload


def assert_ws_payloads_match(baseline: Dict, qcurl: Dict) -> None:
    """比较已经各自通过合同校验的双端事实；来源标签不同不作数据差异。"""

    for key in ("websocket_handshake", "handshake_count"):
        if baseline["observed"][key] != qcurl["observed"][key]:
            raise AssertionError(f"WebSocket {key} 不一致")
    left = [{key: value for key, value in event.items() if key != "direction"}
            for event in baseline["observed"]["websocket_events"]]
    right = [{key: value for key, value in event.items() if key != "direction"}
             for event in qcurl["observed"]["websocket_events"]]
    if left != right:
        raise AssertionError("WebSocket 双端逐事件记录不一致")



def _websocket_header_violations(payload: Dict) -> List[str]:
    diffs = []
    unknown_fields = {
        "request": {"method": "unknown", "body_len": None, "body_sha256": "unknown"},
        "response": {"status": "unknown", "http_version": "unknown", "headers": {},
                     "body_kind": "websocket_received_frame_payloads"},
    }
    for section, fields in unknown_fields.items():
        actual = payload.get(section)
        if not isinstance(actual, dict):
            diffs.append(f"WebSocket {section} 缺失或无效")
            continue
        for key, value in fields.items():
            if key not in actual or actual[key] != value:
                diffs.append(f"WebSocket {section}.{key} 无实际来源，不能填造或删除")
    observed = payload.get("observed") or {}
    handshake = observed.get("websocket_handshake")
    request = payload.get("request") or {}
    if not isinstance(handshake, dict) or not isinstance(handshake.get("url"), str) \
            or not isinstance(handshake.get("headers"), dict):
        diffs.append("WebSocket 握手记录缺失或无效")
    elif handshake != {"url": request.get("url"), "headers": request.get("headers")}:
        diffs.append("WebSocket 请求摘要与原始握手记录不一致")
    if type(observed.get("handshake_count")) is not int or observed["handshake_count"] != 1:
        diffs.append("WebSocket 必须恰有一次真实握手记录")
    return diffs


def websocket_observation_violations(payload: Dict, scenario: str | None) -> List[str]:
    """按静态 WS 节点检查帧事实；未采集的握手字段不能冒充已观测值。"""

    if not scenario:
        return []
    observed = payload.get("observed")
    events = observed.get("websocket_events") if isinstance(observed, dict) else None
    if not isinstance(events, list):
        return ["WebSocket 帧记录缺失或无效"]
    runner = payload.get("runner")
    if runner not in {"libcurl", "qcurl"}:
        return ["WebSocket 客户端来源无效"]
    try:
        for sequence, event in enumerate(events, 1):
            _validate_ws_event(event, runner, sequence, f"{runner}:{sequence}")
        assert_ws_event_contract(events, scenario)
    except (AssertionError, ValueError) as exc:
        return [str(exc)]
    diffs = _websocket_header_violations(payload)
    received = b"".join(bytes.fromhex(event["payload_hex"]) for event in events
                        if event["kind"] == "receive")
    response = payload.get("response")
    if not isinstance(response, dict) or type(response.get("body_len")) is not int \
            or response["body_len"] != len(received) \
            or response.get("body_sha256") != sha256_bytes(received):
        diffs.append("WebSocket 响应摘要与本端实际接收帧不一致")
    return diffs


def compare_websocket_evidence(baseline: Dict, qcurl: Dict, scenario: str | None) -> List[str]:
    """在离线重比时复用运行期的双端帧合同，不信任工件自声明的未知字段。"""

    diffs = websocket_observation_violations(baseline, scenario)
    diffs.extend(websocket_observation_violations(qcurl, scenario))
    if scenario and not diffs:
        try:
            assert_ws_payloads_match(baseline, qcurl)
        except AssertionError as exc:
            diffs.append(str(exc))
    return diffs


def run_ws_baseline_case(
    env: Env, *, suite: str, case: str, baseline_executable: Path,
    scenario: str, url: str, timeout_ms: int = 20000,
) -> Dict:
    """单次启动原生客户端，原生端在同一连接的实际收发点逐条写 JSONL。"""

    if not baseline_executable.is_file():
        raise FileNotFoundError(f"WebSocket baseline 可执行不存在：{baseline_executable}")
    root = artifacts_root(env)
    run_dir = ensure_case_dir(root, suite=suite, case=case) / "baseline_run"
    run_dir.mkdir(exist_ok=False)
    out_file = run_dir / WS_EVENTS_FILE
    cmd = [str(baseline_executable), scenario, url, str(out_file), str(timeout_ms)]
    proc = subprocess.run(cmd, cwd=run_dir, capture_output=True, encoding="utf-8",
                          timeout=timeout_ms / 1000 + 5, check=False)
    payload = {
        "schema": ARTIFACTS_SCHEMA, "runner": "libcurl", "binary": str(baseline_executable),
        "scenario": scenario, "url": url, "exit_code": proc.returncode,
        "stdout": proc.stdout.splitlines(), "stderr": proc.stderr.splitlines(),
    }
    path = artifact_path(root, suite=suite, case=case, flavor="baseline")
    write_json(path, payload)
    if proc.returncode != 0:
        raise RuntimeError(f"WebSocket baseline 失败（{proc.returncode}）：{cmd}\n{proc.stderr}")
    assert_ws_event_contract(read_ws_events(out_file, "libcurl"), scenario)
    return {"path": path, "payload": payload, "run_dir": run_dir}
