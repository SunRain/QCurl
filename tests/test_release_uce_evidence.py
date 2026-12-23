from __future__ import annotations

from argparse import Namespace
from pathlib import Path

import pytest

from scripts import run_release_gate
from scripts.release_gate_execution import prepare_artifact_parents
from scripts.release_gate_model import GateStep
from scripts.release_tree_model import tree_path, tree_registry


@pytest.fixture
def full_release_args(tmp_path: Path) -> Namespace:
    """构造真实 full/final 步骤，隔离每棵 producer 的输出目录。"""
    argv = ["--tier", "full", "--stage", "final", "--abi-mode", "none"]
    for tree_id in (
        "release-shared",
        "release-static",
        "test-shared-gcc",
        "test-shared-clang",
    ):
        argv.extend([f"--{tree_id}-build-dir", str(tmp_path / tree_id)])
    return run_release_gate.build_parser().parse_args(argv)


def _step(args: Namespace, name: str) -> GateStep:
    return next(step for step in run_release_gate._selected_steps(args) if step.name == name)


@pytest.mark.parametrize(
    ("gate_id", "tree_id", "report_name"),
    [
        ("full_ctest", "test-shared-gcc", "full-ctest.xml"),
        ("clang_ctest", "test-shared-clang", "clang-ctest.xml"),
    ],
)
def test_release_runner_still_prepares_ctest_report_parents(
    full_release_args: Namespace, gate_id: str, tree_id: str, report_name: str
) -> None:
    report = tree_path(full_release_args, tree_id) / "evidence" / report_name

    prepare_artifact_parents(
        _step(full_release_args, gate_id), tree_registry(full_release_args)
    )

    assert report.parent.is_dir()
    assert not report.exists()
