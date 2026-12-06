#pragma once

#include <filesystem>

namespace GameEngine
{
class GUID;
struct InspectorContext;
class UIElement;

namespace Editor
{

/// Registers the editor traits of the far mark (Components::FarRepresentation): it has no Inspector section, as
/// the prefab instance's mark has none. A user sees impostors on the model: its switch and its list.
void RegisterFarRepresentationMark();

/// The model's Impostor switch in `root`, the first row of its LOD tab. It saves `assets.lod.impostor` of the
/// model at `modelPath` at once; every marked placement of the model follows it.
void AddModelImpostorSwitch(UIElement* root, const std::filesystem::path& modelPath, const InspectorContext& context);

/// The model inspector's Impostors section in `root`: how many of the bound the model uses, one row per
/// impostor that placements of the model ask for (its materials, its state and its size), one line per reason
/// that stops placements from making one, by count, a line for the parts that draw the model outside a
/// placement, and the failure and the atlas preview of the selected row. With the switch off it says so.
void AddModelFarFormsSection(UIElement* root, const GUID& model, const InspectorContext& context);

} // namespace Editor
} // namespace GameEngine
