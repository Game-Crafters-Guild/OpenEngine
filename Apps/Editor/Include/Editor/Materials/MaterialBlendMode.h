#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace GameEngine
{

struct MaterialBlendState;
struct MaterialDocument;

namespace Editor::MaterialRows
{

/// A named blend of the material inspector's Blend row. Each mode except Custom is one `blend`
/// block of the material file. Custom is a block that no mode matches: the row shows it and never
/// writes it.
enum class MaterialBlendMode : uint8_t
{
    Alpha,
    Premultiplied,
    Additive,
    Custom,
};

/// The mode that `blend` reads as. No block, and a block that holds only the default factors, read
/// as Alpha.
MaterialBlendMode BlendModeOf(const std::optional<MaterialBlendState>& blend);

/// Sets the `blend` block of `mode` on `doc` (no block for Alpha) and sets its alpha mode to Blend,
/// because a mesh uses the block only then. Returns false, and leaves `doc` as it is, for Custom
/// and for the mode that `doc` already has with Blend.
bool ApplyBlendMode(MaterialDocument& doc, MaterialBlendMode mode);

/// The name the row shows and stores as the option's value.
std::string_view BlendModeName(MaterialBlendMode mode);

/// The mode with the name `name`, or nothing for a name that is not a mode.
std::optional<MaterialBlendMode> BlendModeFromName(std::string_view name);

} // namespace Editor::MaterialRows

} // namespace GameEngine
