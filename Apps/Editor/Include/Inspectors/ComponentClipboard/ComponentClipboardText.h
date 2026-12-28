#pragma once

#include "ECS/Component/StoredComponentBytes.h"
#include "Inspectors/ComponentClipboard/ComponentPaste.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{
/// One copied component as the clipboard text carries it.
struct CopiedComponent
{
    std::string Name; // ComponentClipboardName of its type
    ECS::ComponentLayoutFingerprint Layout = 0; // of Bytes
    std::vector<std::uint8_t> Bytes;
    CopiedSpline Spline{}; // of a SplineComponent
    ClipboardOrigin Origin{}; // of the numbers in Bytes
};

/// The component `typeId` of `entity`. Nothing when the entity does not have it.
std::optional<CopiedComponent> CopyComponent(const ECS::World& world, ECS::EntityHandle entity,
                                             ECS::ComponentTypeId typeId);

/// The name of a component type in the clipboard text: its title, or its registered type name when the title does not
/// lead back to the type (a script component has no registered title).
std::string ComponentClipboardName(ECS::ComponentTypeId typeId);

/// The type that ComponentClipboardName gave `name`, looked up as a title first. False when this editor has none.
bool TryFindCopiedComponentType(const std::string& name, ECS::ComponentTypeId& out);

/// The clipboard text of `components`: the prefix, then one line for each as "name|layout|bytes|spline|session|world".
/// The layout, the bytes and the spline are in hex. The layout lets a paste after a hot reload, or in another editor,
/// tell whether the bytes still fit. The ClipboardOrigin lets it tell whether the numbers in them name the same things.
std::string EncodeComponentClipboard(std::span<const CopiedComponent> components);

/// Reads text that EncodeComponentClipboard wrote. False for any other text.
bool DecodeComponentClipboard(std::string_view text, std::vector<CopiedComponent>& outComponents);

/// What the clipboard text gives an entity.
struct ComponentClipboardPaste
{
    std::vector<PastedComponent> Components;
    std::vector<std::string> Titles; // of Components
    std::string Refusal;             // what was not pasted and the fix, for the user; empty when all was
};

/// Resolves `text` to components in the layouts their types have now. A component is refused when this editor does not
/// know its type or layout, when its bytes do not fill the layout, and when a spline comes without its points. One
/// warning then holds the text of `Refusal`.
ComponentClipboardPaste ResolveComponentPaste(std::string_view text);

} // namespace GameEngine::Editor
