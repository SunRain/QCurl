from __future__ import annotations

import json
from copy import deepcopy

import pytest

from scripts import release_gate_steps, run_release_gate
from scripts.release_gate_model import GateStep, GateTier


@pytest.mark.parametrize(
    ("text", "tier", "rank"),
    [("fast", GateTier.FAST, 0), ("strict", GateTier.STRICT, 1),
     ("full", GateTier.FULL, 2), ("release", GateTier.RELEASE, 3)],
)
def test_tier_cli_and_json_keep_external_text(text, tier, rank, capsys) -> None:
    args = run_release_gate.build_parser().parse_args(["--tier", text])
    assert args.tier is tier
    assert tier.rank == rank
    step = GateStep("probe", tier, ["true"], "测试步骤")

    run_release_gate._write_plan(args, [step])

    plan = json.loads(capsys.readouterr().out)
    assert plan["tier"] == text
    assert plan["steps"] == [
        {
            "name": "probe",
            "tier": text,
            "description": "测试步骤",
            "command": ["true"],
            "producerTreeId": "",
            "requiredArtifactIds": [],
        }
    ]


@pytest.mark.parametrize("tier", ["fast", "fasst", "FULL", "", None, 0])
def test_step_rejects_untyped_or_invalid_tier_at_construction(tier) -> None:
    with pytest.raises(TypeError, match="GateStep.tier must be a GateTier"):
        GateStep("invalid", tier, ["true"], "测试步骤")


@pytest.mark.parametrize("text", ["fasst", "FULL", ""])
def test_cli_rejects_invalid_tier(text) -> None:
    with pytest.raises(SystemExit) as error:
        run_release_gate.build_parser().parse_args(["--tier", text])
    assert error.value.code == 2


def test_internal_plan_boundary_rejects_invalid_tier_before_filtering() -> None:
    args = run_release_gate.build_parser().parse_args([])
    args.tier = "fasst"
    with pytest.raises(ValueError, match="fasst"):
        release_gate_steps.build_steps(args)
    with pytest.raises(ValueError, match="fasst"):
        run_release_gate._selected_steps(args)


def test_release_final_verifies_two_tree_evidence_and_rejects_missing_results(tmp_path) -> None:
    from scripts import release_identity
    from tests.test_release_gate_unit import _full_manifest_fixture

    repo, args, steps, manifest = _full_manifest_fixture(tmp_path, tier=GateTier.RELEASE)
    expected = {
        "package_gate_contract", "shared_package_candidate", "shared_package_evidence",
        "static_configure", "static_package_candidate", "static_build",
        "static_package_evidence", "dynamic_symbol_allowlist",
        "other_extras_dynamic_symbol_allowlist", "compatibility_reference_capture",
        "compatibility_reference_roundtrip", "metadata_scan", "doxygen_report",
    }
    assert {step.name for step in steps} == expected
    assert set(run_release_gate._tree_registry(args)) == {"release-shared", "release-static"}
    run_release_gate._validate_build_capabilities(args)
    assert run_release_gate._verify_manifest(args, repo, steps) == 0
    for gate in expected:
        changed = deepcopy(manifest)
        changed["gates"]["results"].pop(gate)
        release_identity.write_snapshot(args.manifest, changed)
        assert run_release_gate._verify_manifest(args, repo, steps) == 1, gate
    for artifact in manifest["evidence_contract"]["artifact_ids"]:
        changed = deepcopy(manifest)
        changed["artifacts"].pop(artifact)
        release_identity.write_snapshot(args.manifest, changed)
        assert run_release_gate._verify_manifest(args, repo, steps) == 1, artifact


@pytest.mark.parametrize("mutation", ["missing-static", "same-path", "extra-test-tree"])
def test_release_tier_rejects_invalid_producer_set(tmp_path, mutation) -> None:
    args = run_release_gate.build_parser().parse_args([
        "--tier", "release", "--release-shared-build-dir", "build-shared",
        "--release-static-build-dir", "build-static",
    ])
    if mutation == "missing-static":
        args.release_static_build_dir = None
    elif mutation == "same-path":
        args.release_static_build_dir = args.release_shared_build_dir
    else:
        args.test_shared_gcc_build_dir = tmp_path / "build-tests"
    with pytest.raises(ValueError):
        run_release_gate._resolve_paths(args, tmp_path)


def test_release_final_verifier_rejects_wrong_tier_and_authority(tmp_path) -> None:
    from tests.test_release_gate_unit import _full_manifest_fixture

    repo, args, _, _ = _full_manifest_fixture(tmp_path, tier=GateTier.RELEASE)
    args.tier = GateTier.FULL
    assert run_release_gate._verify_manifest(args, repo, []) == 2
    args.tier = GateTier.RELEASE
    args.authority = []
    assert run_release_gate._verify_manifest(args, repo, []) == 2
