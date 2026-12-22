"""维护既有 WebSocket 双端样本及证据反控，不开发生产协议能力。"""

from __future__ import annotations

import os
import uuid
from pathlib import Path

import pytest

from tests.libcurl_consistency.pytest_support.case_defs import EXT_WS_CASES
from tests.libcurl_consistency.pytest_support.qcurl_runner import require_qcurl_qttest, run_qt_test
from tests.libcurl_consistency.pytest_support.service_logs import (
    collect_service_logs_for_case,
    should_collect_service_logs,
)
from tests.libcurl_consistency.pytest_support.ws_baseline import (
    assert_ws_payloads_match,
    attach_ws_case_evidence,
    run_ws_baseline_case,
    ws_baseline_binary,
)

if os.environ.get("QCURL_LC_EXT", "").strip() != "1":
    pytest.skip("该扩展用例仅在 QCURL_LC_EXT=1 时启用", allow_module_level=True)



def _run_ws_pair(env, lc_logs, lc_ws_logs, *, case_id, suite, case, scenario, url):
    qt_path = require_qcurl_qttest()
    trace_id = f"lc_{uuid.uuid4().hex[:8]}_{case_id}"
    baseline_id, qcurl_id = f"{trace_id}__baseline", f"{trace_id}__qcurl"
    separator = "&" if "?" in url else "?"
    handshake_log = Path(lc_ws_logs["ws_handshake_log"])
    try:
        baseline = run_ws_baseline_case(
            env, suite=suite, case=case, baseline_executable=ws_baseline_binary(qt_path),
            scenario=scenario, url=f"{url}{separator}id={baseline_id}",
        )
        left = attach_ws_case_evidence(baseline, handshake_log, baseline_id, scenario)
        qcurl = run_qt_test(
            env=env, suite=suite, case=case, qt_executable=qt_path,
            case_env={"QCURL_LC_CASE_ID": case_id, "QCURL_LC_WS_PORT": str(env.ws_port),
                      "QCURL_LC_REQ_ID": qcurl_id},
        )
        right = attach_ws_case_evidence(qcurl, handshake_log, qcurl_id, scenario)
        assert_ws_payloads_match(left, right)
    except Exception:
        if should_collect_service_logs():
            collect_service_logs_for_case(
                env, suite=suite, case=case, logs={**lc_logs, **lc_ws_logs},
                meta={"case_id": case_id, "baseline_req_id": baseline_id, "qcurl_req_id": qcurl_id},
            )
        raise


@pytest.mark.parametrize("case_id", sorted(EXT_WS_CASES.keys()))
def test_ext_ws_suite(case_id, env, lc_logs, lc_ws_logs, tmp_path):
    case = EXT_WS_CASES[case_id]
    _run_ws_pair(
        env, lc_logs, lc_ws_logs, case_id=case_id, suite=case["suite"], case=case["case"],
        scenario=case["scenario"], url=str(case["url"]).format(ws_port=env.ws_port),
    )
