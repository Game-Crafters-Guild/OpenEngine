#!/usr/bin/env python3
"""Exit-code policy tests for Tools/Web/test_builtin_shader_wgsl.py.

On hosts supported by Tools/ShaderCook/toolchain/manifest.json, any missing
shader cook tool must fail with exit 1 instead of silently skipping with 125.
Exit 125 (CTest SKIPPED) is reserved for hosts marked unavailable or absent in
manifest.json when naga or tint is missing.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

kWebToolsDir = Path(__file__).resolve().parent
kWgslTestScript = kWebToolsDir / "test_builtin_shader_wgsl.py"
kRepoRoot = kWebToolsDir.parents[1]
kManifestPath = kRepoRoot / "Tools" / "ShaderCook" / "toolchain" / "manifest.json"

sys.path.insert(0, str(kWebToolsDir))
import builtin_shader_cook as cook  # noqa: E402
import shadercook  # noqa: E402
import test_builtin_shader_wgsl as wgsl_test  # noqa: E402


def FakeFindTool(available: set[str]):
    """Return a shadercook.FindTool replacement exposing only tools in available."""
    def _FindTool(name: str, explicit: str | None) -> Path | None:
        if explicit:
            path = Path(explicit)
            return path if path.exists() else None
        return Path("/fake/bin") / name if name in available else None

    return _FindTool


def RunMain(host: str, available: set[str]) -> tuple[int, str]:
    """Run wgsl_test.main() with host and available tools mocked against real manifest.json."""
    stdout = io.StringIO()
    fakeHostDir = Path("/fake/toolchain") / host
    with (
        mock.patch.object(shadercook, "HostToolchainDir", return_value=fakeHostDir),
        mock.patch.object(shadercook, "FindTool", side_effect=FakeFindTool(available)),
        contextlib.redirect_stdout(stdout),
    ):
        exitCode = wgsl_test.main()
    return exitCode, stdout.getvalue()


class BuiltinShaderWgslExitPolicyTests(unittest.TestCase):
    def test_supported_hosts_missing_naga_fail(self):
        for host in ("macos-arm64", "windows-x64"):
            with self.subTest(host=host, mode="via_find_tool"):
                exitCode, output = RunMain(host, {"glslc", "tint"})
                self.assertEqual(exitCode, 1, output)
                self.assertNotEqual(exitCode, wgsl_test.kCannotRun)
                self.assertIn("FAIL", output)
                self.assertIn("setup.py", output)
                self.assertNotIn("SKIP:", output)

            with self.subTest(host=host, mode="via_find_toolchain_error"):
                stdout = io.StringIO()
                fakeHostDir = Path("/fake/toolchain") / host
                error = RuntimeError("naga not found - run Tools/ShaderCook/toolchain/setup.py to fetch it")
                with (
                    mock.patch.object(shadercook, "HostToolchainDir", return_value=fakeHostDir),
                    mock.patch.object(cook, "FindToolchain", side_effect=error),
                    contextlib.redirect_stdout(stdout),
                ):
                    exitCode = wgsl_test.main()
                output = stdout.getvalue()
                self.assertEqual(exitCode, 1, output)
                self.assertIn("FAIL", output)
                self.assertIn("setup.py", output)
                self.assertNotIn("SKIP:", output)

    def test_supported_hosts_missing_tint_fail(self):
        for host in ("macos-arm64", "windows-x64"):
            with self.subTest(host=host):
                exitCode, output = RunMain(host, {"glslc", "naga"})
                self.assertEqual(exitCode, 1, output)
                self.assertNotEqual(exitCode, wgsl_test.kCannotRun)
                self.assertIn("FAIL", output)
                self.assertIn("setup.py", output)
                self.assertNotIn("SKIP:", output)

    def test_supported_hosts_missing_glslc_fail(self):
        for host in ("macos-arm64", "windows-x64"):
            for available in ({"naga", "tint"}, set()):
                with self.subTest(host=host, available=sorted(available)):
                    exitCode, output = RunMain(host, available)
                    self.assertEqual(exitCode, 1, output)
                    self.assertNotEqual(exitCode, wgsl_test.kCannotRun)
                    self.assertIn("FAIL", output)
                    self.assertIn("Vulkan SDK", output)
                    self.assertNotIn("SKIP:", output)

    def test_manifest_unavailable_hosts_missing_translator_skip(self):
        for host in ("linux-x64", "macos-x64"):
            for case, available in (
                ("missing_naga", {"glslc", "tint"}),
                ("missing_tint", {"glslc", "naga"}),
                ("missing_all", set()),
            ):
                with self.subTest(host=host, case=case):
                    exitCode, output = RunMain(host, available)
                    self.assertEqual(exitCode, wgsl_test.kCannotRun, output)
                    self.assertIn("SKIP", output)
                    self.assertNotIn("FAIL", output)

    def test_manifest_unavailable_host_translators_on_path_missing_glslc_fails(self):
        suffix = ".exe" if sys.platform == "win32" else ""
        with tempfile.TemporaryDirectory() as tempDir:
            root = Path(tempDir)
            binDir = root / "bin"
            binDir.mkdir()
            for tool in ("naga", "tint"):
                toolPath = binDir / f"{tool}{suffix}"
                toolPath.write_bytes(b"")
                if os.name != "nt":
                    toolPath.chmod(toolPath.stat().st_mode | stat.S_IXUSR)

            fakeHostDir = root / "toolchain" / "linux-x64"
            stdout = io.StringIO()
            with (
                mock.patch.object(shadercook, "HostToolchainDir", return_value=fakeHostDir),
                mock.patch.dict(os.environ, {"PATH": str(binDir), "VULKAN_SDK": ""}),
                contextlib.redirect_stdout(stdout),
            ):
                exitCode = wgsl_test.main()
            output = stdout.getvalue()
            self.assertEqual(exitCode, 1, output)
            self.assertIn("FAIL", output)
            self.assertIn("Vulkan SDK", output)
            self.assertNotIn("SKIP:", output)

    def test_unknown_host_treated_as_unavailable(self):
        unknownHost = "freebsd-arm64"
        for case, available in (
            ("missing_naga", {"glslc", "tint"}),
            ("missing_tint", {"glslc", "naga"}),
            ("missing_all", set()),
        ):
            with self.subTest(case=case):
                exitCode, output = RunMain(unknownHost, available)
                self.assertEqual(exitCode, wgsl_test.kCannotRun, output)
                self.assertIn("SKIP", output)
                self.assertNotIn("FAIL", output)

        with self.subTest(case="only_glslc_missing"):
            exitCode, output = RunMain(unknownHost, {"naga", "tint"})
            self.assertEqual(exitCode, 1, output)
            self.assertIn("FAIL", output)
            self.assertIn("Vulkan SDK", output)
            self.assertNotIn("SKIP:", output)

    def test_unavailable_host_reason_reads_manifest(self):
        self.assertIsNone(wgsl_test.UnavailableHostReason("macos-arm64"))
        self.assertIsNone(wgsl_test.UnavailableHostReason("windows-x64"))
        self.assertTrue(wgsl_test.UnavailableHostReason("linux-x64"))
        self.assertTrue(wgsl_test.UnavailableHostReason("macos-x64"))
        self.assertTrue(wgsl_test.UnavailableHostReason("freebsd-arm64"))

        with tempfile.TemporaryDirectory() as tempDir:
            customManifest = Path(tempDir) / "manifest.json"
            customManifest.write_text(
                json.dumps({
                    "hosts": {
                        "custom-supported": {"naga": {}, "tint": {}},
                        "custom-unavailable": {"unavailable": "No hosted build for custom host"},
                    }
                }),
                encoding="utf-8",
            )
            self.assertIsNone(wgsl_test.UnavailableHostReason("custom-supported", customManifest))
            self.assertIn(
                "No hosted build for custom host",
                wgsl_test.UnavailableHostReason("custom-unavailable", customManifest) or "",
            )
            self.assertTrue(wgsl_test.UnavailableHostReason("missing-host", customManifest))

    def test_resolve_toolchain_returns_complete_toolchain_even_on_unavailable_host(self):
        expected = (Path("/bin/glslc"), Path("/bin/naga"), Path("/bin/tint"))
        toolchain, exitCode, message = wgsl_test.ResolveToolchain(
            findToolchain=lambda: expected,
            unavailableReason=lambda: "No hosted build yet",
            findTool=FakeFindTool({"glslc", "naga", "tint"}),
        )
        self.assertEqual(toolchain, expected)
        self.assertEqual(exitCode, 0)
        self.assertIsNone(message)

    def test_subprocess_empty_path_follows_host_policy(self):
        hostDir = shadercook.HostToolchainDir()
        host = hostDir.name
        manifest = json.loads(kManifestPath.read_text(encoding="utf-8"))
        hostEntry = manifest.get("hosts", {}).get(host)
        isSupportedHost = isinstance(hostEntry, dict) and "unavailable" not in hostEntry

        suffix = ".exe" if sys.platform == "win32" else ""
        vendoredTranslatorsPresent = (
            (hostDir / f"naga{suffix}").exists()
            and (hostDir / f"tint{suffix}").exists()
        )

        env = os.environ.copy()
        for key in list(env):
            if key.upper() in ("PATH", "VULKAN_SDK"):
                del env[key]
        env["PATH"] = ""
        env["VULKAN_SDK"] = ""

        with tempfile.TemporaryDirectory() as emptyDir:
            result = subprocess.run(
                [sys.executable, str(kWgslTestScript)],
                capture_output=True,
                text=True,
                cwd=emptyDir,
                env=env,
                timeout=20,
            )

        if isSupportedHost or vendoredTranslatorsPresent:
            self.assertEqual(
                result.returncode,
                1,
                f"expected exit 1 on host '{host}', got {result.returncode}\n"
                f"stdout: {result.stdout}\nstderr: {result.stderr}",
            )
            self.assertIn("FAIL:", result.stdout)
            self.assertNotIn("SKIP:", result.stdout)
        else:
            self.assertEqual(
                result.returncode,
                wgsl_test.kCannotRun,
                f"expected exit {wgsl_test.kCannotRun} on unavailable host '{host}', "
                f"got {result.returncode}\nstdout: {result.stdout}\nstderr: {result.stderr}",
            )
            self.assertIn("SKIP:", result.stdout)
            self.assertNotIn("FAIL:", result.stdout)


if __name__ == "__main__":
    unittest.main()
