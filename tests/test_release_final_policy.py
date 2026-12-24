from __future__ import annotations

import json
import subprocess
import sys
from copy import deepcopy
from pathlib import Path

import pytest

from scripts import release_identity, run_release_gate, uce_tsan
from tests.test_release_gate_unit import _full_manifest_fixture
from tests.test_release_gate_unit import _init_identity_repo

EXPECTED_GATES = {
    "package_gate_contract",
    "shared_package_candidate",
    "shared_public_api",
    "shared_package_evidence",
    "static_configure",
    "static_package_candidate",
    "static_build",
    "static_package_evidence",
    "strict_qttest",
    "examples_benchmarks_configure",
    "examples_benchmarks_build",
    "deprecated_curl_api_guard",
    "label_matrix_guard",
    "skip_contract_guard",
    "full_ctest",
    "clang_ctest",
    "libcurl_consistency_full",
    "dynamic_symbol_allowlist",
    "other_extras_dynamic_symbol_allowlist",
    "capability_matrix_build",
    "capability_matrix_probe",
    "metadata_scan",
    "doxygen_report",
    "compatibility_reference_capture",
    "compatibility_reference_roundtrip",
}
EXPECTED_ARTIFACTS = {
    "full_ctest_report",
    "clang_ctest_report",
    "parity_report",
    "shared_install_consumer_report",
    "static_install_consumer_report",
    "shared_lifecycle_report",
    "static_lifecycle_report",
    "doxygen_report",
    "core_dynamic_symbols",
    "other_extras_dynamic_symbols",
    "capability_matrix_report",
    "compatibility_reference",
    "compatibility_reference_validation",
    "abi_core_snapshot",
    "abi_other_extras_snapshot",
    "compatibility_roundtrip_report",
    "compatibility_roundtrip_core_full",
    "compatibility_roundtrip_core_residual",
    "compatibility_roundtrip_core_comparison",
    "compatibility_roundtrip_other_extras_full",
    "compatibility_roundtrip_other_extras_residual",
    "compatibility_roundtrip_other_extras_comparison",
}
EXPECTED_TREES = {
    "release-shared",
    "release-static",
    "test-shared-gcc",
    "test-shared-clang",
}


def _verify(fixture, manifest=None) -> int:
    repo, args, steps, original = fixture
    release_identity.write_snapshot(
        args.manifest, manifest if manifest is not None else original
    )
    return run_release_gate._verify_manifest(args, repo, steps)


def test_final_registry_and_verification_need_only_four_producers(
    tmp_path: Path,
) -> None:
    fixture = _full_manifest_fixture(tmp_path)
    _, args, steps, manifest = fixture

    run_release_gate._validate_build_capabilities(args)
    assert len(steps) == len(EXPECTED_GATES)
    assert {step.name for step in steps} == EXPECTED_GATES
    assert set(manifest["gates"]["results"]) == EXPECTED_GATES
    assert set(manifest["gates"]["required"]) == EXPECTED_GATES
    assert set(manifest["evidence_contract"]["artifact_ids"]) == EXPECTED_ARTIFACTS
    assert set(manifest["identity"]["capabilities"]["tree_registry"]) == EXPECTED_TREES
    assert not any("tsan" in part.lower() for step in steps for part in step.command)
    assert _verify(fixture) == 0


def test_script_entrypoint_verifies_candidate_without_pythonpath(
    tmp_path: Path,
) -> None:
    repo, args, _, _ = _full_manifest_fixture(tmp_path)
    argv = ["--abi-mode", "snapshot", "--authority", str(args.authority[0]), "--tier", "full", "--stage", "final", "--manifest", str(args.manifest)]
    for tree_id, record in run_release_gate._tree_registry(args).items():
        argv.extend((f"--{tree_id}-build-dir", str(record["path"])))
    command = (
        "import runpy, sys; from pathlib import Path; "
        f"sys.path.insert(0, {str(Path(run_release_gate.__file__).parent)!r}); "
        f"entry = runpy.run_path({run_release_gate.__file__!r}); "
        f"args = entry['build_parser']().parse_args({argv!r}); "
        f"entry['_resolve_paths'](args, Path({str(repo)!r})); "
        "raise SystemExit(entry['_verify_manifest'](args, "
        f"Path({str(repo)!r}), entry['_selected_steps'](args)))"
    )
    result = subprocess.run(
        [sys.executable, "-I", "-c", command],
        cwd=tmp_path,
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 0, result.stderr
    assert json.loads(result.stdout) == {"result": "pass", "valid": True, "reasons": []}


@pytest.mark.parametrize("status", [None, "fail", "NOT_RUN"])
def test_independent_tsan_absence_or_failure_does_not_change_final(
    tmp_path: Path,
    status: str | None,
) -> None:
    fixture = _full_manifest_fixture(tmp_path)
    repo, _, _, _ = fixture
    diagnostic = repo / "build" / "diagnostic-tsan" / "report.json"
    if status is not None:
        diagnostic.parent.mkdir(parents=True)
        diagnostic.write_text(
            json.dumps({"result": status, "returncode": 3}), encoding="utf-8"
        )

    assert _verify(fixture) == 0


def test_release_cli_rejects_removed_tsan_argument() -> None:
    with pytest.raises(SystemExit) as error:
        run_release_gate.build_parser().parse_args(["--tsan-build-dir", "build-tsan"])
    assert error.value.code == 2


@pytest.mark.parametrize("state", ["missing", "fail", "NOT_RUN"])
def test_every_non_tsan_required_gate_still_blocks_final(
    tmp_path: Path, state: str
) -> None:
    fixture = _full_manifest_fixture(tmp_path)
    original = fixture[3]
    for gate in sorted(EXPECTED_GATES):
        manifest = deepcopy(original)
        if state == "missing":
            manifest["gates"]["results"].pop(gate)
        else:
            manifest["gates"]["results"][gate].update(result=state, returncode=1)
        assert _verify(fixture, manifest) == 1, gate


def test_every_required_artifact_still_blocks_final_when_missing(
    tmp_path: Path,
) -> None:
    fixture = _full_manifest_fixture(tmp_path)
    original = fixture[3]
    for artifact in sorted(EXPECTED_ARTIFACTS):
        manifest = deepcopy(original)
        manifest["artifacts"].pop(artifact)
        assert _verify(fixture, manifest) == 1, artifact


@pytest.mark.parametrize(
    "mutation", ["missing", "duplicate", "replace", "extra-result"]
)
def test_final_gate_registry_is_checked_by_id_not_count(
    tmp_path: Path, mutation: str
) -> None:
    fixture = _full_manifest_fixture(tmp_path)
    manifest = deepcopy(fixture[3])
    gate = "strict_qttest"
    required = manifest["gates"]["required"]
    if mutation == "missing":
        required.remove(gate)
        manifest["gates"]["results"].pop(gate)
    elif mutation == "duplicate":
        required.append(gate)
    elif mutation == "replace":
        required[required.index(gate)] = "invented_gate"
        manifest["gates"]["results"]["invented_gate"] = manifest["gates"][
            "results"
        ].pop(gate)
    else:
        manifest["gates"]["results"]["invented_gate"] = manifest["gates"]["results"][
            gate
        ]
    assert _verify(fixture, manifest) == 1


@pytest.mark.parametrize(
    "optional_artifact", ["asan_ubsan_lsan_report", "uce_report"]
)
@pytest.mark.parametrize("diagnostic_result", [None, "fail", "NOT_RUN"])
def test_optional_sanitizer_and_uce_reports_do_not_change_final_eligibility(
    tmp_path: Path, optional_artifact: str, diagnostic_result: str | None
) -> None:
    fixture = _full_manifest_fixture(tmp_path)
    repo, _, _, _ = fixture
    manifest = deepcopy(fixture[3])
    if diagnostic_result is not None:
        path = repo / "build" / "optional-diagnostics" / f"{optional_artifact}.json"
        manifest["artifacts"][optional_artifact] = {
            "path": str(path),
            "required": False,
            "result": diagnostic_result,
        }

    assert _verify(fixture, manifest) == 0


@pytest.mark.parametrize(
    "removed_artifact", ["asan_ubsan_lsan_report", "uce_report"]
)
def test_removed_diagnostic_reports_cannot_be_required_artifacts(
    tmp_path: Path, removed_artifact: str
) -> None:
    fixture = _full_manifest_fixture(tmp_path)
    repo, _, _, _ = fixture
    path = repo / "build" / "optional-diagnostics" / f"{removed_artifact}.json"
    path.parent.mkdir(parents=True)
    path.write_text("optional diagnostic report\n", encoding="utf-8")
    manifest = deepcopy(fixture[3])
    manifest["artifacts"][removed_artifact] = {
        "path": str(path),
        "required": True,
        "kind": "gate-output",
        "sha256": release_identity.file_sha256(path),
    }

    assert _verify(fixture, manifest) == 1


def test_old_six_tree_manifest_is_not_current_policy_evidence(tmp_path: Path) -> None:
    fixture = _full_manifest_fixture(tmp_path)
    repo, _, _, original = fixture
    manifest = deepcopy(original)
    manifest["identity"]["capabilities"]["tree_registry"]["tsan"] = {
        "tree_id": "tsan",
        "path": str(repo / "build" / "tsan"),
    }
    command = ["python3", "scripts/run_uce_sanitizers.py", "--profile", "tsan"]
    manifest["identity"]["commands"].append(command)
    manifest["gates"]["required"].append("package_tsan")
    manifest["gates"]["results"]["package_tsan"] = {
        "result": "pass",
        "returncode": 0,
        "command": command,
        "producerTreeId": "tsan",
    }
    manifest["identity_digest"] = release_identity._digest(manifest["identity"])
    assert _verify(fixture, manifest) == 1


@pytest.mark.parametrize("field", ["command", "producerTreeId"])
def test_final_rejects_gate_provenance_drift_without_report(
    tmp_path: Path, field: str
) -> None:
    fixture = _full_manifest_fixture(tmp_path)
    manifest = deepcopy(fixture[3])
    manifest["gates"]["results"]["strict_qttest"][field] = (
        ["true"] if field == "command" else "release-shared"
    )
    assert _verify(fixture, manifest) == 1


def test_independent_tsan_still_fails_without_instrumented_qt(tmp_path: Path) -> None:
    (tmp_path / "CMakeCache.txt").write_text(
        "QT_FEATURE_sanitize_thread:INTERNAL=OFF\n", encoding="utf-8"
    )

    def unexpected_run(*args, **kwargs):
        pytest.fail("TSan subjects must not run after failed environment validation")

    result = uce_tsan.run_tsan_subjects(
        tmp_path,
        tmp_path,
        tmp_path,
        {},
        websocket_available=False,
        run=unexpected_run,
    )
    assert result["returncode"] != 0
    assert result["stage"] == "environment"
    assert result["commands"] == []


def test_package_registry_does_not_make_optional_sanitizers_required() -> None:
    repo = Path(__file__).resolve().parents[1]
    contract = json.loads(
        (repo / "tests/public_api/package_gate_manifest.json").read_text(
            encoding="utf-8"
        )
    )
    assert set(contract["deliveryTargets"]) == {
        "Core",
        "BlockingExtras",
        "TestSupport",
        "OtherExtras",
    }
    for delivery in contract["deliveryTargets"].values():
        assert "recommendedSanitizerProfiles" not in delivery
        assert "sanitizerEvidence" not in delivery
