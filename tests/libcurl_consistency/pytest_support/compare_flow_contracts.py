"""pause/resume 与 backpressure 流控工件合同。"""

from __future__ import annotations

from typing import Dict, List

from .compare_shared import compare_dict


_STRICT_PAUSE_EVENT_SEQUENCE = (
    "start",
    "first_byte",
    "pause_req",
    "pause_effective",
    "resume_req",
    "resume_effective",
    "finished",
)


def _find_event(events: List[Dict], event_type: str) -> Dict:
    for event in events or []:
        if isinstance(event, dict) and event.get("type") == event_type:
            return event
    return {}


def _validate_event_counters(events: List[Dict], *, side: str) -> tuple[List[str], Dict[str, int]]:
    diffs: List[str] = []
    type_counts: Dict[str, int] = {}
    previous = {"seq": 0, "t_us": -1, "bytes_delivered_total": -1, "bytes_written_total": -1}
    for index, event in enumerate(events):
        if not isinstance(event, dict):
            diffs.append(f"{side} events[{index}] not an object")
            continue
        for field in previous:
            value = event.get(field)
            minimum = 1 if field == "seq" else 0
            if type(value) is not int or value < minimum:
                diffs.append(f"{side} event {field} invalid at idx={index}: {value}")
                continue
            if value <= previous[field] and field == "seq":
                diffs.append(
                    f"{side} event seq not increasing at idx={index}: "
                    f"{value} <= {previous[field]}"
                )
            elif value < previous[field]:
                diffs.append(
                    f"{side} {field} not monotonic at idx={index}: "
                    f"{value} < {previous[field]}"
                )
            else:
                previous[field] = value
        event_type = event.get("type")
        if not isinstance(event_type, str) or not event_type:
            diffs.append(f"{side} event type invalid at idx={index}: {event_type}")
        else:
            type_counts[event_type] = type_counts.get(event_type, 0) + 1
    return diffs, type_counts


def _validate_pause_order(events: List[Dict], type_counts: Dict[str, int], *, side: str) -> List[str]:
    diffs: List[str] = []
    for event_type in _STRICT_PAUSE_EVENT_SEQUENCE:
        if type_counts.get(event_type, 0) != 1:
            diffs.append(
                f"{side} event {event_type} count mismatch: "
                f"{type_counts.get(event_type, 0)} != 1"
            )

    observed = [
        event.get("type")
        for event in events
        if isinstance(event, dict) and event.get("type") in _STRICT_PAUSE_EVENT_SEQUENCE
    ]
    if observed != list(_STRICT_PAUSE_EVENT_SEQUENCE):
        diffs.append(
            f"{side} strict pause event sequence mismatch: "
            f"{observed!r} != {list(_STRICT_PAUSE_EVENT_SEQUENCE)!r}"
        )
    return diffs


def _validate_pause_window(events: List[Dict], *, side: str, body_len: int) -> List[str]:
    diffs: List[str] = []
    pause_effective = _find_event(events, "pause_effective")
    resume_request = _find_event(events, "resume_req")
    if pause_effective and resume_request:
        for field in ("bytes_delivered_total", "bytes_written_total"):
            paused_value = pause_effective.get(field)
            resumed_value = resume_request.get(field)
            if type(paused_value) is int and type(resumed_value) is int:
                if resumed_value != paused_value:
                    diffs.append(
                        f"{side} pause window {field} delta != 0: "
                        f"{paused_value} -> {resumed_value}"
                    )
    finished = _find_event(events, "finished")
    if finished:
        for field in ("bytes_delivered_total", "bytes_written_total"):
            value = finished.get(field)
            if type(value) is int and value != body_len:
                diffs.append(
                    f"{side} finished {field} mismatch: {value} != body_len {body_len}"
                )
    return diffs


def _validate_pause_resume_contract(contract: Dict, *, side: str, body_len: int) -> List[str]:
    events = contract.get("events")
    if not isinstance(events, list) or not events:
        return [f"{side} pause_resume_strict.events missing or empty"]
    if body_len != 1_048_576:
        diffs = [f"{side} strict pause body_len mismatch: {body_len} != 1048576"]
    else:
        diffs = []
    event_diffs, type_counts = _validate_event_counters(events, side=side)
    diffs.extend(event_diffs)
    diffs.extend(_validate_pause_order(events, type_counts, side=side))
    diffs.extend(_validate_pause_window(events, side=side, body_len=body_len))
    return diffs


def _validate_backpressure_contract(contract: Dict, *, side: str) -> List[str]:
    diffs: List[str] = []
    if contract.get("schema") != "qcurl-lc/backpressure@v1":
        return [f"{side} backpressure_contract.schema mismatch: {contract.get('schema')!r}"]
    limit_bytes = contract.get("limit_bytes")
    resume_bytes = contract.get("resume_bytes")
    max_write_size = contract.get("curl_max_write_size")
    if type(limit_bytes) is not int or limit_bytes <= 0:
        return [f"{side} backpressure_contract.limit_bytes invalid: {limit_bytes!r}"]
    if type(resume_bytes) is not int or resume_bytes <= 0 or resume_bytes >= limit_bytes:
        diffs.append(f"{side} backpressure_contract.resume_bytes invalid: {resume_bytes!r}")
    if type(max_write_size) is not int or max_write_size <= 0:
        diffs.append(f"{side} backpressure_contract.curl_max_write_size invalid: {max_write_size!r}")
    if contract.get("event_seq") != ["bp_on", "bp_off"]:
        diffs.append(f"{side} backpressure_contract.event_seq invalid: {contract.get('event_seq')!r}")
    peak = contract.get("peak_buffered_bytes")
    if type(peak) is not int or peak < 0:
        diffs.append(f"{side} backpressure_contract.peak_buffered_bytes invalid: {peak!r}")
    elif type(max_write_size) is int and max_write_size > 0:
        cap_bytes = min(limit_bytes + max_write_size, 32_768)
        if peak > cap_bytes:
            diffs.append(
                f"{side} backpressure_contract.peak_buffered_bytes exceeds cap: "
                f"{peak} > {cap_bytes}"
            )
    return diffs


def _validate_upload_pause_resume_contract(contract: Dict, *, side: str) -> List[str]:
    diffs: List[str] = []
    if contract.get("schema") != "qcurl-lc/upload-pause-resume@v1":
        return [f"{side} upload_pause_resume.schema mismatch: {contract.get('schema')!r}"]
    payload_size = contract.get("payload_size")
    if not isinstance(payload_size, int) or payload_size <= 0:
        diffs.append(f"{side} upload_pause_resume.payload_size invalid: {payload_size!r}")
    zero_reads = contract.get("zero_read_count")
    if not isinstance(zero_reads, int) or zero_reads <= 0:
        diffs.append(f"{side} upload_pause_resume.zero_read_count invalid: {zero_reads!r}")
    if contract.get("event_seq") != ["pause", "resume"]:
        diffs.append(f"{side} upload_pause_resume.event_seq invalid: {contract.get('event_seq')!r}")
    return diffs


def _compare_optional_contract(
    base: Dict,
    qcurl: Dict,
    *,
    key: str,
    fields: List[str],
) -> tuple[List[str], Dict | None, Dict | None]:
    baseline_contract = base.get(key)
    qcurl_contract = qcurl.get(key)
    if baseline_contract is None and qcurl_contract is None:
        return [], None, None
    if not isinstance(baseline_contract, dict) or not isinstance(qcurl_contract, dict):
        return [f"{key} missing or invalid in one side"], None, None
    return compare_dict(baseline_contract, qcurl_contract, fields), baseline_contract, qcurl_contract


def flow_observation_violations(payload: Dict, *, side: str, response: Dict) -> List[str]:
    """逐端核流控原始计数；成对比较与后检共用同一组行为约束。"""

    diffs: List[str] = []
    for key in ("pause_resume_strict", "backpressure_contract", "upload_pause_resume"):
        if key not in payload:
            continue
        contract = payload[key]
        if not isinstance(contract, dict):
            diffs.append(f"{side} {key} missing or invalid")
        elif key == "pause_resume_strict":
            body_len = response.get("body_len")
            if type(body_len) is not int:
                diffs.append(f"{side} strict pause response.body_len invalid")
            else:
                diffs.extend(_validate_pause_resume_contract(contract, side=side, body_len=body_len))
        elif key == "backpressure_contract":
            diffs.extend(_validate_backpressure_contract(contract, side=side))
        else:
            diffs.extend(_validate_upload_pause_resume_contract(contract, side=side))
    return diffs


def compare_flow_contracts(
    base: Dict,
    qcurl: Dict,
    *,
    baseline_response: Dict,
    qcurl_response: Dict,
) -> List[str]:
    """比较双方输入配置，再分别核弱/强 pause、背压与上传恢复事实。"""

    diffs: List[str] = []
    fields_by_contract = {
        "pause_resume": ["pause_offset", "pause_count", "resume_count", "event_seq"],
        "pause_resume_strict": ["schema", "proto", "pause_offset", "resume_delay_ms"],
        "backpressure_contract": ["schema", "proto", "limit_bytes", "resume_bytes", "curl_max_write_size", "event_seq"],
        "upload_pause_resume": ["schema", "proto", "payload_size", "event_seq"],
    }
    for key, fields in fields_by_contract.items():
        section_diffs, _, _ = _compare_optional_contract(base, qcurl, key=key, fields=fields)
        diffs.extend(section_diffs)
    diffs.extend(flow_observation_violations(base, side="baseline", response=baseline_response))
    diffs.extend(flow_observation_violations(qcurl, side="qcurl", response=qcurl_response))
    return diffs
