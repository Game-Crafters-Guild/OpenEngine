#pragma once

namespace GameEngine
{

class EditorDebugServer;

// Readback of the sky the renderer draws this frame: every SkySettings input the sky passes read,
// exactly as the sky system handed them over, so two runs or two builds can be compared input by
// input instead of pixel by pixel.
void RegisterSkyDebugHandlers(EditorDebugServer& server);

// The sun glare's report (`get_sun_glare`): for each view, the gate at which the glare node returned,
// the push constants of its pass, and the values that its shipped vertex stage derives.
void RegisterSunGlareDebugHandlers(EditorDebugServer& server);

} // namespace GameEngine
