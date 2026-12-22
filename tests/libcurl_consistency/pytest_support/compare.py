"""
artifacts 对比器（LC-5）：
- 按 LC-0 强制字段比较：request 语义摘要、response 长度/sha256/status/http_version。
- 可返回 diff 列表供 pytest 断言或报告输出。
"""

from __future__ import annotations

import json
import os
from pathlib import Path
from typing import Dict, List, Mapping, Tuple

from .compare_flow_contracts import compare_flow_contracts
from .contract_map import comparison_contract
from .compare_sections import compare_sections
from .tls_evidence import compare_tls_evidence
from .retry_501_evidence import compare_retry_501
from .compare_shared import validate_required_fields
from .ws_baseline import compare_websocket_evidence


_DEFAULT_REQUIRED_FIELDS: dict[str, type | tuple[type, ...]] = {
    "request.method": str,
    "request.url": str,
    "request.headers": dict,
    "request.body_len": int,
    "request.body_sha256": str,
    "response.status": int,
    "response.http_version": (str, type(None)),
    "response.headers": dict,
    "response.body_len": int,
    "response.body_sha256": str,
}


def _load(path: Path) -> Dict:
    return json.loads(path.read_text(encoding="utf-8"))



def _required_field_types(contract: Dict, required_fields: Mapping | None) -> Dict:
    required = dict(_DEFAULT_REQUIRED_FIELDS)
    if contract.get("websocket_scenario"):
        required.update({"request.body_len": type(None), "response.status": str})
    required.update(required_fields or {})
    required.update({field: object for field in contract.get("required_fields", [])
                     if field not in required})
    return required


def _required_observation_violations(payload: Dict, side: str, required: Mapping) -> List[str]:
    diffs = validate_required_fields(payload, side=side, required_fields=required)
    response = payload.get("response")
    if (isinstance(response, dict) and response.get("http_version") is None
            and response.get("status") != 0):
        diffs.append(f"{side} response.http_version is null with an HTTP response")
    return diffs


def compare_artifacts(
    baseline_path: Path,
    qcurl_path: Path,
    *,
    required_fields: Mapping[str, type | tuple[type, ...]] | None = None,
    test_nodeid: str | None = None,
) -> Tuple[bool, List[str]]:
    """比较 baseline 与 QCurl artifacts，返回是否一致与差异列表。"""

    baseline = _load(baseline_path)
    qcurl = _load(qcurl_path)
    nodeid = test_nodeid or os.environ.get("PYTEST_CURRENT_TEST", "").rsplit(" (", 1)[0]
    case_key = "/".join(baseline_path.parent.parts[-2:])
    contract = comparison_contract(nodeid, case_key)
    required = _required_field_types(contract, required_fields)
    diffs = _required_observation_violations(baseline, "baseline", required)
    diffs.extend(_required_observation_violations(qcurl, "qcurl", required))
    diffs.extend(compare_websocket_evidence(baseline, qcurl, contract.get("websocket_scenario")))
    section_diffs, baseline_response, qcurl_response = compare_sections(
        baseline, qcurl, error_contract=contract.get("error_contract", "native")
    )
    diffs.extend(section_diffs)
    diffs.extend(compare_tls_evidence(
        baseline, qcurl, required_stages=contract.get("tls_required_stages", []),
        mtls=contract.get("error_contract") == "mtls_missing_certificate",
    ))
    diffs.extend(compare_retry_501(baseline, qcurl, required="server_responses" in required))
    diffs.extend(
        compare_flow_contracts(
            baseline,
            qcurl,
            baseline_response=baseline_response,
            qcurl_response=qcurl_response,
        )
    )
    return not diffs, diffs


def assert_artifacts_match(
    baseline_path: Path,
    qcurl_path: Path,
    *,
    required_fields: Mapping[str, type | tuple[type, ...]] | None = None,
    test_nodeid: str | None = None,
) -> None:
    """pytest 断言辅助：不一致时抛出 AssertionError，并列出差异。"""

    ok, diffs = compare_artifacts(
        baseline_path,
        qcurl_path,
        required_fields=required_fields,
        test_nodeid=test_nodeid,
    )
    if not ok:
        detail = "\n".join(diffs)
        raise AssertionError(f"Artifacts mismatch:\n{detail}")
