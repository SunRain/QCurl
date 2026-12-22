"""一致性 artifacts 路径、字段构造与写入工具。"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
from typing import Any, Dict, Iterable, Optional, Tuple


ARTIFACTS_SCHEMA = "qcurl-lc/artifacts@v1"
_SENSITIVE_COMMAND_OPTIONS = frozenset({"--key-pass", "--pass", "--password", "--proxy-pass"})
_CURLINFO_RE = re.compile(
    r"curlcode=(?P<curlcode>\d+)\s+http_code=(?P<http_code>\d+)"
    r"(?:\s+stage=(?P<stage>[a-z_]+))?"
)


def redact_command_args(args: Iterable[str]) -> list[str]:
    """保留命令结构并隐藏敏感选项的值。"""

    redacted: list[str] = []
    hide_next = False
    for value in args:
        if hide_next:
            redacted.append("<REDACTED>")
            hide_next = False
            continue
        if value in _SENSITIVE_COMMAND_OPTIONS:
            redacted.append(value)
            hide_next = True
            continue
        option, separator, _ = value.partition("=")
        if separator and option in _SENSITIVE_COMMAND_OPTIONS:
            redacted.append(f"{option}=<REDACTED>")
            continue
        redacted.append(value)
    return redacted

def apply_error_namespaces(
    payload: Dict[str, Any],
    *,
    kind: str,
    http_status: Optional[int],
    curlcode: Optional[int] = None,
    http_code: Optional[int] = None,
    network_error: Optional[int] = None,
    stage: Optional[str] = None,
    contract: Optional[str] = None,
) -> None:
    """将实际诊断保存在 observed，分类单独保存在 derived，不互相推导。"""

    observed = payload.get("observed") if isinstance(payload.get("observed"), dict) else {}
    derived = payload.get("derived") if isinstance(payload.get("derived"), dict) else {}
    observed["error"] = {
        "http_status": http_status,
        "curlcode": curlcode,
        "http_code": http_code,
        "network_error": network_error,
        "stage": stage,
    }
    derived["error"] = {"kind": kind}
    payload["observed"] = observed
    payload["derived"] = derived
    payload["error_contract"] = contract if contract is not None else "native"


def read_native_diagnostics(result: Dict[str, Any]) -> Dict[str, Any]:
    """严格读取原生进程唯一的实际诊断行，不使用进程退出码或场景预期。"""

    payload = result["payload"]
    lines: list[str] = []
    for stream in ("stdout", "stderr"):
        value = payload.get(stream)
        if not isinstance(value, list) or not all(isinstance(line, str) for line in value):
            raise AssertionError(f"原生 {stream} 缺失或格式无效")
        lines.extend(line for chunk in value for line in chunk.splitlines())
    candidates = [line.strip() for line in lines if "curlcode=" in line or "http_code=" in line]
    if len(candidates) > 1:
        raise AssertionError("原生输出含多个 curlcode/http_code 诊断行")
    if candidates:
        match = _CURLINFO_RE.fullmatch(candidates[0])
        if not match:
            raise AssertionError(f"原生诊断行格式无效: {candidates[0]!r}")
        return {
            "curlcode": int(match["curlcode"]),
            "http_code": int(match["http_code"]),
            "network_error": None,
            "stage": None if match["stage"] in (None, "null") else match["stage"],
        }
    stage = "configuration" if any(
        marker in line.lower()
        for line in lines
        for marker in ("curl_easy_setopt(", "forced unsupported option:", "unsupported tls ")
    ) else None
    if stage is None:
        raise AssertionError("原生输出无 CURLINFO 结果且无可证配置拒绝")
    return {"curlcode": None, "http_code": None, "network_error": None, "stage": stage}


# 这些是具体机制的双方独立断言，不是按错误大类忽略原生码。
_ERROR_CONTRACTS = {
    "direct_cancel": ("cancel", (42, 200), (None, 200, 42)),
    "url_preflight": ("url", (3, 0), (None, 0, 3)),
    "proxy_tls_configuration": ("proxy_tls", (None, None), (None, 0, 3)),
}


def error_observation_violations(payload: Dict[str, Any]) -> list[str]:
    """校验独立实测诊断；双方共同丢字段也不得被比较为相等。"""

    observed_ns, derived_ns = payload.get("observed"), payload.get("derived")
    observed = observed_ns.get("error") if isinstance(observed_ns, dict) else None
    derived = derived_ns.get("error") if isinstance(derived_ns, dict) else None
    contract = payload.get("error_contract")
    snapshot_diffs = _diagnostic_snapshot_violations(payload)
    if observed is None and derived is None and contract is None:
        return snapshot_diffs
    if not isinstance(observed, dict) or not isinstance(derived, dict):
        return ["observed.error/derived.error missing or invalid"]
    diffs: list[str] = snapshot_diffs
    nullable_native = payload.get("runner") == "libcurl" and contract == "proxy_tls_configuration"
    for field in ("http_status", "http_code", "curlcode", "network_error", "stage"):
        if field not in observed:
            diffs.append(f"observed.error.{field} missing")
            continue
        value = observed[field]
        if field == "stage":
            valid = value is None or (isinstance(value, str) and bool(value))
        elif field == "curlcode" and payload.get("runner") == "qcurl":
            valid = (value is None and contract in _ERROR_CONTRACTS) or (type(value) is int and value >= 0)
        elif field == "network_error" and payload.get("runner") == "libcurl":
            valid = value is None
        else:
            valid = (nullable_native and value is None) or (type(value) is int and value >= 0)
        if not valid:
            diffs.append(f"observed.error.{field} invalid: {value!r}")
    if not isinstance(derived.get("kind"), str) or not derived["kind"]:
        diffs.append("derived.error.kind missing or invalid")
    if "curlcode" in derived:
        diffs.append("derived.error.curlcode is not an observed diagnostic")
    response = payload.get("response", {})
    if response and observed.get("http_code") not in (None, response.get("status")):
        diffs.append("observed.error.http_code contradicts response.status")
    if observed.get("http_status") != observed.get("http_code"):
        diffs.append("observed.error.http_status contradicts http_code")
    if (payload.get("runner") == "qcurl" and observed.get("curlcode") == 0
            and type(observed.get("http_code")) is int
            and 400 <= observed["http_code"] < 600
            and observed.get("network_error") != observed["http_code"]):
        diffs.append("observed.error.network_error contradicts completed HTTP error")
    for key in ("diagnostics", "native_diagnostic"):
        snapshot = payload.get(key)
        if isinstance(snapshot, dict):
            for field in ("curlcode", "http_code", "network_error", "stage"):
                if field in snapshot and snapshot[field] != observed.get(field):
                    diffs.append(f"{key}.{field} contradicts observed.error.{field}")
    if contract == "mtls_missing_certificate":
        from .tls_evidence import mtls_rejection_violations
        diffs.extend(mtls_rejection_violations(payload))
        return diffs
    if contract == "native":
        return diffs
    diffs.extend(_error_contract_violations(payload, observed, derived, contract))
    return diffs


def _diagnostic_snapshot_violations(payload: dict) -> list[str]:
    from .diagnostics import native_diagnostic_violations, qcurl_diagnostic_violations

    diffs = []
    if payload.get("runner") == "qcurl" and "diagnostics" in payload:
        diffs.extend(qcurl_diagnostic_violations(payload["diagnostics"]))
    if "native_query" in payload:
        diffs.extend(native_diagnostic_violations(payload["native_query"]))
        observed = payload.get("observed", {}).get("error")
        if isinstance(observed, dict) and isinstance(payload["native_query"], dict):
            for key in ("curlcode", "http_code"):
                if payload["native_query"].get(key) != observed.get(key):
                    diffs.append(f"native_query.{key} contradicts actual diagnostic")
    return diffs


def _error_contract_violations(payload: Dict[str, Any], observed: Dict[str, Any],
                               derived: Dict[str, Any], contract: object) -> list[str]:
    if not isinstance(contract, str) or contract not in _ERROR_CONTRACTS:
        return [f"unknown or missing error_contract: {contract!r}"]
    kind, native, qcurl = _ERROR_CONTRACTS[contract]
    runner = payload.get("runner")
    if runner not in ("libcurl", "qcurl"):
        return ["error_contract requires libcurl/qcurl runner"]
    fields = ("curlcode", "http_code", "network_error") if runner == "qcurl" else ("curlcode", "http_code")
    expected = qcurl if runner == "qcurl" else native
    diffs = [
        f"{contract} observed.error.{field} mismatch: {observed.get(field)!r} != {value!r}"
        for field, value in zip(fields, expected)
        if observed.get(field) != value
    ]
    if derived.get("kind") != kind:
        diffs.append(f"{contract} derived.error.kind mismatch: {derived.get('kind')!r} != {kind!r}")
    if observed.get("http_status") != expected[1]:
        diffs.append(f"{contract} observed.error.http_status mismatch")
    stage = observed.get("stage")
    if contract == "proxy_tls_configuration" and runner == "libcurl":
        if stage != "configuration":
            diffs.append("proxy_tls_configuration requires confirmed native configuration stage")
    elif stage not in (None, "transfer" if contract == "direct_cancel" else "configuration"):
        diffs.append(f"{contract} observed.error.stage mismatch: {stage!r}")
    return diffs


def artifacts_root(env) -> Path:
    """返回当前 gate 隔离目录；手工运行仍使用 testenv 的生成目录。"""

    scoped_root = os.environ.get("QCURL_LC_ARTIFACTS_DIR", "").strip()
    if scoped_root:
        return Path(scoped_root).expanduser().resolve()
    return Path(env.gen_dir) / "artifacts"


def ensure_case_dir(root: Path, suite: str, case: str) -> Path:
    """创建套件/用例目录，返回最终目录。"""
    case_dir = root / suite / case
    case_dir.mkdir(parents=True, exist_ok=True)
    return case_dir


def artifact_path(root: Path, suite: str, case: str, flavor: str, ext: str = "json") -> Path:
    """
    构造 artifacts 文件路径。
    - flavor: baseline/qcurl 等标识
    """
    return ensure_case_dir(root, suite, case) / f"{flavor}.{ext}"


def write_json(path: Path, payload: Dict[str, Any]) -> None:
    """以 UTF-8 写出 JSON，并在 gate 运行中绑定 run 与 pytest nodeid。"""

    run_id = os.environ.get("QCURL_LC_RUN_ID", "").strip()
    execution_token = os.environ.get("QCURL_LC_EXECUTION_TOKEN", "").strip()
    identity_json = os.environ.get("QCURL_LC_EVIDENCE_IDENTITY_JSON", "").strip()
    current_test = os.environ.get("PYTEST_CURRENT_TEST", "").strip()
    if run_id and current_test:
        nodeid = current_test.rsplit(" (", 1)[0]
        gate_evidence: Dict[str, Any] = {
            "run_id": run_id,
            "pytest_nodeid": nodeid,
        }
        if execution_token:
            gate_evidence["execution_token"] = execution_token
        if identity_json:
            try:
                gate_evidence["identity"] = json.loads(identity_json)
            except json.JSONDecodeError as exc:
                raise ValueError("QCURL_LC_EVIDENCE_IDENTITY_JSON 不是有效 JSON") from exc
        payload = {
            **payload,
            "gate_evidence": gate_evidence,
        }
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> Tuple[int, str]:
    data = path.read_bytes()
    return len(data), sha256_bytes(data)


def normalize_headers(headers: Dict[str, str]) -> Dict[str, str]:
    """
    关键头规范化：key 小写，去掉首尾空白。值不做拆分，由调用方保证顺序/合并策略。
    """
    return {k.lower().strip(): v.strip() for k, v in headers.items()}


def build_request_semantic(method: str,
                           url: str,
                           headers: Optional[Dict[str, str]] = None,
                           body: Optional[bytes] = None,
                           raw_lines: Optional[Iterable[str]] = None) -> Dict[str, Any]:
    headers_norm = normalize_headers(headers or {})
    body_len = len(body) if body else 0
    body_hash = sha256_bytes(body) if body else ""
    out: Dict[str, Any] = {
        "method": method.upper(),
        "url": url,
        "headers": headers_norm,
        "body_len": body_len,
        "body_sha256": body_hash,
    }
    if raw_lines is not None:
        lines = [str(line) for line in raw_lines]
        blob = "\n".join(lines).encode("utf-8")
        out["headers_raw_lines"] = lines
        out["headers_raw_len"] = int(len(blob))
        out["headers_raw_sha256"] = sha256_bytes(blob)
        out["headers_semantic"] = headers_norm
    return out


def build_response_summary(status: int,
                           http_version: str,
                           headers: Optional[Dict[str, str]] = None,
                           body: Optional[bytes] = None,
                           body_files: Optional[Iterable[Path]] = None) -> Dict[str, Any]:
    """
    响应侧摘要：优先直接传 body；如为下载落盘场景，可传 body_files 计算 len/hash。
    """
    headers_norm = normalize_headers(headers or {})
    if body is not None:
        body_len = len(body)
        body_hash = sha256_bytes(body)
    elif body_files:
        total_len = 0
        hasher = hashlib.sha256()
        for f in body_files:
            chunk = f.read_bytes()
            total_len += len(chunk)
            hasher.update(chunk)
        body_len = total_len
        body_hash = hasher.hexdigest()
    else:
        body_len = 0
        body_hash = ""
    return {
        "status": status,
        "http_version": http_version,
        "headers": headers_norm,
        "body_len": body_len,
        "body_sha256": body_hash,
    }
