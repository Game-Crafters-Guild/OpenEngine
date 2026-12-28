using System.Numerics;
using System.Runtime.InteropServices;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The generated Audio class through the real GameEngine.Native: 2D and 3D playback, voice handle
    /// generation checks, live voice control (volume, pitch, pan, pause, resume, falloff), bus volumes,
    /// bus meters, master mute, invalid bus handling, and record defaults.
    /// </summary>
    [NonParallelizable]
    public class AudioBindingTests
    {
        private const string kScene = "BindingTestScene";
        private const string kToneGuidText = "4a2f7b18-9c3d-4e51-8a62-1f0e3d2c4b5a";
        private static readonly AssetGuid s_ToneGuid = AssetGuid.Parse(kToneGuidText);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_ResetAudio();

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        private static extern int GE_TestScene_RegisterAudioTestTone(string guidText, uint frameCount);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_SetAudioListener(double x, double y, double z);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_SetNativeAudioMasterMuted(int muted);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_IsNativeAudioMasterMuted(out int outMuted);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_MeasureAudioPeak(
            int settleBlocks,
            int measureBlocks,
            out float outCapturePeak,
            out float outMasterMeterPeak);

        /// <summary>A generated call starts the standalone engine with the silent audio backend.</summary>
        [OneTimeSetUp]
        public void StartEngine()
        {
            Assert.That(RenderLayers.NameOf(RenderLayerMask.Default), Is.EqualTo("Default"));
            Assert.That(GE_TestScene_ResetAudio(), Is.EqualTo(0));
            Assert.That(GE_TestScene_RegisterAudioTestTone(kToneGuidText, 4000u), Is.EqualTo(0));
        }

        /// <summary>Each test starts with no alive voices, unity bus gains, and speakers unmuted.</summary>
        [SetUp]
        public void ResetAudio()
        {
            Assert.That(GE_TestScene_ResetAudio(), Is.EqualTo(0));
        }

        /// <summary>Each test leaves no alive voices, unity bus gains, origin listener, and speakers unmuted.</summary>
        [TearDown]
        public void TearDownAudio()
        {
            Assert.That(GE_TestScene_ResetAudio(), Is.EqualTo(0));
        }

        /// <summary>Default-constructed records match native AudioTypes defaults and invalid handle semantics.</summary>
        [Test]
        public void RecordDefaultsMatchNativeDefaults()
        {
            var voice = new AudioVoiceHandle();
            Assert.That(voice.Index, Is.EqualTo(0u));
            Assert.That(voice.Version, Is.EqualTo(0u));
            Assert.That(Audio.IsAlive(voice), Is.False);
            Assert.That(Audio.IsPlaying(voice), Is.False);

            var falloff = new AudioFalloff();
            Assert.That(falloff.Model, Is.EqualTo(AudioAttenuationModel.Inverse));
            Assert.That(falloff.MinDistance, Is.EqualTo(1f));
            Assert.That(falloff.MaxDistance, Is.EqualTo(10000f));
            Assert.That(falloff.Rolloff, Is.EqualTo(1f));

            var options = new AudioPlayOptions();
            Assert.That(options.Volume, Is.EqualTo(1f));
            Assert.That(options.Pitch, Is.EqualTo(1f));
            Assert.That(options.Pan, Is.EqualTo(0f));
            Assert.That(options.Loop, Is.False);
            Assert.That(options.Spatialized, Is.False);
            Assert.That(options.Bus, Is.EqualTo(AudioBus.Master));
            Assert.That(options.Falloff.Model, Is.EqualTo(AudioAttenuationModel.Inverse));
            Assert.That(options.Falloff.MinDistance, Is.EqualTo(1f));
            Assert.That(options.Falloff.MaxDistance, Is.EqualTo(10000f));
            Assert.That(options.Falloff.Rolloff, Is.EqualTo(1f));
        }

        /// <summary>Play2D starts a looping voice, honors options and live controls, pauses/resumes, and stops.</summary>
        [Test]
        public void Play2DVoiceLifecycleAndLiveControlRoundTrip()
        {
            Assert.That(Audio.GetAliveVoiceCount(), Is.EqualTo(0u));

            AudioVoiceHandle emptyVoice = Audio.Play2D(default);
            Assert.That(emptyVoice.Version, Is.EqualTo(0u));
            Assert.That(Audio.GetAliveVoiceCount(), Is.EqualTo(0u));

            var options = new AudioPlayOptions
            {
                Volume = 0.6f,
                Pitch = 1.25f,
                Pan = -0.5f,
                Loop = true,
                Bus = AudioBus.Music,
            };
            AudioVoiceHandle voice = Audio.Play2D(s_ToneGuid, options);
            Assert.That(voice.Version, Is.Not.EqualTo(0u));
            Assert.That(Audio.IsAlive(voice), Is.True);
            Assert.That(Audio.IsPlaying(voice), Is.True);
            Assert.That(Audio.IsPaused(voice), Is.False);
            Assert.That(Audio.GetAliveVoiceCount(), Is.EqualTo(1u));
            Assert.That(Audio.GetVolume(voice), Is.EqualTo(0.6f).Within(1.0e-4f));
            Assert.That(Audio.GetPitch(voice), Is.EqualTo(1.25f).Within(1.0e-4f));
            Assert.That(Audio.GetPan(voice), Is.EqualTo(-0.5f).Within(1.0e-4f));

            Audio.SetVolume(voice, 0.35f);
            Audio.SetPitch(voice, 0.8f);
            Audio.SetPan(voice, 0.75f);
            Assert.That(Audio.GetVolume(voice), Is.EqualTo(0.35f).Within(1.0e-4f));
            Assert.That(Audio.GetPitch(voice), Is.EqualTo(0.8f).Within(1.0e-4f));
            Assert.That(Audio.GetPan(voice), Is.EqualTo(0.75f).Within(1.0e-4f));

            // Negative volume clamps to 0, non-positive pitch is ignored, pan clamps to [-1, 1].
            Audio.SetVolume(voice, -2f);
            Audio.SetPitch(voice, 0f);
            Audio.SetPan(voice, 3f);
            Assert.That(Audio.GetVolume(voice), Is.EqualTo(0f));
            Assert.That(Audio.GetPitch(voice), Is.EqualTo(0.8f).Within(1.0e-4f));
            Assert.That(Audio.GetPan(voice), Is.EqualTo(1f));

            Audio.Pause(voice);
            Assert.That(Audio.IsAlive(voice), Is.True);
            Assert.That(Audio.IsPaused(voice), Is.True);
            Assert.That(Audio.IsPlaying(voice), Is.False);

            Audio.Resume(voice);
            Assert.That(Audio.IsAlive(voice), Is.True);
            Assert.That(Audio.IsPaused(voice), Is.False);
            Assert.That(Audio.IsPlaying(voice), Is.True);

            Audio.Stop(voice);
            Assert.That(Audio.IsAlive(voice), Is.False);
            Assert.That(Audio.IsPlaying(voice), Is.False);
            Assert.That(Audio.GetAliveVoiceCount(), Is.EqualTo(0u));
            Assert.That(Audio.GetVolume(voice), Is.EqualTo(0f));
            Assert.That(Audio.GetPitch(voice), Is.EqualTo(0f));
            Assert.That(Audio.GetPan(voice), Is.EqualTo(0f));

            // Reusing the freed slot bumps Version, keeping the stopped handle stale.
            AudioVoiceHandle nextVoice = Audio.Play2D(s_ToneGuid, new AudioPlayOptions { Loop = true });
            Assert.That(nextVoice.Index, Is.EqualTo(voice.Index));
            Assert.That(nextVoice.Version, Is.Not.EqualTo(voice.Version));
            Assert.That(Audio.IsAlive(voice), Is.False);
            Assert.That(Audio.IsAlive(nextVoice), Is.True);

            Audio.Stop(nextVoice);
            Assert.That(Audio.GetAliveVoiceCount(), Is.EqualTo(0u));
            Assert.That(Audio.IsAlive(nextVoice), Is.False);
        }

        /// <summary>The managed Audio class omits StopAllVoices and omits the unused world parameter on Play3D/SetEmitter3D.</summary>
        [Test]
        public void ScriptSurfaceOmitsStopAllVoicesAndWorldParameter()
        {
            Assert.That(typeof(Audio).GetMethod("StopAllVoices"), Is.Null);

            var play3D = typeof(Audio).GetMethod(nameof(Audio.Play3D));
            Assert.That(play3D, Is.Not.Null);
            Assert.That(play3D!.GetParameters().Length, Is.EqualTo(4));

            var setEmitter3D = typeof(Audio).GetMethod(nameof(Audio.SetEmitter3D));
            Assert.That(setEmitter3D, Is.Not.Null);
            Assert.That(setEmitter3D!.GetParameters().Length, Is.EqualTo(3));
        }

        /// <summary>Play3D, SetEmitter3D, SetFalloff, and GetFalloff preserve double-precision world positions and curve rules.</summary>
        [Test]
        public void Play3DFalloffAndEmitterMovementRoundTrip()
        {
            Assert.That(GE_TestScene_SetAudioListener(300000.0, 0.0, 0.0), Is.EqualTo(0));

            var options = new AudioPlayOptions
            {
                Volume = 0.8f,
                Loop = true,
                Bus = AudioBus.SFX,
                Falloff = new AudioFalloff
                {
                    Model = AudioAttenuationModel.Linear,
                    MinDistance = 10f,
                    MaxDistance = 20f,
                    Rolloff = 1f,
                },
            };
            var nearPosition = new WorldPosition { X = 300005.0, Y = 0.0, Z = 0.0 };
            AudioVoiceHandle voice = Audio.Play3D(s_ToneGuid, nearPosition, Vector3.Zero, options);
            Assert.That(Audio.IsPlaying(voice), Is.True);

            AudioFalloff initialFalloff = Audio.GetFalloff(voice);
            Assert.That(initialFalloff.Model, Is.EqualTo(AudioAttenuationModel.Linear));
            Assert.That(initialFalloff.MinDistance, Is.EqualTo(10f));
            Assert.That(initialFalloff.MaxDistance, Is.EqualTo(20f));
            Assert.That(initialFalloff.Rolloff, Is.EqualTo(1f));

            Assert.That(GE_TestScene_MeasureAudioPeak(4, 8, out float nearCapture, out _), Is.EqualTo(0));
            Assert.That(nearCapture, Is.GreaterThan(0.01f), "voice inside minDistance is audible at 300 km from origin");

            // Move past maxDistance on a Linear rolloff=1 curve: signal drops to silence.
            var farPosition = new WorldPosition { X = 300050.0, Y = 0.0, Z = 0.0 };
            Audio.SetEmitter3D(voice, farPosition, new Vector3(1f, 0f, 0f));
            Assert.That(GE_TestScene_MeasureAudioPeak(4, 8, out float farCapture, out _), Is.EqualTo(0));
            Assert.That(farCapture, Is.LessThan(nearCapture * 0.1f), "voice moved past linear maxDistance attenuates");

            var updatedFalloff = new AudioFalloff
            {
                Model = AudioAttenuationModel.Exponential,
                MinDistance = 4f,
                MaxDistance = 80f,
                Rolloff = 2f,
            };
            Audio.SetFalloff(voice, updatedFalloff);
            AudioFalloff readBack = Audio.GetFalloff(voice);
            Assert.That(readBack.Model, Is.EqualTo(AudioAttenuationModel.Exponential));
            Assert.That(readBack.MinDistance, Is.EqualTo(4f));
            Assert.That(readBack.MaxDistance, Is.EqualTo(80f));
            Assert.That(readBack.Rolloff, Is.EqualTo(2f));

            // Invalid minDistance is ignored, leaving the active falloff intact.
            Audio.SetFalloff(voice, new AudioFalloff { Model = AudioAttenuationModel.None, MinDistance = 0f });
            Assert.That(Audio.GetFalloff(voice).Model, Is.EqualTo(AudioAttenuationModel.Exponential));

            // SetPan leaves a spatialized voice unchanged.
            float panBefore = Audio.GetPan(voice);
            Audio.SetPan(voice, -0.9f);
            Assert.That(Audio.GetPan(voice), Is.EqualTo(panBefore));
        }

        /// <summary>Each of the six buses stores its own clamped volume, and unrecognized bus values do not alter Master.</summary>
        [Test]
        public void BusVolumesAreIndependentClampedAndGuarded()
        {
            AudioBus[] buses =
            {
                AudioBus.Master,
                AudioBus.Music,
                AudioBus.SFX,
                AudioBus.UI,
                AudioBus.VO,
                AudioBus.Aux,
            };
            float[] expected = { 0.9f, 0.7f, 0.5f, 0.4f, 0.3f, 0.2f };

            for (int busIndex = 0; busIndex < buses.Length; ++busIndex)
            {
                Assert.That((ushort)buses[busIndex], Is.EqualTo((ushort)busIndex));
                Audio.SetBusVolume(buses[busIndex], expected[busIndex]);
            }
            for (int busIndex = 0; busIndex < buses.Length; ++busIndex)
            {
                Assert.That(Audio.GetBusVolume(buses[busIndex]), Is.EqualTo(expected[busIndex]).Within(1.0e-4f));
            }

            Audio.SetBusVolume(AudioBus.SFX, -1f);
            Assert.That(Audio.GetBusVolume(AudioBus.SFX), Is.EqualTo(0f));
            Audio.SetBusVolume(AudioBus.SFX, 2.5f);
            Assert.That(Audio.GetBusVolume(AudioBus.SFX), Is.EqualTo(1f));
            Audio.SetBusVolume(AudioBus.SFX, float.NaN);
            Assert.That(Audio.GetBusVolume(AudioBus.SFX), Is.EqualTo(1f));

            var invalidBus = (AudioBus)99;
            Audio.SetBusVolume(invalidBus, 0.1f);
            Assert.That(Audio.GetBusVolume(AudioBus.Master), Is.EqualTo(0.9f).Within(1.0e-4f));
            Assert.That(Audio.GetBusVolume(invalidBus), Is.EqualTo(0f));
            Assert.That(Audio.GetBusMeterLevel(invalidBus), Is.EqualTo(0f));
        }

        /// <summary>Play2D routes to the requested bus and peaks its meter; SetMasterMuted silences the Master meter while keeping bus volumes.</summary>
        [Test]
        public void BusRoutingMeteringAndMasterMuteWork()
        {
            // A bus volume change does not move the meter; only the mixed signal on the bus does.
            Audio.SetBusVolume(AudioBus.VO, 0.65f);
            Assert.That(Audio.GetBusMeterLevel(AudioBus.VO), Is.EqualTo(0f));

            AudioVoiceHandle voice = Audio.Play2D(s_ToneGuid, new AudioPlayOptions
            {
                Volume = 0.5f,
                Loop = true,
                Bus = AudioBus.VO,
            });
            Assert.That(Audio.IsPlaying(voice), Is.True);

            Assert.That(Audio.IsMasterMuted(), Is.False);
            Assert.That(GE_TestScene_MeasureAudioPeak(4, 8, out float unmutedCapture, out float unmutedMasterMeter), Is.EqualTo(0));
            Assert.That(unmutedCapture, Is.GreaterThan(0f));
            Assert.That(unmutedMasterMeter, Is.GreaterThan(0f));
            Assert.That(Audio.GetBusMeterLevel(AudioBus.VO), Is.GreaterThan(0f));

            // Muting the VO bus silences the voice even while Master remains at unity, proving bus routing.
            Audio.SetBusVolume(AudioBus.VO, 0f);
            Assert.That(GE_TestScene_MeasureAudioPeak(4, 8, out float silencedBusCapture, out _), Is.EqualTo(0));
            Assert.That(silencedBusCapture, Is.EqualTo(0f));
            Audio.SetBusVolume(AudioBus.VO, 0.65f);

            Audio.SetMasterMuted(true);
            Assert.That(Audio.IsMasterMuted(), Is.True);
            Assert.That(GE_TestScene_IsNativeAudioMasterMuted(out int nativeMutedWhileScriptMuted), Is.EqualTo(0));
            Assert.That(nativeMutedWhileScriptMuted, Is.EqualTo(0), "script mute must not mutate native host master mute");
            Assert.That(Audio.GetBusVolume(AudioBus.VO), Is.EqualTo(0.65f).Within(1.0e-4f));
            Assert.That(GE_TestScene_MeasureAudioPeak(4, 8, out float mutedCapture, out float mutedMasterMeter), Is.EqualTo(0));
            Assert.That(mutedCapture, Is.GreaterThan(0f));
            Assert.That(mutedMasterMeter, Is.EqualTo(0f));
            Assert.That(Audio.IsPlaying(voice), Is.True);

            Audio.SetMasterMuted(false);
            Assert.That(Audio.IsMasterMuted(), Is.False);

            // While the native host master mute is active, Audio.SetMasterMuted(false) cannot clear it or unmute output.
            Assert.That(GE_TestScene_SetNativeAudioMasterMuted(1), Is.EqualTo(0));
            Assert.That(Audio.IsMasterMuted(), Is.False);
            Audio.SetMasterMuted(false);
            Assert.That(GE_TestScene_IsNativeAudioMasterMuted(out int nativeMutedAfterScriptUnmute), Is.EqualTo(0));
            Assert.That(nativeMutedAfterScriptUnmute, Is.EqualTo(1));
            Assert.That(GE_TestScene_MeasureAudioPeak(4, 8, out float hostMutedCapture, out float hostMutedMasterMeter), Is.EqualTo(0));
            Assert.That(hostMutedCapture, Is.GreaterThan(0f));
            Assert.That(hostMutedMasterMeter, Is.EqualTo(0f));
        }
    }
}
