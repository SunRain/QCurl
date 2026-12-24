from __future__ import annotations

import json
import subprocess
from pathlib import Path

import pytest
import yaml

from scripts import run_uce_sanitizers as sanitizer
from scripts.uce_gate import orchestrator
from scripts.uce_gate import evidence
from scripts.uce_gate import ctest_gates
from scripts.uce_gate import httpbin
from scripts.uce_gate.evidence import create_gate_manifest
from scripts.uce_gate.evidence import prepare_evidence_layout
from scripts.uce_gate.evidence import resolve_evidence_layout
from scripts.uce_gate.runtime import GateResult
from scripts.uce_gate.finalize import write_validated_state


def _workflow(path: str) -> dict[str, object]:
    payload = yaml.safe_load(Path(path).read_text(encoding="utf-8"))
    if True in payload and "on" not in payload:
        payload["on"] = payload.pop(True)
    return payload


def _run_blocks(job: dict[str, object]) -> list[str]:
    return [str(step["run"]) for step in job["steps"] if "run" in step]


def test_uce_nightly_preserves_acceptance_push_and_manual_triggers() -> None:
    workflow = _workflow(".github/workflows/uce_nightly.yml")
    triggers = workflow["on"]

    assert "push" in triggers
    assert triggers["push"]["branches"] == ["master", "main", "develop"]
    assert "workflow_dispatch" in triggers


def test_uce_nightly_uploads_archive_envelope() -> None:
    workflow = _workflow(".github/workflows/uce_nightly.yml")
    job = workflow["jobs"]["uce_nightly"]
    upload = next(
        step for step in job["steps"] if step.get("name") == "Upload UCE nightly evidence [required]"
    )
    paths = str(upload["with"]["path"])

    assert "archive-envelope.json" in paths


def test_uce_nightly_runs_only_the_ordinary_build() -> None:
    workflow = _workflow(".github/workflows/uce_nightly.yml")
    job = workflow["jobs"]["uce_nightly"]
    run_blocks = _run_blocks(job)
    nightly = [block for block in run_blocks if "run_uce_gate.py" in block]
    assert len(nightly) == 1
    assert "--tier nightly" in nightly[0] and "--build-dir build-nightly" in nightly[0]
    assert all(
        "run_uce_sanitizers.py" not in block and "-fsanitize=" not in block for block in run_blocks
    )
    assert all(
        "uce-sanitizers" not in step.get("with", {}).get("path", "") for step in job["steps"]
    )


@pytest.mark.parametrize(
    "configure,build,changed,violation",
    [
        (0, 0, False, None),
        (1, None, False, "sanitizer_config_failed"),
        (0, 2, False, "sanitizer_build_failed"),
        (0, 0, True, "sanitizer_preparation_failed"),
    ],
)
def test_asan_build_never_launches_tests_or_claims_a_runtime_pass(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    configure: int,
    build: int | None,
    changed: bool,
    violation: str | None,
) -> None:
    commands = []
    fingerprints = iter(["source", "changed" if changed else "source"])

    def fingerprint(*args, **kwargs):
        return {"available": True, "combined": next(fingerprints)}

    def run(command, **kwargs):
        commands.append(command[:2])
        assert command[0] == "cmake", "构建不能自动启动任何测试入口"
        return configure if command[1] == "-S" else build

    monkeypatch.setattr(sanitizer, "capture_candidate_fingerprint", fingerprint)
    monkeypatch.setattr(sanitizer, "run_command", run)
    monkeypatch.setenv("ASAN_OPTIONS", "detect_leaks=0:log_path=./test '$HOME'")
    monkeypatch.setenv("TSAN_OPTIONS", "history_size=7")
    output = tmp_path / "manual tests"
    code = sanitizer.main(
        [
            "--profile", "asan-ubsan-lsan",
            "--build-dir", str(tmp_path / "build"),
            "--output-dir", str(output),
        ]
    )
    expected = [["cmake", "-S"]]
    if configure == 0:
        expected.append(["cmake", "--build"])
    assert commands == expected
    report = json.loads((output / "report.json").read_text(encoding="utf-8"))
    assert report["configure_returncode"] == configure and report["build_returncode"] == build
    assert report["subject_result"] == "NOT_RUN"
    assert report["subject_returncode"] is None and report["subject_commands"] == []
    env_file = output / "sanitizer.env"
    if violation:
        assert code == 3 and report["result"] == "fail"
        assert report["policy_violations"] == [violation]
        assert not env_file.exists()
        return

    assert code == 0 and report["result"] == "built"
    assert report["policy_violations"] == []
    _check_manual_environment(env_file, report["sanitizer_options"])


def _check_manual_environment(path: Path, options: dict[str, str]) -> None:
    assert set(options) == {"ASAN_OPTIONS", "UBSAN_OPTIONS", "LSAN_OPTIONS"}
    result = subprocess.run(
        ["sh", "-c", '. "$1" && env', "sh", str(path)],
        env={},
        text=True,
        capture_output=True,
        check=True,
    )
    exported = dict(line.split("=", 1) for line in result.stdout.splitlines() if "=" in line)
    assert "TSAN_OPTIONS" not in exported
    assert all(exported[name] == value for name, value in options.items())
    assert "log_path=./test '$HOME'" in exported["ASAN_OPTIONS"]
    assert "detect_leaks=1" in exported["ASAN_OPTIONS"]
    assert "halt_on_error=1" in exported["UBSAN_OPTIONS"]
    assert "exitcode=23" in exported["LSAN_OPTIONS"]


def test_tsan_still_runs_its_own_diagnostics_after_build(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(
        sanitizer, "capture_candidate_fingerprint",
        lambda *args, **kwargs: {"available": True, "combined": "source"},
    )
    monkeypatch.setattr(sanitizer, "run_command", lambda *args, **kwargs: 0)
    monkeypatch.delenv("TSAN_OPTIONS", raising=False)
    output = tmp_path / "evidence"
    code = sanitizer.main(
        ["--profile", "tsan", "--build-dir", str(tmp_path / "build"), "--output-dir", str(output)]
    )
    report = json.loads((output / "report.json").read_text(encoding="utf-8"))
    assert code == 3 and report["tsan"]["stage"] == "environment"
    assert report["subject_returncode"] != 0
    assert report["policy_violations"] == ["sanitizer_subject_failed"]
    assert not (output / "sanitizer.env").exists()


def test_uce_workload_exception_is_structured_and_archived(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    build_dir = tmp_path / "build"
    build_dir.mkdir()

    def raise_workload(**_: object) -> list[Path]:
        raise RuntimeError("synthetic workload failure")

    monkeypatch.setattr(orchestrator, "_run_gate_workload", raise_workload)

    rc = orchestrator.run_uce_gate(
        repo_root=Path(__file__).resolve().parents[1],
        build_dir=build_dir,
        tier="pr",
        run_id="exception-run",
        evidence_root_arg=str(tmp_path / "evidence"),
    )

    evidence_dir = tmp_path / "evidence" / "exception-run"
    manifest = json.loads((evidence_dir / "manifest.json").read_text(encoding="utf-8"))
    assert rc == 3
    assert manifest["result"] == "fail"
    assert "gate_exception" in manifest["policy_violations"]
    assert manifest["exception"]["type"] == "RuntimeError"
    assert (evidence_dir / "logs" / "gate_exception.log").exists()
    assert manifest["candidate_fingerprint"]["head"]
    assert (evidence_dir / "meta" / "candidate_fingerprint.json").exists()
    assert (tmp_path / "evidence" / "exception-run.tar.gz").exists()


@pytest.mark.parametrize(
    ("gate_id", "policy_code"),
    [
        ("public_api_slow", "gate_public_api_slow_failed"),
        ("capability", "gate_capability_failed"),
    ],
)
def test_acceptance_label_failure_is_fail_closed(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    gate_id: str,
    policy_code: str,
) -> None:
    build_dir = tmp_path / "build"
    evidence_dir = tmp_path / "evidence"
    build_dir.mkdir()
    evidence_dir.mkdir()
    manifest = {
        "policy_violations": [],
        "results": [],
        "artifacts": {},
        "contracts": {},
    }

    def fake_run_gate(
        current_id: str,
        command: list[str],
        log_path: Path,
        *,
        cwd: Path,
        env: dict[str, str] | None = None,
    ) -> GateResult:
        del command, cwd, env
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text("failure\n", encoding="utf-8")
        return GateResult(current_id, [], 1 if current_id == gate_id else 0, 0.001, log_path)

    monkeypatch.setattr(ctest_gates, "run_gate", fake_run_gate)
    runner = ctest_gates.run_public_api_slow_gate if gate_id == "public_api_slow" else ctest_gates.run_capability_gate

    runner(Path(__file__).resolve().parents[1], build_dir, evidence_dir, manifest)

    assert policy_code in manifest["policy_violations"]
    assert manifest["contracts"][f"qtest_{gate_id}@v1"]["result"] == "fail"


@pytest.mark.parametrize(
    ("gate_id", "policy_code"),
    [
        ("public_api_slow", "gate_public_api_slow_failed"),
        ("capability", "gate_capability_failed"),
    ],
)
def test_acceptance_label_listing_failure_is_fail_closed(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    gate_id: str,
    policy_code: str,
) -> None:
    build_dir = tmp_path / "build"
    evidence_dir = tmp_path / "evidence"
    build_dir.mkdir()
    evidence_dir.mkdir()
    manifest = {"policy_violations": [], "results": [], "artifacts": {}, "contracts": {}}

    def fake_run_gate(
        current_id: str,
        command: list[str],
        log_path: Path,
        *,
        cwd: Path,
        env: dict[str, str] | None = None,
    ) -> GateResult:
        del command, cwd, env
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text("listing failed\n", encoding="utf-8")
        return GateResult(current_id, [], 1 if current_id == f"{gate_id}_list" else 0, 0.001, log_path)

    monkeypatch.setattr(ctest_gates, "run_gate", fake_run_gate)
    runner = ctest_gates.run_public_api_slow_gate if gate_id == "public_api_slow" else ctest_gates.run_capability_gate

    runner(Path(__file__).resolve().parents[1], build_dir, evidence_dir, manifest)

    assert policy_code in manifest["policy_violations"]
    assert manifest["contracts"][f"qtest_{gate_id}@v1"]["result"] == "fail"


def test_httpbin_start_failure_is_fail_closed(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    repo_root = Path(__file__).resolve().parents[1]
    evidence_dir = tmp_path / "evidence"
    evidence_dir.mkdir()
    manifest = {"policy_violations": [], "results": [], "artifacts": {}, "contracts": {}}

    def fake_start(_repo_root: Path, env_file: Path, log_path: Path, _manifest: dict[str, object]) -> GateResult:
        del _repo_root, _manifest
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text("docker unavailable\n", encoding="utf-8")
        return GateResult("httpbin_start", [], 1, 0.001, log_path)

    def fake_stop(_repo_root: Path, _container: str, log_path: Path, _manifest: dict[str, object]) -> GateResult:
        del _repo_root, _container, _manifest
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text("stopped\n", encoding="utf-8")
        return GateResult("httpbin_stop", [], 0, 0.001, log_path)

    monkeypatch.setattr(httpbin, "_start_httpbin", fake_start)
    monkeypatch.setattr(httpbin, "_stop_httpbin", fake_stop)

    env_values, _results, violations = httpbin.run_httpbin_gate(
        repo_root,
        tmp_path / "build",
        evidence_dir,
        manifest,
    )

    assert env_values == {}
    assert "env_preflight_httpbin_start_failed" in violations
    assert "env_preflight_httpbin_env_missing" in violations
    assert "env_preflight_httpbin_url_missing" in violations
    assert (evidence_dir / "httpbin" / "httpbin_unavailable.txt").exists()


def test_httpbin_env_parse_failure_is_fail_closed(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    repo_root = Path(__file__).resolve().parents[1]
    evidence_dir = tmp_path / "evidence"
    evidence_dir.mkdir()
    manifest = {"policy_violations": [], "results": [], "artifacts": {}, "contracts": {}}

    def fake_start(_repo_root: Path, env_file: Path, log_path: Path, _manifest: dict[str, object]) -> GateResult:
        del _repo_root, _manifest
        env_file.parent.mkdir(parents=True, exist_ok=True)
        env_file.write_text('export QCURL_HTTPBIN_URL="http://127.0.0.1:1\n', encoding="utf-8")
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text("started\n", encoding="utf-8")
        return GateResult("httpbin_start", [], 0, 0.001, log_path)

    def fake_stop(_repo_root: Path, _container: str, log_path: Path, _manifest: dict[str, object]) -> GateResult:
        del _repo_root, _container, _manifest
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text("stopped\n", encoding="utf-8")
        return GateResult("httpbin_stop", [], 0, 0.001, log_path)

    monkeypatch.setattr(httpbin, "_start_httpbin", fake_start)
    monkeypatch.setattr(httpbin, "_stop_httpbin", fake_stop)

    _env_values, _results, violations = httpbin.run_httpbin_gate(
        repo_root,
        tmp_path / "build",
        evidence_dir,
        manifest,
    )

    assert "env_preflight_httpbin_env_parse_error" in violations
    assert "env_preflight_httpbin_url_missing" in violations
    assert (evidence_dir / "httpbin" / "httpbin_env_parse_error.txt").exists()


def test_required_artifact_deleted_before_validation_is_fail_closed(tmp_path: Path) -> None:
    repo_root = Path(__file__).resolve().parents[1]
    layout = resolve_evidence_layout(repo_root, tmp_path / "build", run_id="artifact-delete", evidence_root_arg=str(tmp_path / "evidence"))
    prepare_evidence_layout(layout)
    manifest = create_gate_manifest(
        repo_root=repo_root,
        build_dir=tmp_path / "build",
        layout=layout,
        tier="pr",
        run_id="artifact-delete",
        environment={},
    )
    required = layout.evidence_dir / "required.txt"
    required.write_text("present\n", encoding="utf-8")
    from scripts.uce.manifest import add_artifact

    add_artifact(manifest, artifact_id="required_probe", path="required.txt", kind="report", required=True)
    required.unlink()

    missing = write_validated_state(layout, manifest, "pr")

    assert "required_probe" in missing
    assert "artifact_required_missing" in manifest["policy_violations"]
    assert manifest["result"] == "fail"


def test_packaging_failure_retains_required_archive_signal(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    repo_root = Path(__file__).resolve().parents[1]
    layout = resolve_evidence_layout(repo_root, tmp_path / "build", run_id="pack-fail", evidence_root_arg=str(tmp_path / "evidence"))
    prepare_evidence_layout(layout)
    manifest = create_gate_manifest(
        repo_root=repo_root,
        build_dir=tmp_path / "build",
        layout=layout,
        tier="pr",
        run_id="pack-fail",
        environment={},
    )

    def fail_packaging(*_: object, **__: object) -> None:
        raise OSError("synthetic tar failure")

    monkeypatch.setattr(evidence, "tar_gz_dir", fail_packaging)
    evidence.package_evidence_bundle(layout, manifest)
    write_validated_state(layout, manifest, "pr")

    assert "packaging_tar_gz_failed" in manifest["policy_violations"]
    assert "artifact_required_missing" in manifest["policy_violations"]
    assert "archive_bundle" not in manifest["artifacts"]


def test_missing_archive_source_is_structured(tmp_path: Path) -> None:
    repo_root = Path(__file__).resolve().parents[1]
    layout = resolve_evidence_layout(repo_root, tmp_path / "build", run_id="missing-archive", evidence_root_arg=str(tmp_path / "evidence"))
    prepare_evidence_layout(layout)
    manifest = create_gate_manifest(
        repo_root=repo_root,
        build_dir=tmp_path / "build",
        layout=layout,
        tier="pr",
        run_id="missing-archive",
        environment={},
    )

    evidence.write_archive_envelope(layout, manifest)

    assert "archive_envelope_source_missing" in manifest["policy_violations"]
    assert manifest["packaging"]["envelope_error"]


def test_archive_envelope_read_failure_is_structured(tmp_path: Path) -> None:
    repo_root = Path(__file__).resolve().parents[1]
    layout = resolve_evidence_layout(repo_root, tmp_path / "build", run_id="read-fail", evidence_root_arg=str(tmp_path / "evidence"))
    prepare_evidence_layout(layout)
    manifest = create_gate_manifest(
        repo_root=repo_root,
        build_dir=tmp_path / "build",
        layout=layout,
        tier="pr",
        run_id="read-fail",
        environment={},
    )
    layout.tar_path.mkdir(parents=True)

    evidence.write_archive_envelope(layout, manifest)

    assert "archive_envelope_read_failed" in manifest["policy_violations"]


def test_archive_envelope_write_failure_is_structured(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    repo_root = Path(__file__).resolve().parents[1]
    layout = resolve_evidence_layout(repo_root, tmp_path / "build", run_id="write-fail", evidence_root_arg=str(tmp_path / "evidence"))
    prepare_evidence_layout(layout)
    manifest = create_gate_manifest(
        repo_root=repo_root,
        build_dir=tmp_path / "build",
        layout=layout,
        tier="pr",
        run_id="write-fail",
        environment={},
    )
    layout.tar_path.write_bytes(b"tar\n")

    def fail_write(*_: object, **__: object) -> None:
        raise OSError("envelope disk failure")

    monkeypatch.setattr(evidence, "write_json", fail_write)
    evidence.write_archive_envelope(layout, manifest)

    assert "archive_envelope_write_failed" in manifest["policy_violations"]
