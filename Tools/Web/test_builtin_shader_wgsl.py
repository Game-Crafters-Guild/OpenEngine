#!/usr/bin/env python3
"""Cook every built-in shader stage a web build ships to WGSL.

The stages are the union of the lists builtin_shader_cook.py cooks: the packages
and the package-less stage shaders of the runtime and of the editor's overlays. A
stage that naga or tint refuses fails here, at the
gate, instead of at the release package cook. Missing tools fail with exit 1 on
any host supported by Tools/ShaderCook/toolchain/manifest.json (and whenever
only glslc is missing). Exit 125 (CTest SKIPPED) only when the host is marked
unavailable or absent in manifest.json and naga or tint is missing.
"""

from __future__ import annotations

import json
import os
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import builtin_shader_cook as cook  # noqa: E402
import shadercook  # noqa: E402  (on the path through builtin_shader_cook)

kCannotRun = 125
kShaderSourceDir = cook.kRepoRoot / "Engine" / "Modules" / "Rendering" / "Shaders"
kToolchainManifest = cook.kRepoRoot / "Tools" / "ShaderCook" / "toolchain" / "manifest.json"


def PackageStages() -> set[tuple[str, tuple[str, ...], bool]]:
    """(GLSL source, extra defines, shared include roots) for every built-in stage.

    A package stage cooks without the shared roots, a stage shader with them, as in builtin_shader_cook.py.
    """
    stages: set[tuple[str, tuple[str, ...], bool]] = set()
    for packages in (cook.kPackages, cook.kEditorPackages):
        for package in packages.values():
            for stageSource in package.values():
                sourceName, defines = (stageSource, []) if isinstance(stageSource, str) else stageSource
                stages.add((sourceName, tuple(defines), False))
    for sourceName, defines in [*cook.kStageShaders.values(), *cook.kEditorStageShaders.values()]:
        stages.add((sourceName, tuple(defines), True))
    return stages


def CookStage(stage: tuple[str, tuple[str, ...], bool], toolchain, scratchRoot: Path) -> str | None:
    """Return None when the stage cooks, else a one-line failure."""
    sourceName, defines, sharedRoots = stage
    glslc, naga, tint = toolchain
    source = cook.ResolveShaderSource(sourceName, kShaderSourceDir)
    stageName = cook.kStageByExtension.get(source.suffix)
    if stageName is None:
        return f"{sourceName}: cannot infer a stage"
    scratch = Path(tempfile.mkdtemp(dir=scratchRoot))
    includeDirs = [kShaderSourceDir, source.parent] + (cook.kSharedShaderRoots if sharedRoots else [])
    try:
        shadercook.CookFile(source, stageName, glslc, naga, tint, True,
                            cook.kWebDefines + list(defines), includeDirs,
                            scratch / f"{source.stem}.wgsl", scratch)
    except shadercook.CookError as error:
        detail = " | ".join(line for line in str(error).splitlines()[1:4] if line.strip())
        return f"{sourceName} {list(defines)}: {detail}"
    return None


def UnavailableHostReason(host: str | None = None,
                          manifestPath: Path | None = None) -> str | None:
    """Return the unavailability reason when manifest.json does not host translators for host."""
    targetHost = shadercook.HostToolchainDir().name if host is None else host
    manifestFile = kToolchainManifest if manifestPath is None else Path(manifestPath)
    manifest = json.loads(manifestFile.read_text(encoding="utf-8"))
    hosts = manifest.get("hosts", {})
    entry = hosts.get(targetHost) if isinstance(hosts, dict) else None
    if not isinstance(entry, dict):
        return f"host '{targetHost}' is not listed in {manifestFile.name}"
    if "unavailable" in entry:
        return str(entry["unavailable"]) or f"no hosted toolchain for host '{targetHost}'"
    return None


def ResolveToolchain(findToolchain=None, unavailableReason=None, findTool=None):
    """Resolve (glslc, naga, tint) or return (None, exitCode, message).

    Returns exit 125 (CTest SKIPPED) only when manifest.json marks the host
    unavailable (or omits it) and naga or tint is missing. Any missing tool on a
    supported host, or a missing glslc when naga and tint are present, fails with
    exit 1.
    """
    findToolchain = cook.FindToolchain if findToolchain is None else findToolchain
    unavailableReason = UnavailableHostReason if unavailableReason is None else unavailableReason
    findTool = shadercook.FindTool if findTool is None else findTool

    try:
        toolchain = findToolchain()
    except RuntimeError as error:
        reason = unavailableReason()
        if reason is not None:
            missingTranslators = [name for name in ("naga", "tint") if findTool(name, None) is None]
            if missingTranslators:
                names = " and ".join(missingTranslators)
                return None, kCannotRun, f"SKIP: {names} not found ({reason})"
        detail = str(error).replace("\u2014", "-")
        return None, 1, f"FAIL: {detail}"

    if toolchain[2] is None:
        reason = unavailableReason()
        if reason is not None:
            return None, kCannotRun, f"SKIP: tint not found ({reason})"
        return None, 1, "FAIL: tint not found - run Tools/ShaderCook/toolchain/setup.py to fetch it"

    return toolchain, 0, None


def main() -> int:
    toolchain, exitCode, message = ResolveToolchain()
    if toolchain is None:
        print(message)
        return exitCode

    stages = sorted(PackageStages())
    with tempfile.TemporaryDirectory() as tempDir:
        workers = min(cook.kMaxCookWorkers, os.cpu_count() or 1)
        with ThreadPoolExecutor(max_workers=workers) as pool:
            results = list(pool.map(lambda stage: CookStage(stage, toolchain, Path(tempDir)), stages))
    failures = [result for result in results if result is not None]
    for failure in failures:
        print(f"FAIL {failure}")
    print(f"{len(stages) - len(failures)} of {len(stages)} built-in stages cook to WGSL")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
