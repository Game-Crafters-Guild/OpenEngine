#!/usr/bin/env python3
"""The package gate fails a case whose console holds a render error line, and names the line; its
GI step's rule passes the recorded lumas of a right floor and fails those of a floor that returns
almost no light or more than about twice its right light; its GI preview holds an animated model's
clip at speed 0 (time 0) and confirms both arms hold the same clip time."""

from __future__ import annotations

import base64
import io
import json
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
import urllib.error
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import make_viewer_floor
import web_package_gate as gate

kShaderNotFound = ("\x1b[31m[01:16:55.529] [ERROR] [T:306511] LoadShaderFile('Shaders/example.shaderpkg'): "
                   "shader not found. Ensure the file exists and a resolver or file loader is configured.\x1b[0m")
kQuotedLine = ("[01:16:55.529] [ERROR] [T:306511] LoadShaderFile('Shaders/example.shaderpkg'): "
               "shader not found. Ensure the file exists and a resolver or file loader is configured.")


class ScriptedPage:
    """A page connection whose console prints `lines` when the gate pumps it or acts on it."""

    def __init__(self, lines: list[str]):
        self.lines = lines
        self.events: list[dict] = []

    def Print(self) -> None:
        self.events += [{"method": "Log.entryAdded", "params": {"entry": {"text": line}}} for line in self.lines]

    def Pump(self, seconds: float) -> None:
        if not self.events:
            self.Print()

    def Send(self, method: str, **params) -> dict:
        if method == "Runtime.evaluate":
            return {"result": {"result": {"value": {"created": True, "loaded": True}}}}
        if method == "Page.captureScreenshot":
            return {"result": {"data": base64.b64encode(b"png").decode()}}
        return {}


class RenderErrorTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.out = Path(scratch.name)
        for name, value in (("CentrePixel", (40, 40, 40)), ("FrameDetail", 100), ("ShowsModel", True)):
            patcher = patch.object(gate.browser_gate, name, return_value=value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def CaseFailures(self, lines: list[str]) -> list[str]:
        case = gate.Case("render-errors", "rule", False, "page", False, "page", True, True)
        return gate.RunCase(ScriptedPage(lines), case, "http://page", 0, self.out)["failures"]

    def StepFailures(self, lines: list[str]) -> list[str]:
        page = ScriptedPage(lines)
        with (patch.object(gate, "WaitFor", return_value="shown"),
              patch.object(gate, "Evaluate", return_value=None)):
            return gate.ViewerStep(page, "viewer-render-errors", "rule", page.Print, "check", "shown", 0,
                                   self.out)["failures"]

    def test_a_case_without_render_errors_passes(self):
        self.assertEqual(self.CaseFailures(["OpenEngine: using the single-threaded build"]), [])
        self.assertEqual(self.StepFailures(["OpenEngine: using the single-threaded build"]), [])

    def test_a_case_whose_console_says_shader_not_found_fails_naming_the_line(self):
        expected = [f"2 render error lines on the console, the first: {kQuotedLine}"]
        self.assertEqual(self.CaseFailures([kShaderNotFound, kShaderNotFound]), expected)
        self.assertEqual(self.StepFailures([kShaderNotFound, kShaderNotFound]), expected)


def Lumas(**states: tuple[float, float]) -> dict[str, float]:
    """One region's lumas: each state's two captures."""
    return {f"{state.replace('_', '-')}-{shot + 1}": value for state, pair in states.items()
            for shot, value in enumerate(pair)}


# The lower flank of the Duck in the viewer's GI preview, recorded by the gate on a cooked package at
# the held pose. The shipped floor (albedo 0.2) is right; the two others are the same floor.glb with
# its base color factor set to 0 (a floor that returns no light) and to 1 (a floor whose albedo is
# ignored, read as white). Each run has its own page whose floor was never created.
kRightFloor = Lumas(never_on=(71.75, 71.76), never_nosky=(5.75, 5.74), on=(65.40, 65.40), floor_off=(71.85, 71.85),
                    nosky=(34.78, 34.78))
kBlackFloor = Lumas(never_on=(71.77, 71.77), never_nosky=(5.75, 5.74), on=(53.46, 53.46), floor_off=(71.85, 71.85),
                    nosky=(5.78, 5.77))
kWhiteFloor = Lumas(never_on=(71.77, 71.77), never_nosky=(5.75, 5.74), on=(92.47, 92.47), floor_off=(72.08, 72.07),
                    nosky=(75.71, 75.71))


class GiRuleTests(unittest.TestCase):
    def test_the_shipped_floor_passes(self):
        failures, summary = gate.GiLumaFailures({"lowerFlank": kRightFloor})
        self.assertEqual(failures, [])
        self.assertEqual(summary, ["lowerFlank: floor minus never created -6.36 with the sky, +29.04 without it; "
                                   "floor off +0.09; noise 0.01"])

    def test_a_floor_that_returns_no_light_fails_the_sky_off_arm(self):
        failures, _ = gate.GiLumaFailures({"lowerFlank": kBlackFloor})
        self.assertEqual(len(failures), 1)
        self.assertIn("with the probes' sky term off the floor moved the lower flank by +0.03", failures[0])

    def test_a_floor_that_returns_too_much_light_fails_the_sky_on_arm(self):
        failures, _ = gate.GiLumaFailures({"lowerFlank": kWhiteFloor})
        self.assertEqual(len(failures), 1)
        self.assertIn("with the sky on the floor lifted the lower flank by +20.70", failures[0])

    def test_a_switched_off_floor_that_still_lights_a_region_fails(self):
        lumas = {**kRightFloor, "floor-off-1": 66.0, "floor-off-2": 66.0}
        failures, _ = gate.GiLumaFailures({"contactBand": lumas})
        self.assertEqual(failures, ["with the floor switched off the contactBand is -5.76 luma levels from the page "
                                    "whose floor was never created (noise floor 0.01)"])

    def test_a_switched_off_floor_that_still_lifts_a_region_fails(self):
        lumas = {**kRightFloor, "floor-off-1": 77.52, "floor-off-2": 77.52}
        failures, _ = gate.GiLumaFailures({"contactBand": lumas})
        self.assertEqual(failures, ["with the floor switched off the contactBand is +5.76 luma levels from the page "
                                    "whose floor was never created (noise floor 0.01)"])

    def test_a_missing_capture_fails_naming_the_region(self):
        lumas = {label: value for label, value in kRightFloor.items() if label != "nosky-2"}
        failures, summary = gate.GiLumaFailures({"crease": lumas})
        self.assertEqual(len(failures), 1)
        self.assertIn("the crease's luma could not be read", failures[0])
        self.assertEqual(summary, [])

    def test_the_generated_floor_has_the_albedo_the_sky_on_bound_holds_for(self):
        glb = make_viewer_floor.Glb()
        with patch.object(gate.urllib.request, "urlopen", return_value=io.BytesIO(glb)) as urlopen:
            albedo = gate.FloorAlbedo("http://page/examples/model-viewer/index.html")
        self.assertEqual(urlopen.call_args.args[0], "http://page/examples/model-viewer/floor.glb")
        self.assertEqual(albedo, [gate.kGiFloorAlbedo] * 3)

    def test_an_unreadable_floor_gives_no_albedo(self):
        refused = urllib.error.URLError("refused")
        with patch.object(gate.urllib.request, "urlopen", side_effect=refused):
            self.assertIsNone(gate.FloorAlbedo("http://page/examples/model-viewer/index.html"))
        with patch.object(gate.urllib.request, "urlopen", return_value=io.BytesIO(b"glTF")):
            self.assertIsNone(gate.FloorAlbedo("http://page/examples/model-viewer/index.html"))


class FakeGiPage:
    """A scripted viewer page driving OpenGiPreview and GiStep: tracks navigation, animation speed
    across model loading (preserving speed 0 unless resetSpeedOnLoad is set), clip playback
    (advancing clipTime on Pump when speed is non-zero or pausing is refused), GI toggles, and
    every screenshot capture."""

    def __init__(self, *, clip: str | None = "Survey", clipsByOpen: dict[int, str | None] | None = None,
                 initialClipTimes: dict[int, float] | None = None,
                 refusePauseOpens: set[int] | None = None,
                 panelRefusesSpeedZero: bool = False, resetSpeedOnLoad: bool = False,
                 unreadableClipTime: bool = False, missingControls: bool = False,
                 driftOnCaptureLabel: str | None = None):
        self.clip = clip
        self.clipsByOpen = dict(clipsByOpen) if clipsByOpen is not None else {}
        self.initialClipTimes = dict(initialClipTimes) if initialClipTimes is not None else {}
        self.activeClip: str | None = clip
        self.refusePauseOpens = set(refusePauseOpens or ())
        self.panelRefusesSpeedZero = panelRefusesSpeedZero
        self.resetSpeedOnLoad = resetSpeedOnLoad
        self.unreadableClipTime = unreadableClipTime
        self.missingControls = missingControls
        self.driftOnCaptureLabel = driftOnCaptureLabel
        self.events: list[dict] = []
        self.nextFloorNeverCreated = False
        self.floorNeverCreated = False
        self.openCount = 0
        self.localLoaded = False
        self.hasClip = False
        self.speed = 1.0
        self.rate = "1.00×"
        self.clipTime: float | None = None
        self.giFrames = 0
        self.floorOn = True
        self.giOn = False
        self.sky = 1
        self.shotCounts: dict[str, int] = {}
        self.speedZeroCalls: list[int] = []
        self.captures: list[dict] = []
        self.eventsOrder: list[tuple[int, str]] = []

    def StateLabel(self) -> str:
        if self.floorNeverCreated:
            return "never-on" if self.sky else "never-nosky"
        if not self.floorOn:
            return "floor-off"
        return "on" if self.sky else "nosky"

    def Pump(self, seconds: float) -> None:
        self.giFrames += max(1, int(seconds * 600))
        if self.localLoaded:
            self.eventsOrder.append((self.openCount, f"pump:{seconds:g}"))
        if (self.localLoaded and self.hasClip and self.clipTime is not None
                and (self.speed != 0 or self.openCount in self.refusePauseOpens)):
            rate = self.speed if self.speed != 0 else 1.0
            self.clipTime = round(self.clipTime + seconds * rate, 4)

    def Pose(self, *, withAnimation: bool) -> dict:
        base = {"target": [0.0, 0.0, 0.0], "distance": 3.0, "cameraPosition": [0.0, 1.0, 3.0],
                "cameraRotation": [0.0, 0.0, 0.0], "modelRotation": [0.0, 0.0, 0.0],
                "timeOfDay": "12:00", "exposureCompensation": 0, "viewport": [1280, 720],
                "devicePixelRatio": 1}
        if not withAnimation:
            return {**base, "modelQuaternion": [0.0, 0.0, 0.0, 1.0]}
        title = f"Model viewer · {self.activeClip}" if self.hasClip else "Model viewer"
        clipTime = None if (self.hasClip and self.unreadableClipTime) else self.clipTime
        timeError = ("entity.animation.time failed: entity 5:1 plays no clip yet"
                     if (self.hasClip and self.unreadableClipTime) else None)
        return {"clip": self.activeClip or "", "speed": self.speed, "clipTime": clipTime,
                "timeError": timeError, "title": title, **base}

    def EvaluateExpression(self, expression: str):
        if expression == f"{gate.kOldDocument} = true":
            return None
        if expression == f"{gate.kOldDocument} === true":
            return False
        if expression == "typeof globalThis.viewer":
            return "object"
        if expression == gate.kHoldPose:
            return None
        if expression == gate.kStatus:
            return f"Showing {gate.kLocalModelName}" if self.localLoaded else f"Showing {gate.kDefaultModel}"
        if expression == gate.kPinExposure:
            return "ok"
        if expression == gate.kCountFrames:
            self.giFrames = 0
            return "ok"
        if expression == "globalThis.__giFrames":
            return self.giFrames
        if expression == gate.GiRegions():
            return {"lowerFlank": [10, 20, 30, 40]}
        if expression == gate.kReadPose:
            return self.Pose(withAnimation=False)
        if expression == gate.kAnimationPose:
            return self.Pose(withAnimation=True)
        if expression == gate.kSetClipSpeedZero:
            if self.missingControls:
                return {"error": "missing Animation panel controls"}
            self.speedZeroCalls.append(self.openCount)
            self.eventsOrder.append((self.openCount, "set-speed-zero"))
            if not self.panelRefusesSpeedZero:
                self.speed = 0.0
                self.rate = "0.00×"
            return {"speed": self.speed, "rate": self.rate}
        if expression == gate.kReadClipHold:
            if self.missingControls:
                return {"error": "missing Animation panel controls"}
            if not self.hasClip:
                return {"hasClip": False}
            self.eventsOrder.append((self.openCount, "check-hold"))
            return {"hasClip": True, "clip": self.activeClip, "speed": self.speed, "rate": self.rate}
        if "[name=gi]" in expression:
            self.giOn = "true" in expression
            return None
        if "[name=floor]" in expression:
            self.floorOn = "true" in expression
            return None
        if "skyIntensity: 0" in expression:
            self.sky = 0
            return "ok"
        if "const counts = { 1: 0" in expression:
            return {"1": 0, "4": 0, "8": 0, "16": 0}
        match = re.search(r"atob\('([^']+)'\)", expression)
        if match:
            shotLabel = base64.b64decode(match.group(1)).decode()
            return kRightFloor[shotLabel]
        raise AssertionError(f"unexpected expression evaluated on FakeGiPage: {expression[:160]}")

    def Send(self, method: str, **params) -> dict:
        if method == "Page.addScriptToEvaluateOnNewDocument":
            self.nextFloorNeverCreated = True
            return {"result": {"identifier": "1"}}
        if method == "Page.removeScriptToEvaluateOnNewDocument":
            self.nextFloorNeverCreated = False
            return {}
        if method == "Page.navigate":
            self.openCount += 1
            self.floorNeverCreated = self.nextFloorNeverCreated
            self.localLoaded = False
            self.hasClip = False
            self.speed = 1.0
            self.rate = "1.00×"
            self.clipTime = None
            self.giFrames = 0
            self.floorOn = not self.floorNeverCreated
            self.giOn = False
            self.sky = 1
            self.events.append({"method": "Log.entryAdded",
                                "params": {"entry": {"text": "OpenEngine: using the threaded build"}}})
            return {}
        if method == "DOM.getDocument":
            return {"result": {"root": {"nodeId": 1}}}
        if method == "DOM.querySelector":
            return {"result": {"nodeId": 2}}
        if method == "DOM.setFileInputFiles":
            self.localLoaded = True
            self.eventsOrder.append((self.openCount, "load-local"))
            self.activeClip = self.clipsByOpen.get(self.openCount, self.clip)
            self.hasClip = self.activeClip is not None
            if self.resetSpeedOnLoad:
                self.speed = 1.0
                self.rate = "1.00×"
            self.clipTime = self.initialClipTimes.get(self.openCount, 0.0) if self.hasClip else None
            return {}
        if method == "Page.captureScreenshot":
            state = self.StateLabel()
            index = self.shotCounts.get(state, 0) + 1
            self.shotCounts[state] = index
            shotLabel = f"{state}-{index}"
            if self.driftOnCaptureLabel == state and index == 1 and self.clipTime is not None:
                self.clipTime = round(self.clipTime + 2.5, 4)
            self.captures.append({"open": self.openCount, "label": shotLabel,
                                  "speed": self.speed, "clipTime": self.clipTime})
            self.eventsOrder.append((self.openCount, f"capture:{shotLabel}"))
            return {"result": {"data": base64.b64encode(shotLabel.encode()).decode()}}
        if method == "Runtime.evaluate":
            return {"result": {"result": {"value": self.EvaluateExpression(params["expression"])}}}
        return {}


class GiPauseClipTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.out = Path(scratch.name)
        self.model = self.out / gate.kLocalModelName
        self.model.write_bytes(b"glb")
        self.url = "http://page/package/examples/model-viewer/index.html"

    def RunGiStep(self, page: FakeGiPage) -> dict:
        with patch.object(gate, "FloorAlbedo", return_value=[gate.kGiFloorAlbedo] * 3):
            return gate.GiStep(page, self.url, self.model, 5.0, self.out)

    def test_animated_model_holds_clip_at_start_before_first_gi_capture_and_records_clip_state(self):
        page = FakeGiPage(clip="Survey")
        result = self.RunGiStep(page)
        self.assertTrue(result["pass"], result["failures"])
        self.assertEqual(result["failures"], [])
        # On both GI opens: speed is set to 0 before loading the local model (no 1 s settle pump),
        # and every capture holds clipTime 0.0 across both arms.
        self.assertEqual(page.speedZeroCalls, [1, 2])
        self.assertEqual(len(page.captures), 2 * len(gate.kGiStates))
        self.assertTrue(all(capture["speed"] == 0.0 for capture in page.captures), page.captures)
        for openIndex in (1, 2):
            openEvents = [event for index, event in page.eventsOrder if index == openIndex]
            speedAt = openEvents.index("set-speed-zero")
            loadAt = openEvents.index("load-local")
            checkAt = openEvents.index("check-hold")
            firstCaptureAt = next(i for i, event in enumerate(openEvents) if event.startswith("capture:"))
            self.assertLess(speedAt, loadAt, openEvents)
            self.assertEqual(checkAt, loadAt + 1, openEvents)
            self.assertEqual(openEvents[checkAt + 1], f"pump:{gate.kClipHoldSeconds:g}", openEvents)
            self.assertLess(checkAt, firstCaptureAt, openEvents)
            openTimes = {capture["clipTime"] for capture in page.captures if capture["open"] == openIndex}
            self.assertEqual(openTimes, {0.0})
        # Clip state is recorded for both opens and in the GI pose.
        self.assertEqual(result["clip"]["control"]["state"], "paused")
        self.assertEqual(result["clip"]["control"]["clip"], "Survey")
        self.assertEqual(result["clip"]["control"]["speed"], 0.0)
        self.assertEqual(result["clip"]["control"]["clipTimes"], [0.0, 0.0])
        self.assertEqual(result["clip"]["page"]["state"], "paused")
        self.assertEqual(result["clip"]["page"]["clip"], "Survey")
        self.assertEqual(result["clip"]["page"]["speed"], 0.0)
        self.assertEqual(result["clip"]["page"]["clipTimes"], [0.0, 0.0])
        self.assertEqual(result["pose"]["clip"], "Survey")
        self.assertEqual(result["pose"]["speed"], 0.0)
        self.assertEqual(result["pose"]["clipTime"], 0.0)
        self.assertEqual(result["pose"]["clipState"], "paused")
        self.assertEqual(result["pose"]["title"], "Model viewer · Survey")

    def test_static_model_without_clip_succeeds_and_records_no_clip_state(self):
        previewPage = FakeGiPage(clip=None)
        opened = gate.OpenGiPreview(previewPage, self.url, self.model, 5.0)
        self.assertIsInstance(opened, dict)
        self.assertEqual(opened["status"], f"Showing {gate.kLocalModelName}")
        self.assertEqual(opened["failures"], [])
        self.assertEqual(opened["clip"], {"state": "no-clip", "clip": None, "clipTime": None})
        self.assertEqual(previewPage.speedZeroCalls, [1])
        self.assertFalse(any(event.startswith("pump:") for _, event in previewPage.eventsOrder))

        stepPage = FakeGiPage(clip=None)
        result = self.RunGiStep(stepPage)
        self.assertTrue(result["pass"], result["failures"])
        self.assertEqual(result["failures"], [])
        self.assertEqual(stepPage.speedZeroCalls, [1, 2])
        self.assertEqual(result["clip"]["control"], {"state": "no-clip", "clip": None, "clipTime": None})
        self.assertEqual(result["clip"]["page"], {"state": "no-clip", "clip": None, "clipTime": None})
        self.assertEqual(result["pose"]["clip"], "")
        self.assertIsNone(result["pose"]["clipTime"])
        self.assertEqual(result["pose"]["clipState"], "no-clip")

    def test_animated_model_whose_clip_refuses_to_pause_fails_clearly(self):
        previewPage = FakeGiPage(clip="Survey", refusePauseOpens={1})
        opened = gate.OpenGiPreview(previewPage, self.url, self.model, 5.0)
        self.assertIsInstance(opened, dict)
        self.assertEqual(opened["clip"]["state"], "not-paused")
        self.assertTrue(any("clip time moved while paused" in failure for failure in opened["failures"]),
                        opened["failures"])

        stepPage = FakeGiPage(clip="Survey", refusePauseOpens={1, 2})
        result = self.RunGiStep(stepPage)
        self.assertFalse(result["pass"])
        self.assertTrue(any(failure.startswith("control:") and "clip time moved while paused" in failure
                            for failure in result["failures"]), result["failures"])
        self.assertTrue(any(failure.startswith("page:") and "clip time moved while paused" in failure
                            for failure in result["failures"]), result["failures"])

    def test_second_gi_open_refusing_to_pause_fails_gi_step(self):
        page = FakeGiPage(clip="Survey", refusePauseOpens={2})
        result = self.RunGiStep(page)
        self.assertFalse(result["pass"])
        self.assertEqual(result["clip"]["control"]["state"], "paused")
        self.assertEqual(result["clip"]["page"]["state"], "not-paused")
        self.assertTrue(any(failure.startswith("page:") and "clip time moved while paused" in failure
                            for failure in result["failures"]), result["failures"])

    def test_the_animation_pose_reads_the_clip_time_that_the_engine_computes(self):
        # AnimatorRef holds the anchors of the last play or seek, not the time now: the pose reads the time
        # through entity.animation.time, which the engine computes from the playback clock at each read.
        self.assertIn("m.animation.time", gate.kAnimationPose)
        self.assertNotIn("AnimatorRef", gate.kAnimationPose)

    def test_unreadable_clip_time_or_unheld_speed_zero_fails_open_gi_preview(self):
        unreadablePage = FakeGiPage(clip="Survey", unreadableClipTime=True)
        opened = gate.OpenGiPreview(unreadablePage, self.url, self.model, 5.0)
        self.assertIsInstance(opened, dict)
        self.assertEqual(opened["clip"]["state"], "not-paused")
        self.assertTrue(any("paused clip time could not be read" in failure and "plays no clip yet" in failure
                            for failure in opened["failures"]), opened["failures"])

        refusedSpeedPage = FakeGiPage(clip="Survey", panelRefusesSpeedZero=True)
        opened = gate.OpenGiPreview(refusedSpeedPage, self.url, self.model, 5.0)
        self.assertIsInstance(opened, dict)
        self.assertEqual(opened["clip"]["state"], "not-paused")
        self.assertTrue(any("setting animation speed to 0 before load did not take effect" in failure
                            for failure in opened["failures"]), opened["failures"])
        self.assertTrue(any("did not hold speed at 0 after load" in failure
                            for failure in opened["failures"]), opened["failures"])

        resetOnLoadPage = FakeGiPage(clip="Survey", resetSpeedOnLoad=True)
        opened = gate.OpenGiPreview(resetOnLoadPage, self.url, self.model, 5.0)
        self.assertIsInstance(opened, dict)
        self.assertEqual(opened["clip"]["state"], "not-paused")
        self.assertTrue(any("did not hold speed at 0 after load" in failure
                            for failure in opened["failures"]), opened["failures"])
        self.assertTrue(any("clip time moved while paused" in failure
                            for failure in opened["failures"]), opened["failures"])

    def test_missing_animation_controls_fail_open_gi_preview_as_error(self):
        page = FakeGiPage(clip=None, missingControls=True)
        opened = gate.OpenGiPreview(page, self.url, self.model, 5.0)
        self.assertEqual(opened["clip"]["state"], "error")
        self.assertTrue(any("missing Animation panel controls" in failure for failure in opened["failures"]),
                        opened["failures"])

    def test_different_clip_times_between_control_and_page_fail_gi_step(self):
        page = FakeGiPage(clip="Survey", initialClipTimes={1: 0.25, 2: 1.25})
        result = self.RunGiStep(page)
        self.assertFalse(result["pass"])
        self.assertEqual(result["clip"]["control"]["clipTime"], 0.25)
        self.assertEqual(result["clip"]["page"]["clipTime"], 1.25)
        self.assertIn(
            "the control and the page paused the clip at different times: [0.25, 1.25]",
            result["failures"],
        )

    def test_clip_presence_mismatch_between_control_and_page_fails_gi_step(self):
        for clipsByOpen in ({1: None, 2: "Survey"}, {1: "Survey", 2: None}):
            with self.subTest(clipsByOpen=clipsByOpen):
                page = FakeGiPage(clipsByOpen=clipsByOpen)
                result = self.RunGiStep(page)
                self.assertFalse(result["pass"])
                self.assertTrue(
                    any("did not agree on whether the model has a clip" in failure for failure in result["failures"]),
                    result["failures"],
                )

    def test_different_clips_between_control_and_page_fail_gi_step(self):
        page = FakeGiPage(clipsByOpen={1: "Survey", 2: "Walk"})
        result = self.RunGiStep(page)
        self.assertFalse(result["pass"])
        self.assertIn("the control and the page paused different clips: ['Survey', 'Walk']", result["failures"])

    def test_mid_capture_clip_drift_fails_gi_step_for_control_and_page(self):
        cases = (
            ("never-nosky", "control", "not-paused", "paused", "paused"),
            ("on", "page", "paused", "not-paused", "not-paused"),
            ("nosky", "page", "paused", "not-paused", "not-paused"),
        )
        for driftLabel, arm, controlState, pageState, poseState in cases:
            with self.subTest(driftLabel=driftLabel):
                page = FakeGiPage(clip="Survey", driftOnCaptureLabel=driftLabel)
                result = self.RunGiStep(page)
                self.assertFalse(result["pass"])
                self.assertEqual(result["clip"]["control"]["state"], controlState)
                self.assertEqual(result["clip"]["page"]["state"], pageState)
                self.assertEqual(result["pose"]["clipState"], poseState)
                self.assertTrue(
                    any(failure.startswith(f"{arm}: the clip time moved during the GI captures (after {driftLabel}):")
                        for failure in result["failures"]),
                    result["failures"],
                )

    @unittest.skipUnless(shutil.which("node"), "node is not on PATH")
    def test_clip_hold_scripts_preserve_speed_zero_through_viewer_animation_section(self):
        animationJs = (Path(__file__).resolve().parents[2] / "Apps" / "WebLibrary" / "examples" /
                       "model-viewer" / "animation.js")
        harness = f"""
        const fs = require('node:fs');
        (async () => {{
            const source = fs.readFileSync({json.dumps(str(animationJs))}, 'utf8');
            const {{ animationSection }} = await import('data:text/javascript;base64,' + Buffer.from(source).toString('base64'));
            globalThis.Option = class Option {{
                constructor(text, value) {{ this.text = text; this.value = value; }}
            }};
            function makeElement(init = {{}}) {{
                const listeners = new Map();
                return Object.assign({{
                    addEventListener(type, fn) {{
                        const list = listeners.get(type) ?? [];
                        list.push(fn);
                        listeners.set(type, list);
                    }},
                    dispatchEvent(event) {{
                        for (const fn of listeners.get(event.type) ?? []) fn(event);
                    }},
                }}, init);
            }}
            function makePanelDom() {{
                const clipRow = makeElement({{ hidden: false }});
                const section = makeElement({{ disabled: true }});
                const list = makeElement({{
                    options: [],
                    value: '',
                    closest: () => clipRow,
                    replaceChildren(...items) {{
                        this.options = items;
                        this.value = items[0]?.value ?? '';
                    }},
                }});
                const slider = makeElement({{ disabled: false, value: '1' }});
                const rate = makeElement({{ value: '' }});
                const pause = makeElement({{ disabled: false, textContent: 'Pause' }});
                const none = makeElement({{ hidden: true }});
                const map = {{
                    '.panel [name=animation]': section,
                    '.panel [name=clip]': list,
                    '.panel [name=speed]': slider,
                    '.panel [name=rate]': rate,
                    '.panel [name=pause]': pause,
                    '.panel .no-animation': none,
                }};
                return {{ section, list, slider, rate, pause, none, clipRow,
                          doc: {{ querySelector: (selector) => map[selector] ?? null }} }};
            }}
            const plays = [];
            const pauses = [];
            const dom = makePanelDom();
            globalThis.document = dom.doc;
            const animation = animationSection(dom.doc, {{
                play: (clip, speed) => plays.push([clip, speed]),
                pause: () => pauses.push(true),
                setTitle: () => {{}},
            }});
            animation.show(['Survey', 'Walk', 'Run']);
            const setReply = {gate.kSetClipSpeedZero};
            animation.show(['Idle', 'Walk']);
            const animatedReply = {gate.kReadClipHold};
            const animatedPlays = [...plays];
            animation.show([]);
            const staticReply = {gate.kReadClipHold};
            const staticPlaysCount = plays.length;

            const emptyDom = makePanelDom();
            emptyDom.section.disabled = false;
            emptyDom.list.value = 'Idle';
            emptyDom.slider.value = '';
            emptyDom.rate.value = '0.00×';
            globalThis.document = emptyDom.doc;
            const emptySpeedReply = {gate.kReadClipHold};

            emptyDom.slider.disabled = true;
            const disabledSpeedReply = {gate.kReadClipHold};

            globalThis.document = {{ querySelector: () => null }};
            const missingSetReply = {gate.kSetClipSpeedZero};
            const missingReadReply = {gate.kReadClipHold};

            console.log(JSON.stringify({{
                setReply, animatedReply, animatedPlays, staticReply, staticPlaysCount,
                pauseCalls: pauses.length, emptySpeedReply, disabledSpeedReply,
                missingSetReply, missingReadReply,
            }}));
        }})().catch((error) => {{ console.error(error); process.exit(1); }});
        """
        output = subprocess.run(["node", "-e", harness], capture_output=True, text=True, check=True).stdout
        cases = json.loads(output)
        self.assertEqual(cases["setReply"], {"speed": 0, "rate": "0.00×"})
        self.assertEqual(cases["animatedReply"], {"hasClip": True, "clip": "Idle", "speed": 0, "rate": "0.00×"})
        self.assertEqual(cases["animatedPlays"], [["Survey", 1], ["Survey", 0], ["Idle", 0]])
        self.assertEqual(cases["staticReply"], {"hasClip": False})
        self.assertEqual(cases["staticPlaysCount"], 3)
        self.assertEqual(cases["pauseCalls"], 0)
        self.assertEqual(cases["emptySpeedReply"], {"hasClip": True, "clip": "Idle", "speed": None, "rate": "0.00×"})
        self.assertEqual(cases["disabledSpeedReply"], {"hasClip": False})
        self.assertEqual(cases["missingSetReply"], {"error": "missing Animation panel controls"})
        self.assertEqual(cases["missingReadReply"], {"error": "missing Animation panel controls"})


if __name__ == "__main__":
    unittest.main()
