#include "Assets/Parsers/UILayoutAssetParser.h"
#include "Assets/Parsers/ParserExtractionHelpers.h"

#include "AssetCore/DepEdge.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{

namespace
{

// The first position at or after `position` that holds no space, tab or line end.
size_t SkipWhitespace(const std::string& text, size_t position)
{
    while (position < text.size() &&
           (text[position] == ' ' || text[position] == '\t' || text[position] == '\r' || text[position] == '\n'))
        ++position;
    return position;
}

} // namespace

bool UILayoutAssetParser::CanParse(const std::filesystem::path& filePath) const
{
    // For .xml, sniff the content to decide whether this is a UI layout XML vs generic XML.
    if (ToLowerAscii(PathToUtf8(filePath.extension())) == ".xml")
    {
        // Detect the first element tag in the file's first bytes only, read from the game's packed file when it
        // holds the file, else from the disk. A sniff inside a decode reads its own file, not the decode's inputs.
        constexpr uint64 kSniffBytes = 8192;
        const ScopedAssetDecodeInputFiles readsItsOwnFile(nullptr);
        ByteBuffer storage;
        const ByteBuffer* bytes = ReadAssetDecodeInputFile({filePath, kSniffBytes}, storage);
        if (!bytes)
        {
            return false;
        }

        std::string text(reinterpret_cast<const char*>(bytes->Data()), bytes->Size());

        // Strip UTF-8 BOM if present.
        if (text.size() >= 3 &&
            static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB &&
            static_cast<unsigned char>(text[2]) == 0xBF)
        {
            text.erase(0, 3);
        }

        // Very small non-validating scan: skip whitespace, comments, and XML declarations,
        // then read the first start tag name.
        size_t position = 0;
        for (int steps = 0; steps < 64; ++steps)
        {
            position = SkipWhitespace(text, position);
            if (position >= text.size())
                return false;

            if (text.compare(position, 4, "<!--") == 0)
            {
                const size_t end = text.find("-->", position + 4);
                if (end == std::string::npos)
                    return false;
                position = end + 3;
                continue;
            }
            if (text.compare(position, 2, "<?") == 0)
            {
                const size_t end = text.find("?>", position + 2);
                if (end == std::string::npos)
                    return false;
                position = end + 2;
                continue;
            }
            if (text.compare(position, 9, "<!DOCTYPE") == 0 || text.compare(position, 9, "<!doctype") == 0)
            {
                const size_t end = text.find('>', position + 2);
                if (end == std::string::npos)
                    return false;
                position = end + 1;
                continue;
            }

            if (text[position] != '<')
            {
                // Not a tag; skip one char and continue.
                ++position;
                continue;
            }

            // Found '<'
            ++position;
            if (position >= text.size())
                return false;

            if (text[position] == '/' || text[position] == '!' || text[position] == '?')
            {
                // Closing tag or other markup; skip until next '>' and continue.
                const size_t end = text.find('>', position);
                if (end == std::string::npos)
                    return false;
                position = end + 1;
                continue;
            }

            // Parse tag name [A-Za-z0-9_:-]+ until whitespace or '>' or '/'.
            const size_t nameStart = position;
            while (position < text.size())
            {
                const char character = text[position];
                if (character == ' ' || character == '\t' || character == '\r' || character == '\n' ||
                    character == '>' || character == '/')
                    break;
                ++position;
            }
            if (position <= nameStart)
                return false;

            const std::string name = ToLowerAscii(std::string_view(text).substr(nameStart, position - nameStart));

            // Heuristic: treat known UI root/control element names as UILayout.
            if (name == "ui" || name == "uielement" || name == "label" || name == "button" ||
                name == "checkbox" || name == "toggle" || name == "slider" || name == "foldout" ||
                name == "accordion" || name == "accordionitem" || name == "dropdown")
            {
                return true;
            }

            return false;
        }

        return false;
    }

    // For .uxml/.xaml, extension match is sufficient.
    return AssetParser::CanParse(filePath);
}

namespace
{

// Find every `<attrName>="<value>"` occurrence in the body. The match is
// intentionally loose — it doesn't validate XML structure or element
// scope, and trades false positives (a `style="foo"` literal inside text
// content) for simplicity. False positives become path-form edges that
// don't resolve in the registry; they're benign noise.
//
// Required: the attribute name must be preceded by whitespace (or a tag
// open `<`) so we don't match e.g. `font-style="italic"` when looking
// for `style=`.
template <typename Emit>
void ScanAttribute(std::string_view body, std::string_view attrName, Emit emit)
{
    const std::string needle = std::string(attrName) + "=\"";
    size_t pos = 0;
    while ((pos = body.find(needle, pos)) != std::string_view::npos)
    {
        // Boundary check: char before `attrName` must be whitespace or '<'.
        if (pos > 0)
        {
            const char prev = body[pos - 1];
            if (prev != ' ' && prev != '\t' && prev != '\r' && prev != '\n' && prev != '<')
            {
                ++pos;
                continue;
            }
        }
        const size_t valueStart = pos + needle.size();
        const size_t valueEnd = body.find('"', valueStart);
        if (valueEnd == std::string_view::npos)
            return; // unterminated; bail
        emit(body.substr(valueStart, valueEnd - valueStart));
        pos = valueEnd + 1;
    }
}

} // namespace

bool UILayoutAssetParser::ExtractDependencies(const GUID& referrer,
                                              const AssetMetadata& metadata,
                                              DepEdgeSink& sink) const
{
    const std::string body = ParserExtraction::ReadFileBody(metadata.Path);
    if (body.empty())
        return false;

    uint32_t styleOrdinal = 0;
    uint32_t layoutOrdinal = 0;

    ScanAttribute(body, "style", [&](std::string_view value)
    {
        if (value.empty())
            return;
        DepEdge e;
        e.Referrer = referrer;
        e.Kind = DepEdgeKind::UILayoutStyle;
        e.FieldLocator = "style[" + std::to_string(styleOrdinal) + "]";
        e.Ordinal = styleOrdinal++;
        if (ParserExtraction::LooksLikeGuid(value))
            e.Target = GUID(std::string(value).c_str());
        else
            e.TargetPath = ParserExtraction::NormalizeAuthoredPath(value);
        if (IsValidDepEdge(e))
            sink.Emit(std::move(e));
    });

    ScanAttribute(body, "layout", [&](std::string_view value)
    {
        if (value.empty())
            return;
        DepEdge e;
        e.Referrer = referrer;
        // No dedicated kind for sub-layout includes; Other is fine. The
        // FieldLocator distinguishes it from style refs for the retarget UX.
        e.Kind = DepEdgeKind::Other;
        e.FieldLocator = "layout[" + std::to_string(layoutOrdinal) + "]";
        e.Ordinal = layoutOrdinal++;
        if (ParserExtraction::LooksLikeGuid(value))
            e.Target = GUID(std::string(value).c_str());
        else
            e.TargetPath = ParserExtraction::NormalizeAuthoredPath(value);
        if (IsValidDepEdge(e))
            sink.Emit(std::move(e));
    });

    return true;
}

std::vector<std::string> UILayoutAssetParser::FindInlineStyles(std::string_view body)
{
    std::vector<std::string> styles;
    ScanAttribute(body, "style", [&styles](std::string_view value)
    {
        if (value.find(':') != std::string_view::npos)
            styles.emplace_back(value);
    });
    return styles;
}

} // namespace GameEngine
