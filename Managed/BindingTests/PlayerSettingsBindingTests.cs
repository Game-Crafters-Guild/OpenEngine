using System.Runtime.InteropServices;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The generated PlayerSettings class through the real GameEngine.Native: reading and setting quality and
    /// display records, clamping and Apply, reading rows and presets, choosing presets, overrides, and reset.
    /// </summary>
    [NonParallelizable]
    public class PlayerSettingsBindingTests
    {
        private const string kScene = "BindingTestScene";

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_ResetPlayerSettings();

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_SetPlayerSettingsWindowSize(int width, int height);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_GetPlayerSettingsAppliedState(
            out byte outAntiAliasing,
            out uint outMsaaSamples,
            out byte outFxaaQuality,
            out byte outRenderScaleMode,
            out float outRenderScale,
            out float outTargetFps,
            out float outLodErrorBudgetPx,
            out int outWindowWidth,
            out int outWindowHeight,
            out int outWindowResizeCount);

        /// <summary>A generated call starts the standalone engine the scene needs.</summary>
        [OneTimeSetUp]
        public void StartEngine()
        {
            Assert.That(RenderLayers.NameOf(RenderLayerMask.Default), Is.EqualTo("Default"));
        }

        /// <summary>Each test starts from deterministic shipped settings and a mock target.</summary>
        [SetUp]
        public void ResetSettings()
        {
            Assert.That(GE_TestScene_ResetPlayerSettings(), Is.EqualTo(0));
        }

        /// <summary>Quality and display changes stay staged until Apply, and clamping runs on Set.</summary>
        [Test]
        public void QualityAndDisplayRoundTripClampAndApply()
        {
            PlayerQualitySettings initialQuality = PlayerSettings.GetQuality();
            Assert.That(initialQuality.AntiAliasing, Is.EqualTo(AntiAliasingMode.TAA));
            Assert.That(initialQuality.MsaaSamples, Is.EqualTo(4u));
            Assert.That(initialQuality.RenderScaleMode, Is.EqualTo(DynamicResolutionMode.Off));
            Assert.That(initialQuality.LodErrorBudgetPx, Is.EqualTo(10f));
            Assert.That(initialQuality.ReflectionsLimit, Is.EqualTo(ScreenSpaceReflectionsLimit.High));
            Assert.That(initialQuality.AmbientOcclusionLimit, Is.EqualTo(AmbientOcclusionLimit.High));

            PlayerDisplaySettings initialDisplay = PlayerSettings.GetDisplay();
            Assert.That(initialDisplay.WindowWidth, Is.EqualTo(1280u));
            Assert.That(initialDisplay.WindowHeight, Is.EqualTo(720u));
            Assert.That(initialDisplay.VerticalSync, Is.True);
            Assert.That(initialDisplay.FrameRateLimit, Is.EqualTo(0u));

            PlayerQualitySettings draft = initialQuality;
            draft.AntiAliasing = AntiAliasingMode.FXAA;
            draft.MsaaSamples = 8u;
            draft.FxaaQuality = FxaaQuality.Fast;
            draft.RenderScaleMode = DynamicResolutionMode.Fixed;
            draft.RenderScale = 0.754f;
            draft.DynamicResolutionTargetFps = 90f;
            draft.DrawWorldAtFullDensity = true;
            draft.LodErrorBudgetPx = 25f;
            draft.ReflectionsLimit = ScreenSpaceReflectionsLimit.Low;
            draft.AmbientOcclusionLimit = AmbientOcclusionLimit.Medium;
            PlayerSettings.SetQuality(draft);

            PlayerQualitySettings stored = PlayerSettings.GetQuality();
            Assert.That(stored.AntiAliasing, Is.EqualTo(AntiAliasingMode.FXAA));
            Assert.That(stored.MsaaSamples, Is.EqualTo(4u), "capped to the 4x device limit");
            Assert.That(stored.FxaaQuality, Is.EqualTo(FxaaQuality.Fast));
            Assert.That(stored.RenderScaleMode, Is.EqualTo(DynamicResolutionMode.Fixed));
            Assert.That(stored.RenderScale, Is.EqualTo(0.75f).Within(1.0e-5f), "snapped to 1 percent step");
            Assert.That(stored.DynamicResolutionTargetFps, Is.EqualTo(90f));
            Assert.That(stored.DrawWorldAtFullDensity, Is.True);
            Assert.That(stored.LodErrorBudgetPx, Is.EqualTo(25f));
            Assert.That(stored.ReflectionsLimit, Is.EqualTo(ScreenSpaceReflectionsLimit.Low));
            Assert.That(stored.AmbientOcclusionLimit, Is.EqualTo(AmbientOcclusionLimit.Medium));

            Assert.That(GE_TestScene_GetPlayerSettingsAppliedState(
                out byte appliedAaBefore, out _, out _, out _, out _, out _, out _, out _, out _, out int resizesBefore),
                Is.EqualTo(0));
            Assert.That((AntiAliasingMode)appliedAaBefore, Is.EqualTo(AntiAliasingMode.TAA),
                "SetQuality does not reach the renderer before Apply");
            Assert.That(resizesBefore, Is.EqualTo(0));

            PlayerDisplaySettings displayDraft = new PlayerDisplaySettings
            {
                WindowWidth = 1600u,
                WindowHeight = 900u,
                VerticalSync = false,
                FrameRateLimit = 120u,
            };
            PlayerSettings.SetDisplay(displayDraft);
            PlayerSettings.Apply();
            Assert.That(PlayerSettings.GetDisplay().VerticalSync, Is.False);
            Assert.That(PlayerSettings.GetDisplay().FrameRateLimit, Is.EqualTo(120u));

            Assert.That(GE_TestScene_GetPlayerSettingsAppliedState(
                out byte appliedAa,
                out uint appliedMsaa,
                out byte appliedFxaa,
                out byte appliedScaleMode,
                out float appliedRenderScale,
                out float appliedTargetFps,
                out float appliedLodBudget,
                out int appliedWidth,
                out int appliedHeight,
                out int resizesAfter), Is.EqualTo(0));

            Assert.That((AntiAliasingMode)appliedAa, Is.EqualTo(AntiAliasingMode.FXAA));
            Assert.That(appliedMsaa, Is.EqualTo(4u));
            Assert.That((FxaaQuality)appliedFxaa, Is.EqualTo(FxaaQuality.Fast));
            Assert.That((DynamicResolutionMode)appliedScaleMode, Is.EqualTo(DynamicResolutionMode.Fixed));
            Assert.That(appliedRenderScale, Is.EqualTo(0.75f).Within(1.0e-5f));
            Assert.That(appliedTargetFps, Is.EqualTo(90f).Within(0.05f));
            Assert.That(appliedLodBudget, Is.EqualTo(25f));
            Assert.That(appliedWidth, Is.EqualTo(1600));
            Assert.That(appliedHeight, Is.EqualTo(900));
            Assert.That(resizesAfter, Is.EqualTo(1));
        }

        /// <summary>A dragged window updates GetDisplay, and Apply without SetDisplay keeps it.</summary>
        [Test]
        public void DraggedWindowStaysAcrossQualityApplyUntilReset()
        {
            Assert.That(GE_TestScene_SetPlayerSettingsWindowSize(1000, 700), Is.EqualTo(0));
            PlayerDisplaySettings dragged = PlayerSettings.GetDisplay();
            Assert.That(dragged.WindowWidth, Is.EqualTo(1000u));
            Assert.That(dragged.WindowHeight, Is.EqualTo(700u));

            PlayerQualitySettings quality = PlayerSettings.GetQuality();
            quality.AntiAliasing = AntiAliasingMode.SMAA;
            PlayerSettings.SetQuality(quality);
            PlayerSettings.Apply();

            Assert.That(GE_TestScene_GetPlayerSettingsAppliedState(
                out _, out _, out _, out _, out _, out _, out _,
                out int widthAfterQualityApply, out int heightAfterQualityApply, out int resizesAfterQualityApply),
                Is.EqualTo(0));
            Assert.That(widthAfterQualityApply, Is.EqualTo(1000));
            Assert.That(heightAfterQualityApply, Is.EqualTo(700));
            Assert.That(resizesAfterQualityApply, Is.EqualTo(0));

            PlayerSettings.ResetToDefaults();
            PlayerSettings.Apply();
            Assert.That(PlayerSettings.GetDisplay().WindowWidth, Is.EqualTo(1280u));
            Assert.That(PlayerSettings.GetDisplay().WindowHeight, Is.EqualTo(720u));
        }

        /// <summary>Presets can be listed, chosen, overridden, and reset back to the default preset.</summary>
        [Test]
        public void PresetsCanBeReadChosenOverriddenAndReset()
        {
            Assert.That(PlayerSettings.GetPresetCount(), Is.EqualTo(3));
            Assert.That(PlayerSettings.GetDefaultPresetIndex(), Is.EqualTo(2));
            Assert.That(PlayerSettings.GetChosenPresetIndex(), Is.EqualTo(2));
            Assert.That(PlayerSettings.GetPresetName(0), Is.EqualTo("Low"));
            Assert.That(PlayerSettings.GetPresetName(1), Is.EqualTo("Medium"));
            Assert.That(PlayerSettings.GetPresetName(2), Is.EqualTo("High"));
            Assert.That(PlayerSettings.GetPresetName(-1), Is.EqualTo(string.Empty));
            Assert.That(PlayerSettings.GetPresetName(99), Is.EqualTo(string.Empty));

            Assert.That(PlayerSettings.TryGetPresetQuality(1, out PlayerQualitySettings mediumPreset), Is.True);
            Assert.That(mediumPreset.RenderScaleMode, Is.EqualTo(DynamicResolutionMode.Fixed));
            Assert.That(mediumPreset.RenderScale, Is.EqualTo(0.85f).Within(1.0e-5f));
            Assert.That(PlayerSettings.TryGetPresetQuality(-1, out _), Is.False);
            Assert.That(PlayerSettings.TryGetPresetQuality(3, out _), Is.False);

            Assert.That(PlayerSettings.ChoosePreset(1), Is.True);
            Assert.That(PlayerSettings.GetChosenPresetIndex(), Is.EqualTo(1));
            Assert.That(PlayerSettings.GetQuality().RenderScale, Is.EqualTo(0.85f).Within(1.0e-5f));
            Assert.That(PlayerSettings.ChoosePreset(99), Is.False);
            Assert.That(PlayerSettings.GetChosenPresetIndex(), Is.EqualTo(1));

            int rowCount = PlayerSettings.GetRows(Span<PlayerSettingRowInfo>.Empty);
            int lodRowIndex = FindRowIndex(rowCount, "lodErrorBudgetPx");
            int msaaRowIndex = FindRowIndex(rowCount, "msaaSamples");
            Assert.That(PlayerSettings.IsRowOverridden(lodRowIndex), Is.False);

            PlayerQualitySettings edited = PlayerSettings.GetQuality();
            edited.MsaaSamples = 1u;
            PlayerSettings.SetQuality(edited);
            Assert.That(PlayerSettings.IsRowOverridden(msaaRowIndex), Is.False,
                "MSAA samples are not in effect under TAA");

            edited.LodErrorBudgetPx = 40f;
            PlayerSettings.SetQuality(edited);
            Assert.That(PlayerSettings.IsRowOverridden(lodRowIndex), Is.True);

            PlayerSettings.ResetToDefaults();
            Assert.That(PlayerSettings.GetChosenPresetIndex(), Is.EqualTo(2));
            Assert.That(PlayerSettings.IsRowOverridden(lodRowIndex), Is.False);
            Assert.That(PlayerSettings.GetQuality().AntiAliasing, Is.EqualTo(AntiAliasingMode.TAA));
        }

        /// <summary>Rows expose keys, labels, choices, ranges, in-effect checks, and draft read/write.</summary>
        [Test]
        public void RowsExposeMetadataChoicesAndDraftReadWrite()
        {
            int rowCount = PlayerSettings.GetRows(Span<PlayerSettingRowInfo>.Empty);
            Assert.That(rowCount, Is.EqualTo(14));

            Span<PlayerSettingRowInfo> shortSpan = stackalloc PlayerSettingRowInfo[2];
            Assert.That(PlayerSettings.GetRows(shortSpan), Is.EqualTo(rowCount),
                "a short span still reports the full row count");
            Assert.That(shortSpan[0].Index, Is.EqualTo(0));
            Assert.That(shortSpan[1].Index, Is.EqualTo(1));

            var rows = new PlayerSettingRowInfo[rowCount];
            Assert.That(PlayerSettings.GetRows(rows), Is.EqualTo(rowCount));

            int aaRowIndex = FindRowIndex(rowCount, "antiAliasing");
            int msaaRowIndex = FindRowIndex(rowCount, "msaaSamples");
            int renderScaleRowIndex = FindRowIndex(rowCount, "renderScale");
            int windowWidthRowIndex = FindRowIndex(rowCount, "windowWidth");

            Assert.That(rows[aaRowIndex].Record, Is.EqualTo(PlayerSettingRecord.Quality));
            Assert.That(rows[aaRowIndex].Kind, Is.EqualTo(PlayerSettingKind.Choice));
            Assert.That(rows[aaRowIndex].ChoiceCount, Is.EqualTo(6));
            Assert.That(PlayerSettings.GetRowLabel(aaRowIndex), Is.EqualTo("Anti-aliasing"));
            Assert.That(PlayerSettings.GetRowDescription(aaRowIndex), Is.Not.Empty);
            Assert.That(PlayerSettings.GetRowChoiceValue(aaRowIndex, 0), Is.EqualTo((int)AntiAliasingMode.Off));
            Assert.That(PlayerSettings.GetRowChoiceLabel(aaRowIndex, 0), Is.EqualTo("Off"));
            Assert.That(PlayerSettings.GetRowChoiceLabel(aaRowIndex, 5), Is.EqualTo("Temporal FXAA"));

            Assert.That(rows[renderScaleRowIndex].Kind, Is.EqualTo(PlayerSettingKind.Range));
            Assert.That(rows[renderScaleRowIndex].Unit, Is.EqualTo(PlayerSettingUnit.Percent));
            Assert.That(rows[renderScaleRowIndex].Min, Is.EqualTo(25.0));
            Assert.That(rows[renderScaleRowIndex].Max, Is.EqualTo(200.0));
            Assert.That(rows[renderScaleRowIndex].Step, Is.EqualTo(1.0));

            PlayerQualitySettings quality = PlayerSettings.GetQuality();
            PlayerDisplaySettings display = PlayerSettings.GetDisplay();
            Assert.That(PlayerSettings.IsRowInEffect(msaaRowIndex, quality), Is.False);
            quality = PlayerSettings.WriteQualityRow(aaRowIndex, quality, (double)AntiAliasingMode.MSAA);
            Assert.That(quality.AntiAliasing, Is.EqualTo(AntiAliasingMode.MSAA));
            Assert.That(PlayerSettings.IsRowInEffect(msaaRowIndex, quality), Is.True);

            quality = PlayerSettings.WriteQualityRow(renderScaleRowIndex, quality, 65.0);
            Assert.That(PlayerSettings.ReadRowValue(renderScaleRowIndex, quality, display), Is.EqualTo(65.0));

            display = PlayerSettings.WriteDisplayRow(windowWidthRowIndex, display, 1600.0);
            Assert.That(display.WindowWidth, Is.EqualTo(1600u));
            Assert.That(PlayerSettings.ReadRowValue(windowWidthRowIndex, quality, display), Is.EqualTo(1600.0));

            Assert.That(PlayerSettings.GetRowKey(-1), Is.EqualTo(string.Empty));
            Assert.That(PlayerSettings.GetRowChoiceLabel(aaRowIndex, 99), Is.EqualTo(string.Empty));
            Assert.That(PlayerSettings.IsRowOverridden(99), Is.False);
            Assert.That(PlayerSettings.IsRowInEffect(99, quality), Is.False);
        }

        private static int FindRowIndex(int rowCount, string key)
        {
            for (int rowIndex = 0; rowIndex < rowCount; rowIndex++)
            {
                if (PlayerSettings.GetRowKey(rowIndex) == key)
                    return rowIndex;
            }
            Assert.Fail($"Row '{key}' was not returned by PlayerSettings.GetRowKey");
            return -1;
        }
    }
}
