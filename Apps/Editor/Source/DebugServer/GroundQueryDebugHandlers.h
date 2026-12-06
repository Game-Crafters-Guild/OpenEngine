#pragma once

namespace GameEngine
{

class EditorDebugServer;

// Queries of the scene at world points: the height of the composed terrain at a world XZ and how
// far each placed spline piece sits above or below it (GroundQueryDebugHandlers.cpp).
void RegisterGroundQueryDebugHandlers(EditorDebugServer& server);

// sample_wind: the wind a script reads at world points (WindDebugHandlers.cpp).
void RegisterWindDebugHandlers(EditorDebugServer& server);

} // namespace GameEngine
