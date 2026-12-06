#!/usr/bin/env python3
"""Every package a web pass loads ships in the web build, or has a stated reason not to.

A source file that loads one built-in package a web target cooks runs in that target. Each other
package that file loads is then cooked for that target too (a list in builtin_shader_cook.py), or it
is a row of kNotCookedForWeb below with the reason the pass runs without it. A package added to such
a pass without a decision fails here, at the gate, instead of in a browser.

The rule runs once for each target in kTargets. A C++ source counts for every target, because all
targets run one Engine wasm. A render graph counts only for the target that ships it.

Only C/C++ sources and headers (with comments stripped) and render graphs count as load sites.
The scan reads only the literal "Shaders/<name>.shaderpkg". It does not see a package whose path
the code builds at run time (OceanShaderProgram builds "Shaders/" + name + ".shaderpkg").

    python Tools/Web/test_builtin_shader_coverage.py
"""

from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import builtin_shader_cook as cook  # noqa: E402

sys.path.insert(0, str(cook.kRepoRoot / "Tools" / "CleanupGate"))
import gate_common  # noqa: E402

# The trees whose sources and render graphs load built-in packages at run time. Tests are not
# load sites: they name packages that do not exist on purpose.
kSearchRoots = ["Engine", "Apps/Player", "Apps/WebLibrary", "Tools/Web/smoke-project"]
kExcludedPathParts = ("/Tests/", "Tests.cpp", "/test_")
kCppExtensions = (".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl")
kRenderGraphExtension = ".rendergraph"
kPackageLiteral = re.compile(r'"Shaders/([A-Za-z0-9_]+)\.shaderpkg"')

# Packages that a pass on the web loads and the web build does not cook, with the reason the
# pass runs without them.
kNotCookedForWeb: dict[str, str] = {
    "ddgi_classify": "the hardware lane's ray queries have no WebGPU equivalent; ddgi_classify_sw runs",
    "ddgi_trace_hw": "the hardware lane's ray queries have no WebGPU equivalent; ddgi_trace_sw runs",
    "ddgi_depth_blend": "the Fine depth tile; the fused ddgi_blend writes the Shared depth tile",
    "ddgi_depth_upload": "the Fine depth tile; the fused ddgi_blend writes the Shared depth tile",
    "ddgi_variability": "the convergence throttle; DDGIProbeFeature checks the kernel before it throttles",
    "hzb_culling": "tint refuses the GPU-driven constructs; culling stays frustum-only",
    "runtime_visibility_aggregate": "tint refuses the GPU-driven constructs; visibility-gated skinning waits",
    "hzb_spd": "binds an array of storage images, which WebGPU cannot bind; HZBBuildNode runs the per-mip chain",
    "hzb_spd_finalize": "binds an array of storage images, which WebGPU cannot bind; HZBBuildNode runs the per-mip chain",
    "hzb_spd_nearest": "binds an array of storage images, which WebGPU cannot bind; HZBBuildNode runs the per-mip chain",
    "hzb_spd_nearest_finalize": "binds an array of storage images, which WebGPU cannot bind; HZBBuildNode runs the "
                                "per-mip chain",
    "taa_resolve_upscale_tile": "only a device that sets prefersSharedMemoryNeighborhoods (Metal on an Apple GPU) "
                                "loads it; WebGPU leaves it false and TemporalAANode loads taa_resolve_upscale",
    "sky_render_fog": "SkyRenderer draws the sky without the height fog's sky fill",
    "sky_stars_billboard_fog": "SkyRenderer draws the stars without the height fog's sky fill",
    "sun_glare_report": "the editor's get_sun_glare debug method loads it on request; the glare draws without it",
    "sun_glare_report_ms": "the editor's get_sun_glare debug method loads it on request; the glare draws without it",
    "volumetric_clouds_noise_normalize": "its ForwardPlus.rendergraph passes declare no WGSL source",
}


# Web target -> the packages its cook ships.
kTargets: dict[str, set[str]] = {
    "player-export": set(cook.kPackages),
    "library-pack": set(cook.kPackages) | set(cook.kLibraryPackages),
    "web-editor": set(cook.kPackages) | set(cook.kEditorPackages),
}
# Render graph folder -> the target that ships the graphs in it.
kGraphTargets = {
    "Tools/Web/smoke-project/Assets/RenderPipelines/": "player-export",
    "Apps/WebLibrary/Assets/RenderPipelines/": "library-pack",
    "Engine/Assets/RenderPipelines/": "web-editor",
}


def TargetsOf(path: str, targets: dict[str, set[str]] = kTargets) -> list[str]:
    """The targets that run the loads in the file at path."""
    if Path(path).suffix.lower() != kRenderGraphExtension:
        return list(targets)
    return [target for folder, target in kGraphTargets.items()
            if path.startswith(folder) and target in targets]


def IsLoadSitePath(path: str) -> bool:
    """True when a tracked path is a C/C++ source or render graph outside tests."""
    if any(part in f"/{path}" for part in kExcludedPathParts):
        return False
    suffix = Path(path).suffix.lower()
    return suffix == kRenderGraphExtension or suffix in kCppExtensions


def PackagesInSource(path: str, text: str) -> set[str]:
    """Built-in package names referenced by non-comment code in path."""
    if Path(path).suffix.lower() == kRenderGraphExtension:
        return set(kPackageLiteral.findall(text))
    packages: set[str] = set()
    for _, _, code in gate_common.comment_lines(text.splitlines()):
        packages.update(kPackageLiteral.findall(code))
    return packages


def PackagesBySourceFile(repoRoot: Path = cook.kRepoRoot) -> dict[str, set[str]]:
    """Source path -> the built-in packages it names, from tracked files under repoRoot."""
    result = subprocess.run(
        ["git", "-C", str(repoRoot), "grep", "-lzE", kPackageLiteral.pattern, "--", *kSearchRoots],
        capture_output=True, text=True, encoding="utf-8")
    if result.returncode == 1:
        return {}
    if result.returncode != 0:
        raise subprocess.CalledProcessError(result.returncode, result.args, result.stdout, result.stderr)
    packages: dict[str, set[str]] = {}
    for path in result.stdout.split("\0"):
        if not path or not IsLoadSitePath(path):
            continue
        text = (repoRoot / path).read_text(encoding="utf-8", errors="replace")
        found = PackagesInSource(path, text)
        if found:
            packages[path] = found
    return packages


def CoverageFailures(
    repoRoot: Path = cook.kRepoRoot,
    targets: dict[str, set[str]] = kTargets,
    notCooked: dict[str, str] = kNotCookedForWeb,
) -> list[str]:
    """Failure lines for every uncovered package, stale skip entry or unmapped render graph."""
    skipped = set(notCooked)
    failures = [f"{target}: {name}: kNotCookedForWeb names a package this target cooks"
                for target, cooked in targets.items() for name in sorted(cooked & skipped)]
    named: set[str] = set()
    for path, packages in sorted(PackagesBySourceFile(repoRoot).items()):
        named |= packages
        pathTargets = TargetsOf(path, targets)
        if not pathTargets:
            failures.append(f"{path}: no target ships this render graph: add its folder to kGraphTargets")
        for target in pathTargets:
            cooked = targets[target]
            if not packages & cooked:
                continue
            for name in sorted(packages - cooked - skipped):
                failures.append(f"{target}: {path} loads '{name}' beside packages this target cooks: add it to "
                                f"its list in Tools/Web/builtin_shader_cook.py, or to kNotCookedForWeb with the "
                                f"reason the pass runs without it")
    failures += [f"{name}: kNotCookedForWeb names a package no source loads" for name in sorted(skipped - named)]
    return failures


# The lists a target cooks on top of kPackages, by their name in builtin_shader_cook.py.
kAddedPackageLists = {"kEditorPackages": cook.kEditorPackages, "kLibraryPackages": cook.kLibraryPackages}


def RepeatedPackageFailures(
    base: dict[str, object] = cook.kPackages,
    added: dict[str, dict[str, object]] = kAddedPackageLists,
) -> list[str]:
    """Failure lines for every package that an added list names again on top of the base list."""
    return [f"{name}: kPackages lists it, so {label} must not list it again"
            for label, packages in added.items() for name in sorted(set(packages) & set(base))]


class RepositoryCoverageTests(unittest.TestCase):
    def test_every_web_pass_package_is_covered(self):
        failures = CoverageFailures()
        self.assertEqual(failures, [], "\n" + "\n".join(f"FAIL {failure}" for failure in failures))

    def test_no_added_list_names_a_base_package_again(self):
        # Each target's set is kPackages plus one added list, so a repeat only hides behind the union.
        failures = RepeatedPackageFailures()
        self.assertEqual(failures, [], "\n" + "\n".join(f"FAIL {failure}" for failure in failures))


class LoadSiteFilterTests(unittest.TestCase):
    def setUp(self):
        self.tempDirectory = tempfile.TemporaryDirectory()
        self.addCleanup(self.tempDirectory.cleanup)
        self.repo = Path(self.tempDirectory.name)
        subprocess.run(["git", "init", "-q", str(self.repo)], check=True, capture_output=True)

    def AddFile(self, relativePath: str, content: str) -> None:
        filePath = self.repo / relativePath
        filePath.parent.mkdir(parents=True, exist_ok=True)
        filePath.write_text(content, encoding="utf-8")
        subprocess.run(["git", "-C", str(self.repo), "add", relativePath], check=True, capture_output=True)

    def Check(self, cooked: set[str], notCooked: dict[str, str] | None = None) -> list[str]:
        return CoverageFailures(self.repo, {"player-export": cooked}, notCooked or {})

    def test_build_scripts_and_non_code_files_are_ignored(self):
        snippet = '# loads "Shaders/tonemap.shaderpkg" and "Shaders/fake_only.shaderpkg"\n'
        for path in ("Engine/CMakeLists.txt", "Engine/cmake/Shaders.cmake", "Engine/README.md",
                     "Engine/Modules/Rendering/Shaders/note.comp", "Engine/Assets/settings.json"):
            self.AddFile(path, snippet)
        self.assertEqual(PackagesBySourceFile(self.repo), {})
        self.assertEqual(self.Check({"tonemap"}), [])

    def test_cpp_single_line_comments_are_ignored(self):
        self.AddFile("Engine/Source/Pass.cpp",
                     'Load("Shaders/tonemap.shaderpkg");\n'
                     '// "Shaders/fake_line.shaderpkg"\n'
                     'Load("Shaders/tonemap.shaderpkg"); // "Shaders/fake_trailing.shaderpkg"\n'
                     'const char* backslash = "\\\\"; // "Shaders/fake_after_escape.shaderpkg"\n')
        self.assertEqual(PackagesBySourceFile(self.repo), {"Engine/Source/Pass.cpp": {"tonemap"}})
        self.assertEqual(self.Check({"tonemap"}), [])

    def test_cpp_block_comments_are_ignored(self):
        self.AddFile("Engine/Source/BlockPass.cpp",
                     'Load(/* "Shaders/fake_before.shaderpkg" */ "Shaders/tonemap.shaderpkg"'
                     ' /* "Shaders/fake_after.shaderpkg" */);\n'
                     '/* "Shaders/fake_inline.shaderpkg" */\n'
                     '/*\n'
                     ' * Load("Shaders/fake_multiline.shaderpkg");\n'
                     ' */\n')
        self.AddFile("Engine/Include/BlockPass.h",
                     '/// Docs naming "Shaders/tonemap.shaderpkg" and "Shaders/fake_header.shaderpkg".\n')
        self.assertEqual(PackagesBySourceFile(self.repo), {"Engine/Source/BlockPass.cpp": {"tonemap"}})
        self.assertEqual(self.Check({"tonemap"}), [])

    def test_comments_and_build_scripts_cannot_keep_not_cooked_entries_alive(self):
        self.AddFile("Engine/Source/Stale.cpp",
                     '// "Shaders/stale_line.shaderpkg"\n'
                     '/*\n'
                     ' * "Shaders/stale_block.shaderpkg"\n'
                     ' */\n')
        self.AddFile("Engine/CMakeLists.txt", '# "Shaders/stale_cmake.shaderpkg"\n')
        failures = self.Check(
            {"tonemap"},
            {"stale_line": "reason", "stale_block": "reason", "stale_cmake": "reason"},
        )
        self.assertEqual(failures, [
            "stale_block: kNotCookedForWeb names a package no source loads",
            "stale_cmake: kNotCookedForWeb names a package no source loads",
            "stale_line: kNotCookedForWeb names a package no source loads",
        ])

    def test_cpp_literals_beside_comment_markers_and_comments_are_detected(self):
        self.AddFile("Engine/Source/TrickyPass.cpp",
                     'const char* url = "https://example.com"; Load("Shaders/after_url.shaderpkg");\n'
                     'const char* marker = "/* not a comment"; Load("Shaders/after_marker.shaderpkg");\n'
                     'const char* escaped = "\\"//" ; Load("Shaders/after_quote.shaderpkg");\n'
                     'const char* rawText = R"(/* // not comments)"; Load("Shaders/after_raw.shaderpkg");\n'
                     'const char quote = \'"\'; int limit = 1\'000; /* note */ Load("Shaders/after_inline_block.shaderpkg");\n'
                     '// /* does not start a block comment\n'
                     'Load("Shaders/after_line_comment.shaderpkg");\n')
        self.AddFile("Engine/Include/HeaderPass.h",
                     'constexpr const char* kHeaderPkg = "Shaders/header_real.shaderpkg";\n')
        self.AddFile("Engine/Include/InlinePass.inl",
                     'constexpr const char* kInlinePkg = "Shaders/inline_real.shaderpkg";\n')
        self.AddFile("Engine/Tests/PassTests.cpp",
                     'Load("Shaders/test_only.shaderpkg");\n')
        self.assertEqual(PackagesBySourceFile(self.repo), {
            "Engine/Include/HeaderPass.h": {"header_real"},
            "Engine/Include/InlinePass.inl": {"inline_real"},
            "Engine/Source/TrickyPass.cpp": {
                "after_url",
                "after_marker",
                "after_quote",
                "after_raw",
                "after_inline_block",
                "after_line_comment",
            },
        })
        failures = self.Check({"after_url"})
        self.assertEqual(len(failures), 5, failures)
        self.assertTrue(any("'after_inline_block'" in failure for failure in failures), failures)

    def test_render_graph_packages_are_detected_and_checked(self):
        self.AddFile("Tools/Web/smoke-project/Assets/RenderPipelines/Web.rendergraph",
                     '{\n'
                     '  "passes": [\n'
                     '    {\n'
                     '      "shaderPkg": "Shaders/tonemap.shaderpkg",\n'
                     '      "shaderPkgFallbacks": ["Shaders/graph_uncovered.shaderpkg"]\n'
                     '    }\n'
                     '  ]\n'
                     '}\n')
        self.assertEqual(PackagesBySourceFile(self.repo), {
            "Tools/Web/smoke-project/Assets/RenderPipelines/Web.rendergraph": {"tonemap", "graph_uncovered"},
        })
        failures = self.Check({"tonemap"})
        self.assertEqual(len(failures), 1, failures)
        self.assertIn("loads 'graph_uncovered' beside packages this target cooks", failures[0])


if __name__ == "__main__":
    unittest.main()
