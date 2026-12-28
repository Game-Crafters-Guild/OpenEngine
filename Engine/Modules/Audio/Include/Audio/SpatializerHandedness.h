#pragma once

namespace GameEngine::Audio
{

// miniaudio defaults to right-handed OpenGL (forward = -Z). This engine is
// left-handed +Z forward. Stereo L/R is decided in the look-at at
// miniaudio.h (~52969): axisX = cross(look, worldUp), then negated when
// listener.config.handedness is ma_handedness_left. We always run left-handed
// so world +X (listener looking along +Z, up +Y) is the right ear.
//
// ma_spatializer.handedness is a different field: it only swaps the emitter's
// default cone direction at spatializer init. Panning reads the listener.
inline constexpr bool kMiniaudioListenerLeftHanded = true;

} // namespace GameEngine::Audio
