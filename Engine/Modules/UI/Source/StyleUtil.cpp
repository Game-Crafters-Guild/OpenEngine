#include "UI/StyleUtil.h"

#include "StyleUtilInternal.h"
#include "Types/PathUtils.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::UIUtil
{
namespace
{
// Assets/defaults.css gives this class `display: none`.
constexpr const char* kHiddenClass = "hidden";

// True when `name` is `prefix` followed by one or more ASCII digits.
bool IsNumberedClass(std::string_view name, std::string_view prefix)
{
    if (name.size() <= prefix.size() || !name.starts_with(prefix))
        return false;
    return std::ranges::all_of(name.substr(prefix.size()),
                               [](char character) { return character >= '0' && character <= '9'; });
}
} // namespace

std::string NormalizeCssUrlPath(std::string path)
{
    constexpr std::string_view kAssetScheme = "asset:";
    if (path.starts_with(kAssetScheme))
        path.erase(0, kAssetScheme.size());
    return path;
}

std::optional<std::filesystem::path> PathFromCssUrl(std::string url)
{
    const std::string normalized = NormalizeCssUrlPath(std::move(url));
    if (normalized.empty())
        return std::nullopt;
    return PathFromUtf8IfValid(normalized);
}

void SetShown(UIElement& element, bool shown)
{
    if (shown)
        element.RemoveClass(kHiddenClass);
    else
        element.AddClass(kHiddenClass);
}

void SetClassPresent(UIElement& element, const std::string& className, bool present)
{
    if (present)
        element.AddClass(className);
    else
        element.RemoveClass(className);
}

void SetButtonAccent(UIElement& button, bool hasAccent)
{
    SetClassPresent(button, "primary", hasAccent);
    SetClassPresent(button, "secondary", !hasAccent);
}

void ReplaceNumberedClass(UIElement& element, std::string_view prefix, const std::string& className)
{
    const std::vector<std::string>& classes = element.GetClasses();
    std::size_t index = 0;
    while (index < classes.size())
    {
        if (classes[index] == className || !IsNumberedClass(classes[index], prefix))
        {
            ++index;
            continue;
        }
        // RemoveClass erases this entry, so the next class moves to `index`.
        const std::string stale = classes[index];
        element.RemoveClass(stale);
    }
    element.AddClass(className);
}

} // namespace GameEngine::UIUtil
