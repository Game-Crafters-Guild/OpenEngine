#pragma once

// Internal helpers shared by per-parser ExtractDependencies implementations.
// Keep tiny and inline-able — these run on the asset-scan hot path.

#include "AssetCore/DepEdge.h"
#include "AssetCore/GUID.h"
#include "FileSystem/SharedFileRead.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::ParserExtraction
{

// 36-char canonical GUID shape ("XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX") with
// hex digits at every non-hyphen position. Cheaper than full parse-and-check;
// authoring layer always emits this exact shape.
inline bool LooksLikeGuid(std::string_view s) noexcept
{
    if (s.size() != 36)
        return false;
    for (size_t i = 0; i < s.size(); ++i)
    {
        const char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23)
        {
            if (c != '-')
                return false;
        }
        else
        {
            const bool isHex = (c >= '0' && c <= '9') ||
                               (c >= 'a' && c <= 'f') ||
                               (c >= 'A' && c <= 'F');
            if (!isHex)
                return false;
        }
    }
    return true;
}

// Reads the whole file into a std::string through the shared-open read, so an external
// safe-save can replace the file during the read (see SharedFileRead.h).
// An I/O failure returns an empty string, and the parser then returns false.
inline std::string ReadFileBody(const std::filesystem::path& path)
{
    std::string body;
    if (!ReadFileTextShared(path, body))
        return {};
    return body;
}

// Path-form targets are stored canonical mount-relative — same form as
// AssetMetadata::Path. Authored references frequently use platform-native
// separators (especially on Windows); normalize to forward-slash so the
// registry-side resolver sees the canonical form.
inline std::string NormalizeAuthoredPath(std::string_view raw)
{
    std::string out(raw);
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

// Emits the edge from `referrer` to the asset that `reference` names: a GUID, or else an authored path.
// An empty reference, or a GUID that parses to null, emits nothing.
inline void EmitReferenceEdge(DepEdgeSink& sink, const GUID& referrer, DepEdgeKind kind, std::string fieldLocator,
                              const std::string& reference)
{
    if (reference.empty())
        return;
    DepEdge edge;
    edge.Referrer = referrer;
    edge.Kind = kind;
    edge.FieldLocator = std::move(fieldLocator);
    if (LooksLikeGuid(reference))
        edge.Target = GUID(reference);
    else
        edge.TargetPath = NormalizeAuthoredPath(reference);
    if (IsValidDepEdge(edge))
        sink.Emit(std::move(edge));
}

} // namespace GameEngine::ParserExtraction
