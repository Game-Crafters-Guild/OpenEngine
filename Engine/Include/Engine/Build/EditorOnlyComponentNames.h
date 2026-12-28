#pragma once

#include "Types/FlatSet.h"

#include <string>
#include <string_view>

namespace GameEngine
{

/// The names that a scene file can give to the editor-only components, those marked "// @ge-editor-only"
/// (ComponentFieldRegistry::IsComponentEditorOnly), as the scene reader takes them. The set does not change after it is
/// made, so an export reads it on its job while the main thread reloads scripts and changes the component registries.
class EditorOnlyComponentNames
{
  public:
    /// The names of the components that are registered now. Main thread only.
    static EditorOnlyComponentNames OfRegisteredComponents();

    /// Whether `component`, the component of a line in a scene file, is an editor-only one. In any letter case.
    bool Contains(std::string_view component) const;

  private:
    EditorOnlyComponentNames() = default;

    FlatSet<std::string> m_Names; // in lower case, with "::" after each namespace
};

} // namespace GameEngine
