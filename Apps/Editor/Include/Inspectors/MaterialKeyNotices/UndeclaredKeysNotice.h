#pragma once

#include "Rendering/Materials/MaterialDocument.h"

#include <functional>
#include <string>
#include <vector>

namespace GameEngine
{
class UIElement;

namespace Rendering
{
struct ShaderProperty;
}

namespace Editor
{

// The keys of `ignored` that the material file holds, in the order of `fileKeys`, the file's own. A
// value the load fills in and the file does not hold is no value the author can remove.
std::vector<const Rendering::ShaderProperty*> IgnoredKeysInFile(
    const std::vector<const Rendering::ShaderProperty*>& ignored, const std::vector<std::string>& fileKeys);

// Appends the warning line for values the shader ignores (Rendering::FindIgnoredMaterialKeys) that
// `materialFile` holds as `properties`, or nothing when `ignored` is empty. Remove Unused Values calls
// `onRemove`; Copy Shader Lines copies the lines that declare the values, which go in `surfaceShader`.
void AddIgnoredKeysNotice(UIElement* content, const std::vector<const Rendering::ShaderProperty*>& ignored,
                          const MaterialPropertyMap& properties, const std::string& surfaceShader,
                          const std::string& materialFile, std::function<void()> onRemove);

// Appends the warning notice for unknown keys (Rendering::UnknownKeyLines), or nothing when `lines` is
// empty.
void AddUnknownKeysNotice(UIElement* content, const std::vector<std::string>& lines);

} // namespace Editor
} // namespace GameEngine
