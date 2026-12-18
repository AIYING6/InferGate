#!/usr/bin/env python3
"""Fast source-tree hygiene checks used by CI.

The check intentionally validates what the public repository claims and ships;
it does not infer external-service success from Docker availability alone.
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]

REQUIRED_PATHS = (
    "CMakeLists.txt",
    "CMakePresets.json",
    "vcpkg.json",
    "README.md",
    ".clang-format",
    ".clang-tidy",
    ".github/workflows/ci.yml",
    "docs/LIMITATIONS.md",
    "docs/DESIGN.md",
    "docs/BENCHMARK_PLAN.md",
    "docs/BENCHMARK_RESULTS.md",
    "docs/ARCHITECTURE.md",
    "docs/CODE_TOUR.md",
    "docs/ENGINEERING_WALKTHROUGH.md",
    "NebulaRPC/CMakeLists.txt",
    "NebulaRPC/proto/rpc_metadata.proto",
    "NebulaRPC/tools/generate_rpc_metadata_schema.py",
    "InferGate/CMakeLists.txt",
    "scripts/bootstrap_vcpkg.sh",
    "scripts/quickstart.sh",
    "scripts/run_infergate_load.sh",
    "scripts/run_infergate_multireactor_test.sh",
    "scripts/run_infergate_metrics_test.sh",
    "scripts/run_redis_multi_proxy_test.sh",
    "scripts/run_infergate_scheduler_benchmark.sh",
    "scripts/run_infergate_real_backend_benchmark.sh",
    "scripts/real_openai_replay.py",
    "scripts/run_soak.sh",
    "scripts/render_external_results.py",
    "docs/REPRODUCIBILITY.md",
    "docs/PROJECT_PROVENANCE.md",
    "THIRD_PARTY_NOTICES.md",
    "deploy/docker-compose.yml",
)

FORBIDDEN_ROOT_DIR_PREFIXES = ("build", "benchmark-output")
FORBIDDEN_VALIDATION_SUFFIXES = (".sst", ".bloom", ".log")
FORBIDDEN_README_CLAIMS = ("pass=4 pending=0 fail=0",)

FORBIDDEN_SCRIPT_NAME_PARTS = ("run_stage", "run_v2_", "probe_stage")
FORBIDDEN_GENERATED_DIRS = ("__pycache__", ".pytest_cache")
FORBIDDEN_STAGE_DIRS: tuple[str, ...] = ()


def fail(message: str) -> None:
    print(f"ERROR: {message}", file=sys.stderr)
    raise SystemExit(1)


def main() -> None:
    for relative in REQUIRED_PATHS:
        if not (ROOT / relative).is_file():
            fail(f"required source file is missing: {relative}")

    for child in ROOT.iterdir():
        if child.is_dir() and any(child.name.startswith(prefix) for prefix in FORBIDDEN_ROOT_DIR_PREFIXES):
            fail(f"generated build directory must not be shipped: {child.name}")

    validation = ROOT / "validation"
    if validation.exists():
        for path in validation.rglob("*"):
            if not path.is_file() or path.name == "README.md":
                continue
            if path.suffix in FORBIDDEN_VALIDATION_SUFFIXES or path.name.endswith(".sst.bloom"):
                fail(f"generated validation artifact must not be committed: {path.relative_to(ROOT)}")

    for path in ROOT.rglob("*"):
        if path.is_dir() and path.name in FORBIDDEN_GENERATED_DIRS:
            fail(f"generated cache directory must not be shipped: {path.relative_to(ROOT)}")

    deploy = ROOT / "deploy"
    if deploy.exists():
        for path in deploy.rglob("*"):
            if path.is_dir() and path.name in FORBIDDEN_STAGE_DIRS:
                fail(f"legacy stage directory must not be shipped: {path.relative_to(ROOT)}")

    scripts_dir = ROOT / "scripts"
    shell_scripts = []
    for path in scripts_dir.iterdir():
        if path.is_file() and any(part in path.name for part in FORBIDDEN_SCRIPT_NAME_PARTS):
            fail(f"legacy stage/version script must not be shipped: {path.name}")
        if path.is_file() and path.suffix == ".sh":
            shell_scripts.append(path)

    # POSIX executable bits are meaningful on Linux/macOS and are preserved by
    # Git. Windows/NTFS does not expose the same mode semantics after extracting
    # a ZIP, so a filesystem-mode check there would be a false failure. If the
    # Windows tree is already a Git repository, validate the index mode instead;
    # otherwise print an actionable note for the later import step.
    if os.name != "nt":
        non_executable = [
            path.relative_to(ROOT).as_posix()
            for path in sorted(shell_scripts)
            if not (path.stat().st_mode & 0o111)
        ]
        if non_executable:
            fail(
                "shell scripts must be executable in the release tree: "
                + ", ".join(non_executable)
            )
    else:
        try:
            inside_git = subprocess.run(
                ["git", "rev-parse", "--is-inside-work-tree"],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                check=False,
            ).stdout.strip() == "true"
        except OSError:
            inside_git = False

        if inside_git:
            proc = subprocess.run(
                ["git", "ls-files", "--stage", "--", "scripts/*.sh"],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                check=False,
            )
            if proc.returncode != 0:
                fail(f"unable to inspect Git shell-script modes: {proc.stderr.strip()}")
            bad_index_modes = []
            for line in proc.stdout.splitlines():
                if "\t" not in line:
                    continue
                metadata, relative = line.split("\t", 1)
                mode = metadata.split()[0]
                if relative.endswith(".sh") and mode != "100755":
                    bad_index_modes.append(f"{relative} ({mode})")
            if bad_index_modes:
                fail(
                    "Git index records shell scripts without executable mode; run "
                    "`python scripts/prepare_git_filemodes.py` after `git add -A`: "
                    + ", ".join(bad_index_modes)
                )
        else:
            print(
                "SOURCE_HYGIENE_NOTE: Windows filesystems do not preserve POSIX executable bits. "
                "After `git init` and `git add -A`, run "
                "`python scripts/prepare_git_filemodes.py` before committing."
            )

    readmes = [ROOT / "README.md", ROOT / "InferGate/README.md"]
    combined = "\n".join(path.read_text(encoding="utf-8") for path in readmes)
    for statement in FORBIDDEN_README_CLAIMS:
        if statement in combined:
            fail(f"README contains obsolete/overstated claim: {statement}")

    production_roots = (
        ROOT / "NebulaRPC/include",
        ROOT / "NebulaRPC/src",
        ROOT / "InferGate/include",
        ROOT / "InferGate/src",
        ROOT / "InferGate/apps",
        ROOT / "NebulaRPC/apps",
    )
    forbidden_source_markers = ("Teaching estimator",)
    for source_root in production_roots:
        for path in source_root.rglob("*"):
            if not path.is_file() or path.suffix not in {".h", ".hpp", ".cc", ".cpp"}:
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            for marker in forbidden_source_markers:
                if marker in text:
                    fail(f"tutorial-only source marker remains in {path.relative_to(ROOT)}: {marker}")
            for line_number, line in enumerate(text.splitlines(), start=1):
                if len(line) > 160:
                    fail(
                        f"suspicious minified source line in {path.relative_to(ROOT)}:"
                        f"{line_number} ({len(line)} chars)"
                    )
                for literal in re.findall(r'"((?:\\.|[^"\\])*)"', line):
                    if re.search(r"[\u4e00-\u9fff]", literal):
                        fail(
                            f"non-English production string in {path.relative_to(ROOT)}:"
                            f"{line_number}"
                        )


    cmake_files = [ROOT / "CMakeLists.txt", ROOT / "NebulaRPC/CMakeLists.txt",
                   ROOT / "InferGate/CMakeLists.txt"]
    for path in cmake_files:
        text = path.read_text(encoding="utf-8", errors="replace")
        for line_number, line in enumerate(text.splitlines(), start=1):
            for literal in re.findall(r'"((?:\\.|[^"\\])*)"', line):
                if re.search(r"[\u4e00-\u9fff]", literal):
                    fail(
                        f"non-English CMake diagnostic/string in {path.relative_to(ROOT)}:"
                        f"{line_number}"
                    )

    telemetry_header = (ROOT / "InferGate/include/infergate/telemetry/telemetry.h").read_text(encoding="utf-8")
    if "KafkaEventEncoder" in telemetry_header or "KafkaRecord" in telemetry_header:
        fail("telemetry API still implies a Kafka producer-specific implementation")

    print("SOURCE_HYGIENE_PASS")


if __name__ == "__main__":
    main()
