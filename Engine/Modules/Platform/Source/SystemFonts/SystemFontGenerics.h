#pragma once

#include "Platform/SystemFonts.h"

#include <optional>
#include <string_view>

namespace GameEngine::Platform
{

// The concrete font a platform ships for each kind of generic family.
struct GenericFontFaces
{
    std::string_view SansSerif;
    std::string_view Serif;
    std::string_view Monospace;
};

// Maps a CSS generic family (FindGenericFontKind) to the backend's concrete OS font, so
// the OS lookup gets a real family name rather than a keyword it resolves to an arbitrary
// default. Other names pass through.
inline std::string_view MapGenericFontFamily(std::string_view family, const GenericFontFaces& faces)
{
    const std::optional<GenericFontKind> kind = FindGenericFontKind(family);
    if (!kind)
        return family;
    switch (*kind)
    {
    case GenericFontKind::SansSerif: return faces.SansSerif;
    case GenericFontKind::Serif:     return faces.Serif;
    case GenericFontKind::Monospace: return faces.Monospace;
    }
    return family;
}

} // namespace GameEngine::Platform
