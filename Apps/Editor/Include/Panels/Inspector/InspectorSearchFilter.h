#pragma once

#include "Types/Types.h"

#include <string>
#include <string_view>

namespace GameEngine
{
class UIElement;
}

namespace GameEngine::Editor
{

/// The search of the Inspector. It marks the labels and the section titles that hold the text, opens the sections with
/// a match, and hides the rows and the sections without one. The marks are classes on the elements and no element is
/// remembered, so rows may be deleted and added while a search is active.
/// A search never hides a section with the class "search-kept", and opens it when nothing matches: it holds values that
/// have no row until the user selects something, and it says so.
class InspectorSearchFilter
{
  public:
    enum class Scope : uint8
    {
        All,
        Labels,
        Sections
    };

    void SetScope(Scope scope) { m_Scope = scope; }
    /// Searches `content` for `text`; an empty text ends the search.
    void Apply(UIElement& content, std::string_view text);
    /// Marks `content` again for the present text, after rows were deleted or added.
    void Refresh(UIElement& content) const;

  private:
    bool MarkMatches(UIElement& element) const;
    bool IsMatch(const UIElement& element) const;

    std::string m_Text;
    Scope m_Scope = Scope::All;
};

} // namespace GameEngine::Editor
