#!/usr/bin/env python3
"""Golden snapshot tests for the shader cook.

Cooks one representative shader per remediation class and compares the
WGSL against the committed snapshot in golden/, ignoring trailing whitespace. A committed snapshot
that is not in normalized form fails, also when the toolchain is missing. A diff means the toolchain
moved (naga/tint/glslc version bump) or a shader/include changed — both are
events a human should look at, not absorb silently. Regenerate deliberately
with --update after verifying the cause.

Additional production shaders must pass the Web validators without
pinning their generated source to a snapshot.
"""

from __future__ import annotations

import argparse
import difflib
import subprocess
import sys
import tempfile
from pathlib import Path

# Isolated mode (-I) does not put the script's folder on the path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import shadercook  # noqa: E402

kRoot = Path(__file__).resolve().parent
kRepo = kRoot.parent.parent
kShaders = kRepo / "Engine/Modules/Rendering/Shaders"
kGolden = kRoot / "golden"
# CTest reports this exit code as SKIPPED (SKIP_RETURN_CODE).
kCannotRun = 125

# One per remediation class: plain compute, combined-sampler split (post fx),
# derivative hoist + uniformity (ocean reflected caustics), lod-0 LUT taps (sky),
# constant-bound barrier walk + spec-const pin (skinning), write-only storage
# buffer cooked read_write (sun glare casters), write-only storage image kept
# write (depth copy), an atomic that reads a loop-header phi (grass plan).
# Paths are relative to the repository root.
kCases = [
    "Engine/Modules/Rendering/Shaders/auto_exposure_histogram.comp",
    "Engine/Modules/Rendering/Shaders/bloom_blur_h.frag",
    "Engine/Modules/Rendering/Shaders/Ocean/ocean_lightshafts.frag",
    "Engine/Modules/Rendering/Shaders/sky_render.frag",
    "Engine/Modules/Rendering/Shaders/animation_skinning.comp",
    "Engine/Modules/Rendering/Shaders/sun_glare_casters.comp",
    "Engine/Modules/Rendering/Shaders/depth_copy.comp",
    "Engine/Modules/TerrainGrass/Shaders/TerrainGrass/terrain_grass_plan.comp",
]

# The tiled foam barrier must remain uniform. Spray exercises the unsigned
# displacement band arithmetic in the shared ocean include.
kValidationCases = [
    "Engine/Modules/Rendering/Shaders/Ocean/ocean_foam_sim.comp",
    "Engine/Modules/Rendering/Shaders/Ocean/ocean_spray_gpu_sim.comp",
]


def NormalizeSnapshot(text: str) -> str:
    # Naga emits trailing spaces on some binding-attribute lines.
    return "\n".join(line.rstrip() for line in text.splitlines()) + "\n"


def UnnormalizedSnapshotFailures() -> list[str]:
    # A snapshot that --update would rewrite with no change of content is a failure.
    failures = []
    for snapshot in sorted(kGolden.glob("*.wgsl")):
        text = snapshot.read_text()
        if text != NormalizeSnapshot(text):
            failures.append(f"{snapshot.relative_to(kRoot)}: not in normalized form "
                            "(trailing whitespace or no final newline); run --update")
    return failures


def Cook(source: Path, out_dir: Path) -> Path:
    result = subprocess.run(
        [sys.executable, str(kRoot / "shadercook.py"),
         "-D", "GE_COMPAT_PROFILE",
         "-I", str(kShaders / "Includes"),
         "-I", str(kShaders),
         "--out-dir", str(out_dir),
         str(source)],
        capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit(f"cook failed for {source.name}:\n{result.stderr}")
    return out_dir / (source.stem + ".wgsl")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--update", action="store_true",
                        help="regenerate the snapshots from the current toolchain")
    args = parser.parse_args()

    # The snapshot check needs no toolchain, so it runs before the skip.
    if not args.update:
        unnormalized = UnnormalizedSnapshotFailures()
        if unnormalized:
            print("GOLDEN FAILURES:\n" + "\n".join(unnormalized), file=sys.stderr)
            return 1

    # The cook needs naga; a clone that has not run toolchain/setup.py has none.
    if shadercook.FindTool("naga", None) is None:
        print("SKIP: naga not found - run Tools/ShaderCook/toolchain/setup.py to fetch it")
        return kCannotRun

    kGolden.mkdir(exist_ok=True)
    failures = []
    with tempfile.TemporaryDirectory() as tempdir:
        out_dir = Path(tempdir)
        for case in kValidationCases:
            Cook(kRepo / case, out_dir)
        for case in kCases:
            cooked = Cook(kRepo / case, out_dir)
            snapshot = kGolden / cooked.name
            if args.update:
                snapshot.write_text(NormalizeSnapshot(cooked.read_text()))
                print(f"updated {snapshot.relative_to(kRoot)}")
                continue
            if not snapshot.exists():
                failures.append(f"{case}: no snapshot (run --update once)")
                continue
            got = NormalizeSnapshot(cooked.read_text())
            want = NormalizeSnapshot(snapshot.read_text())
            if got != want:
                diff = "".join(difflib.unified_diff(
                    want.splitlines(keepends=True), got.splitlines(keepends=True),
                    fromfile=str(snapshot.name) + " (golden)",
                    tofile=str(cooked.name) + " (cooked)", n=2))
                failures.append(f"{case}: WGSL drifted\n{diff[:2000]}")
    if failures:
        print("GOLDEN FAILURES:\n" + "\n".join(failures), file=sys.stderr)
        return 1
    if not args.update:
        print(f"golden OK ({len(kCases)} snapshots match, {len(kValidationCases)} validation checks)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
