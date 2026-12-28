#pragma once

namespace GameEngine
{
class UIElement;
struct InspectorContext;

void RegisterSkyEnvironmentInspector();

/// Adds the Atmosphere aerosol Preset dropdown and continuous Optical depth slider rows
/// to the Sky Environment inspector's Physical section. Picking a preset sets both fields in one
/// undo step across the selection; editing Optical depth off the active preset switches Preset to Custom.
void AddSkyAerosolRows(UIElement* parent, const InspectorContext& ctx);

} // namespace GameEngine
