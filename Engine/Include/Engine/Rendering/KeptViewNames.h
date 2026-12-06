#pragma once

#include "Rendering/Camera/CameraTypes.h"
#include "Types/FunctionRef.h"
#include "Types/FlatMap.h"

#include <compare>
#include <cstdint>
#include <memory>
#include <string>

namespace GameEngine::Engine::Renderer
{

/// The names built once for a view and a key and kept until the view is released or the table is cleared. A render
/// owner keeps one table for each family of names (pass names, pool names), and its view-released path erases the view.
class KeptViewNames
{
  public:
    /// The part of a name's key that the owner chooses beside the view: two words, compared whole. An owner that makes
    /// a word from text uses the engine's StringId, so two texts with one id share a name.
    struct NameKey
    {
        uint64_t First = 0;
        uint64_t Second = 0;
        auto operator<=>(const NameKey&) const = default;
    };

    /// The kept name of (view, key): `build` fills the empty string at the first call only and can ask this table for
    /// other keys; a later call asks for no memory. The reference stays valid until EraseView of its view or Clear:
    /// each name owns its allocation, so inserts and erases of other keys do not move it.
    const std::string& GetOrBuild(Rendering::ViewId view, NameKey key, FunctionRef<void(std::string&)> build);
    /// Erases every name of `view`; the names of other views stay where they are.
    void EraseView(Rendering::ViewId view);
    /// Erases every name (the owner's names changed, for example with a new blueprint).
    void Clear();

  private:
    friend struct KeptViewNamesTestAccess;

    // Ordered by view first, so the names of one view sit side by side.
    struct Key
    {
        Rendering::ViewId View = 0;
        NameKey Name;
        auto operator<=>(const Key&) const = default;
    };
    FlatMap<Key, std::unique_ptr<std::string>> m_Names;
};

} // namespace GameEngine::Engine::Renderer
