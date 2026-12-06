#pragma once

// User shader keywords (extensibility slice N): open, author-minted keyword
// names carried per-material in the .material `keywords` array. Each is
// sanitized to a valid C identifier and emitted GE_USER_-namespaced so it can
// never clobber an engine define. This header is the single source of the
// sanitize rule + reserved set, shared by the parser, the variant-key hash, and
// the composer emission.

#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Types/FlatSet.h"

#include <array>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine
{
namespace Rendering
{

// A material enables at most this many keywords (§2.4). Bounds the preamble and
// forbids an accidental wide multi_compile surface; extras are truncated at parse.
inline constexpr int kMaxUserKeywords = 8;

// The unprefixed defines the shader composer adds beside GenerateDefines (ShaderComposer.cpp uses these constants).
inline constexpr std::string_view kTwoSidedKeepNormalDefine = "GE_TWO_SIDED_KEEP_NORMAL";
inline constexpr std::string_view kVertexDeformationDefine = "GE_VERTEX_DEFORMATION";
inline constexpr std::string_view kSeedDeclaredSurfaceOutputDefine = "GE_SEED_DECLARED_SURFACE_OUTPUT";
inline constexpr std::string_view kStageVertexDefine = "GE_STAGE_VERTEX";
inline constexpr std::string_view kStageFragmentDefine = "GE_STAGE_FRAGMENT";
// The composer's defines, and TEXTURE: GE_USER_TEXTURE(name) is the slot accessor macro of the adapters, so the
// GE_USER_ namespace cannot keep that name apart.
inline constexpr auto kComposerReservedDefines = std::to_array<std::string_view>({kTwoSidedKeepNormalDefine,
    kVertexDeformationDefine, kSeedDeclaredSurfaceOutputDefine, kStageVertexDefine, kStageFragmentDefine, "TEXTURE"});

// Every name of the define tables in ShaderVariantKey.h, the device defines and the composer's own names.
inline FlatSet<std::string_view> BuildReservedEngineDefines()
{
    FlatSet<std::string_view> names;
    for (const VertexAttributeDefine& entry : kVertexAttributeDefines)
        names.Insert(entry.Name);
    for (const MaterialKeywordDefine& entry : kMaterialKeywordDefines)
        names.Insert(entry.Name);
    for (const std::string_view name : kDeviceDefines)
        names.Insert(name);
    for (const std::string_view name : kComposerReservedDefines)
        names.Insert(name);
    return names;
}

// Unprefixed engine defines a sanitized keyword must never become. GE_USER_ namespacing already makes a collision
// impossible; this rejects an author's `ALPHA_TEST` keyword loudly instead of shadowing it.
inline const FlatSet<std::string_view>& ReservedEngineDefines()
{
    static const FlatSet<std::string_view> kReserved = BuildReservedEngineDefines();
    return kReserved;
}

// Whether a name is an engine define: a reserved name, or a lighting model's define (any name with its prefix).
inline bool IsReservedEngineDefine(std::string_view name)
{
    return name.starts_with(kLightingModelDefinePrefix) || ReservedEngineDefines().Contains(name);
}

// Sanitize a raw authored keyword to a valid, uppercase C identifier. Returns
// nullopt when it is empty, contains a non-identifier character, starts with a
// digit, or collides with a reserved engine define — those are rejected/skipped,
// never emitted (the preamble is raw textual injection). The returned form is
// idempotent (sanitize(sanitize(x)) == sanitize(x)), so storing it round-trips.
inline std::optional<std::string> SanitizeUserKeyword(const std::string& raw)
{
    if (raw.empty())
        return std::nullopt;
    std::string out;
    out.reserve(raw.size());
    for (char c : raw)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '_')
            out.push_back(static_cast<char>(std::toupper(uc)));
        else
            return std::nullopt; // invalid character -> reject the whole keyword
    }
    if (std::isdigit(static_cast<unsigned char>(out[0])))
        return std::nullopt; // an identifier cannot start with a digit
    if (IsReservedEngineDefine(out))
        return std::nullopt;
    return out;
}

} // namespace Rendering
} // namespace GameEngine
