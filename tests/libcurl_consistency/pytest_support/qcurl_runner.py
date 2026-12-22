"""
运行 QCurl Qt Test 并写出一致性 artifacts。
"""

from __future__ import annotations

import json
import os
import re
import tempfile
import subprocess
from pathlib import Path
from typing import TYPE_CHECKING, Dict, List, Optional

if TYPE_CHECKING:
    from testenv import Env

from .diagnostics import qcurl_diagnostic_violations

from .artifacts import (
    ARTIFACTS_SCHEMA,
    artifact_path,
    artifacts_root,
    build_request_semantic,
    build_response_summary,
    ensure_case_dir,
    write_json,
)


def require_qcurl_qttest() -> Path:
    raw = (os.environ.get("QCURL_QTTEST") or "").strip()
    if not raw:
        raise RuntimeError("QCURL_QTTEST missing from gate environment")
    path = Path(raw).expanduser().resolve()
    if not path.exists():
        raise FileNotFoundError(f"Qt Test binary not found: {path}")
    return path


def _collect_download_files(run_dir: Path, count: int) -> List[Path]:
    return [run_dir / f"download_{i}.data" for i in range(count)]

def _parse_qttest_totals(stdout: str) -> Optional[Dict[str, int]]:
    # 示例：Totals: 3 passed, 0 failed, 0 skipped, 0 blacklisted, 19ms
    matches = list(
        re.finditer(
            r"^Totals:\s+(?P<passed>\d+)\s+passed,\s+(?P<failed>\d+)\s+failed,"
            r"\s+(?P<skipped>\d+)\s+skipped,\s+(?P<blacklisted>\d+)\s+blacklisted\b",
            stdout,
            re.M,
        )
    )
    if len(matches) != 1:
        return None
    return {key: int(value) for key, value in matches[0].groupdict().items()}

def read_qcurl_diagnostics(qcurl_result: Dict) -> Dict[str, object]:
    """严格读取 Qt Test 实际执行写出的诊断，不补默认码或推断失败阶段。"""

    if not isinstance(qcurl_result, dict):
        raise TypeError("qcurl_result must be a dict returned by run_qt_test")
    run_dir = qcurl_result.get("run_dir")
    if not isinstance(run_dir, (str, Path)):
        raise RuntimeError("qcurl result has no run_dir for actual diagnostics")
    path = Path(run_dir) / "diagnostics.json"
    try:
        diagnostics = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError as exc:
        raise RuntimeError(f"Qt diagnostics missing: {path}") from exc
    except (OSError, ValueError) as exc:
        raise RuntimeError(f"Qt diagnostics unreadable: {path}: {exc}") from exc
    if not isinstance(diagnostics, dict):
        raise RuntimeError(f"Qt diagnostics must be a JSON object: {path}")

    violations = qcurl_diagnostic_violations(diagnostics)
    if violations:
        raise RuntimeError(f"Qt diagnostic invalid: {path}: {'; '.join(violations)}")
    if isinstance(qcurl_result.get("payload"), dict):
        qcurl_result["payload"]["diagnostics"] = diagnostics
    return diagnostics


def run_qt_test(
    env: Env,
    suite: str,
    case: str,
    qt_executable: Path,
    args: Optional[List[str]] = None,
    request_meta: Optional[Dict] = None,
    response_meta: Optional[Dict] = None,
    download_files: Optional[List[Path]] = None,
    download_count: Optional[int] = None,
    case_env: Optional[Dict[str, str]] = None,
    capture_only: bool = False,
) -> Dict:
    """
    执行 Qt Test 可执行，生成 QCurl artifacts。
    - qt_executable：Qt Test 产物路径
    - args：传给 Qt Test 的参数（如 gtest filter/自定义输出路径）
    - request_meta/response_meta：Qt Test 侧填充 method/url/headers/http_version/status 等
    - download_files：下载场景传入文件路径以计算 len/hash
    - capture_only：只保留进程实测输出，不为 Job 构造 HTTP 响应工件
    """
    qt_executable = qt_executable.expanduser().resolve()
    if not qt_executable.exists():
        raise FileNotFoundError(f"Qt Test binary not found: {qt_executable}")
    cmd = [str(qt_executable)]
    if args:
        cmd += args

    root = artifacts_root(env)
    case_dir = ensure_case_dir(root, suite=suite, case=case)
    # 每次独立目录保留旧 WIP 证据，不递归删除上次运行。
    run_dir = Path(tempfile.mkdtemp(prefix="qcurl_run_", dir=case_dir))

    run_env = os.environ.copy()
    if case_env:
        run_env.update(case_env)
    run_env.setdefault("QCURL_LC_OUT_DIR", str(run_dir))

    timeout_s = float(run_env.get("QCURL_LC_QTTEST_TIMEOUT", getattr(env, "test_timeout", 60.0)))
    try:
        proc = subprocess.run(
            cmd,
            cwd=str(run_dir),
            env=run_env,
            capture_output=True,
            text=True,
            timeout=timeout_s,
        )
    except subprocess.TimeoutExpired as exc:
        raise RuntimeError(
            f"Qt Test timeout after {timeout_s}s: {cmd}\n{(exc.stdout or '')}\n{(exc.stderr or '')}"
        ) from exc
    execution = {
        "binary": str(qt_executable),
        "args": args or [],
        "returncode": proc.returncode,
        "stdout": proc.stdout.splitlines(),
        "stderr": proc.stderr.splitlines(),
    }
    execution_path = run_dir / "execution.json"
    write_json(execution_path, execution)
    if proc.returncode != 0:
        raise RuntimeError(f"Qt Test failed ({proc.returncode}): {cmd}\n{proc.stdout}\n{proc.stderr}")

    totals = _parse_qttest_totals(proc.stdout or "")
    target_passed = re.search(
        r"^PASS\s+: TestLibcurlConsistency::testCase\(", proc.stdout or "", re.M
    )
    if (
        not totals
        or totals["passed"] < 3
        or not target_passed
        or any(totals[key] for key in ("failed", "skipped", "blacklisted"))
    ):
        raise RuntimeError(
            "Qt Test execution incomplete: expected testCase PASS and "
            "complete zero-failure/skip/blacklist Totals: "
            f"{cmd}\n{proc.stdout}\n{proc.stderr}"
        )

    if capture_only:
        return {"path": execution_path, "payload": execution, "run_dir": run_dir}

    req_semantic = None
    if request_meta:
        req_semantic = build_request_semantic(
            method=request_meta["method"],
            url=request_meta["url"],
            headers=request_meta.get("headers"),
            body=request_meta.get("body"),
        )
    resp_summary = None
    if response_meta:
        files = download_files
        if files is None and download_count:
            files = _collect_download_files(run_dir, download_count)
        body = response_meta.get("body")
        if files:
            missing = [str(p) for p in files if not p.exists()]
            if missing:
                raise RuntimeError(f"Qt Test did not produce expected download files: {missing}\ncmd={cmd}")
            # 对于 QCurl 侧，优先基于实际落盘结果计算 hash/len
            body = None
        resp_summary = build_response_summary(
            status=response_meta["status"],
            http_version=response_meta["http_version"],
            headers=response_meta.get("headers"),
            body=body,
            body_files=files,
        )

    payload: Dict[str, object] = {
        "schema": ARTIFACTS_SCHEMA,
        "runner": "qcurl",
        "binary": str(qt_executable),
        "args": args or [],
        "request": req_semantic,
        "response": resp_summary,
        "stdout": proc.stdout.splitlines(),
        "stderr": proc.stderr.splitlines(),
    }
    path = artifact_path(root, suite=suite, case=case, flavor="qcurl")
    write_json(path, payload)
    return {"path": path, "payload": payload, "run_dir": run_dir}
