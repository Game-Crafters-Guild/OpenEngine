#include "Rendering/Materials/Shader/ShaderPropertyTable.h"

#include "Mathematics/Vector4.h"
#include "Rendering/Materials/LegacyMaterialLanes.h"
#include "Rendering/Materials/MaterialParamsLayout.h"
#include "Rendering/Materials/MaterialPropertyBinding.h"
#include "Rendering/ShaderGraph/SgTagParser.h"
#include "Types/FormatNumber.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include "ShaderDeformationEnvelopeParse.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>
#include <utility>

namespace GameEngine::Rendering
{

namespace
{

constexpr uint32_t kComponentsPerLane = 4;
constexpr uint32_t kBytesPerComponent = 4;

// The bare flag words the grammar accepts after the name.
constexpr std::array<const char*, 2> kFlagWords = {"hdr", "hidden"};

bool IsFlagWord(std::string_view token)
{
    return std::any_of(kFlagWords.begin(), kFlagWords.end(),
                       [&](const char* w) { return token == w; });
}

// Names the composed program defines as macros around the surface: the Props
// accessor, the Mat block alias, and the lane aliases of
// material_param_lanes.glsl. A GE_Props member spelled like one would be
// rewritten by the macro before glslang saw it.
bool IsComposedProgramName(std::string_view name)
{
    return name == "Props" || name == "Mat" || name == "uBaseColor" || name.starts_with("uParams") ||
           name.starts_with("uUser");
}

bool IsQuoted(std::string_view s)
{
    return s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                             (s.front() == '\'' && s.back() == '\''));
}

std::string Unquote(std::string_view s)
{
    return IsQuoted(s) ? std::string(s.substr(1, s.size() - 2)) : std::string(s);
}

bool ParseType(std::string_view token, ShaderPropertyType& out)
{
    static constexpr std::pair<const char*, ShaderPropertyType> kTypes[] = {
        {"float", ShaderPropertyType::Float},       {"vec2", ShaderPropertyType::Vec2},
        {"vec3", ShaderPropertyType::Vec3},         {"vec4", ShaderPropertyType::Vec4},
        {"color", ShaderPropertyType::Color},       {"bool", ShaderPropertyType::Bool},
        {"int", ShaderPropertyType::Int},           {"enum", ShaderPropertyType::Enum},
    };
    for (const auto& [name, type] : kTypes)
    {
        if (token == name)
        {
            out = type;
            return true;
        }
    }
    return false;
}

bool ParseFloat(std::string_view text, float& out)
{
    const std::string s(TrimWhitespaceView(text));
    if (s.empty())
        return false;
    // std::from_chars for float is unavailable on macOS before 26.0 with the
    // Xcode 26 SDK, so parse with strtof. Trim already stripped whitespace,
    // and isfinite rejects the inf/nan spellings strtof accepts.
    char* end = nullptr;
    errno = 0;
    const float value = std::strtof(s.c_str(), &end);
    if (end != s.c_str() + s.size() || errno == ERANGE || !std::isfinite(value))
        return false;
    out = value;
    return true;
}

// The int an authored default spells, surrounding space allowed; nullopt past int's range.
std::optional<int> ParseTrimmedInt(std::string_view text)
{
    const std::optional<int64_t> value = ParseInt(TrimWhitespaceView(text));
    if (!value || !std::in_range<int>(*value))
        return std::nullopt;
    return static_cast<int>(*value);
}

// The comma-separated fields of `text`, each trimmed. An empty text is one empty field, so an empty
// default reports its component as not a number, and an empty values= list as missing a label.
std::vector<std::string> SplitCommas(std::string_view text)
{
    if (text.empty())
        return {std::string()};
    std::vector<std::string> parts;
    for (const std::string_view field : Split(text, ','))
        parts.emplace_back(TrimWhitespaceView(field));
    return parts;
}

// The tokenizer runs a value to the next key=; a bare flag written after a
// value ("default=1,0.5,0.2 hdr") therefore rides along inside it. Peel such
// trailing flag words off and hand them back as flags.
std::string PeelTrailingFlags(std::string value, std::vector<std::string>& flags)
{
    for (;;)
    {
        const std::string trimmed = TrimWhitespace(value);
        const size_t space = trimmed.find_last_of(" \t");
        if (space == std::string::npos)
            return trimmed;
        const std::string tail = trimmed.substr(space + 1);
        if (!IsFlagWord(tail))
            return trimmed;
        flags.push_back(tail);
        value = trimmed.substr(0, space);
    }
}

struct LineScan
{
    std::string Text;
    uint32_t Line = 0;
};

// Every `// @property` declaration line, with the tag as the first token after
// `//` (a mid-prose mention is not a declaration) and `@propertyX` excluded.
std::vector<LineScan> FindDeclarationLines(const std::string& source)
{
    std::vector<LineScan> out;
    uint32_t lineNumber = 0;
    for (const std::string_view line : Split(source, '\n'))
    {
        ++lineNumber;
        const size_t start = line.find_first_not_of(" \t\r");
        if (start == std::string_view::npos || line.compare(start, 2, "//") != 0)
            continue;
        size_t at = start + 2;
        while (at < line.size() && (line[at] == ' ' || line[at] == '\t'))
            ++at;
        static constexpr std::string_view kTag = "@property";
        if (line.compare(at, kTag.size(), kTag) != 0)
            continue;
        const size_t after = at + kTag.size();
        if (after < line.size() && line[after] != ' ' && line[after] != '\t')
            continue;
        out.push_back({std::string(line.substr(start)), lineNumber});
    }
    return out;
}

struct Parser
{
    const ShaderPropertySource& Source;
    ShaderPropertyTable& Table;

    void Error(uint32_t line, std::string message)
    {
        Table.Errors.push_back({Source.File, line, std::move(message)});
    }

    void ParseLine(const LineScan& scan)
    {
        const auto attrs = ShaderGraph::ParseTagAttributes(scan.Text);
        std::vector<std::string> positional;
        std::vector<std::pair<std::string, std::string>> keyed;
        for (const auto& [key, value] : attrs)
        {
            if (key == "kind")
                continue;
            if (key.starts_with("arg"))
                positional.push_back(value);
            else
                keyed.emplace_back(key, value);
        }

        ShaderProperty prop{};
        prop.Origin = Source.Origin;
        prop.SourceFile = Source.File;
        prop.SourceLine = scan.Line;

        if (positional.size() < 2)
        {
            Error(scan.Line, "@property needs a type and a name: // @property <type> <name> "
                             "[\"Display Name\"] [default=...] [range=min,max] ...");
            return;
        }
        // Texture types are the grammar's future, not its present: name the tag
        // that declares textures today rather than reporting an unknown type.
        if (positional[0] == "texture2D" || positional[0] == "textureCube")
        {
            Error(scan.Line, "texture properties are declared with // @texture <name> [srgb|linear] "
                             "for now; '" + positional[1] + "' cannot be a @property yet");
            return;
        }
        if (!ParseType(positional[0], prop.Type))
        {
            Error(scan.Line, "unknown property type '" + positional[0] +
                                 "' (float, vec2, vec3, vec4, color, bool, int, enum)");
            return;
        }
        prop.Name = positional[1];
        if (!IsAsciiIdentifier(prop.Name))
        {
            Error(scan.Line, "property name '" + prop.Name + "' is not a valid GLSL identifier");
            return;
        }
        if (prop.Name.starts_with("ge_") || prop.Name.starts_with("GE_") || prop.Name.starts_with("gl_"))
        {
            Error(scan.Line, "property name '" + prop.Name +
                                 "' uses a reserved prefix (ge_, GE_, gl_); pick another name");
            return;
        }
        if (IsComposedProgramName(prop.Name))
        {
            Error(scan.Line, "property name '" + prop.Name + "' is reserved: Props, Mat, uBaseColor and names "
                             "starting with uParams or uUser are the composed shader's own; pick another name");
            return;
        }

        std::vector<std::string> flags;
        for (size_t i = 2; i < positional.size(); ++i)
        {
            const std::string& tok = positional[i];
            if (IsQuoted(tok))
            {
                if (!prop.DisplayName.empty())
                {
                    Error(scan.Line, "property '" + prop.Name + "' has two display names");
                    return;
                }
                prop.DisplayName = Unquote(tok);
            }
            else if (IsFlagWord(tok))
            {
                flags.push_back(tok);
            }
            else
            {
                Error(scan.Line, "property '" + prop.Name + "': unexpected token '" + tok +
                                     "' (a display name must be quoted; attributes are key=value)");
                return;
            }
        }

        std::string defaultText;
        bool hasDefault = false;
        for (auto& [key, rawValue] : keyed)
        {
            // A quoted value is verbatim content (tooltip="keep it hidden" ends in
            // prose, not the hidden flag); only a bare value runs to the next key=
            // and can carry trailing flag words to peel.
            const std::string value = IsQuoted(rawValue) ? rawValue : PeelTrailingFlags(rawValue, flags);
            if (key == "default")
            {
                defaultText = Unquote(value);
                hasDefault = true;
            }
            else if (key == "range")
            {
                const auto parts = SplitCommas(Unquote(value));
                if (parts.size() != 2 || !ParseFloat(parts[0], prop.RangeMin) ||
                    !ParseFloat(parts[1], prop.RangeMax) || prop.RangeMin >= prop.RangeMax)
                {
                    Error(scan.Line, "property '" + prop.Name + "': range must be range=min,max with min < max");
                    return;
                }
                prop.HasRange = true;
            }
            else if (key == "group")
                prop.Group = Unquote(value);
            else if (key == "visibleIf")
                prop.VisibleIf = Unquote(value);
            else if (key == "keyword")
            {
                const std::string keyword = Unquote(value);
                Error(scan.Line, "property '" + prop.Name + "': keyword= is not wired yet; enable the define with "
                                 "\"keywords\": [\"" + keyword + "\"] in the .material and read it as #ifdef GE_USER_" +
                                     keyword);
                return;
            }
            else if (key == "tooltip")
                prop.Tooltip = Unquote(value);
            else if (key == "values")
            {
                prop.EnumValues = SplitCommas(Unquote(value));
                if (prop.EnumValues.empty() || std::any_of(prop.EnumValues.begin(), prop.EnumValues.end(),
                                                           [](const std::string& s) { return s.empty(); }))
                {
                    Error(scan.Line, "property '" + prop.Name + "': values= needs a comma-separated label list");
                    return;
                }
            }
            else
            {
                Error(scan.Line, "property '" + prop.Name + "': unknown attribute '" + key +
                                     "=' (default, range, group, visibleIf, tooltip, values)");
                return;
            }
        }

        for (const std::string& flag : flags)
        {
            if (flag == "hdr")
                prop.Hdr = true;
            else if (flag == "hidden")
                prop.Hidden = true;
        }

        if (prop.Hdr && prop.Type != ShaderPropertyType::Color)
        {
            Error(scan.Line, "property '" + prop.Name + "': hdr applies to color properties only");
            return;
        }
        if (prop.HasRange && prop.Type != ShaderPropertyType::Float && prop.Type != ShaderPropertyType::Int)
        {
            Error(scan.Line, "property '" + prop.Name + "': range= applies to float and int properties only");
            return;
        }
        if (prop.Type == ShaderPropertyType::Enum && prop.EnumValues.empty())
        {
            Error(scan.Line, "property '" + prop.Name + "': enum needs values=A,B,C");
            return;
        }
        if (!ParseDefault(prop, hasDefault, defaultText, scan.Line))
            return;
        if (prop.DisplayName.empty())
            prop.DisplayName = MaterialPropertyBinding::PropertyKeyLabel(prop.Name);

        for (const ShaderProperty& existing : Table.Properties)
        {
            if (existing.Name == prop.Name)
            {
                Error(scan.Line, "property '" + prop.Name + "' is declared twice in this file (first at line " +
                                     std::to_string(existing.SourceLine) + ")");
                return;
            }
        }
        Table.Properties.push_back(std::move(prop));
    }

    bool ParseDefault(ShaderProperty& prop, bool hasDefault, const std::string& text, uint32_t line)
    {
        switch (prop.Type)
        {
        case ShaderPropertyType::Bool:
        {
            if (!hasDefault)
                return true;
            const std::string trimmed(TrimWhitespaceView(text));
            if (trimmed == "true" || trimmed == "1")
                prop.Default[0] = 1.0f;
            else if (trimmed == "false" || trimmed == "0")
                prop.Default[0] = 0.0f;
            else
            {
                Error(line, "property '" + prop.Name + "': bool default must be true or false");
                return false;
            }
            return true;
        }
        case ShaderPropertyType::Int:
        {
            if (!hasDefault)
                return true;
            const std::optional<int> v = ParseTrimmedInt(text);
            if (!v)
            {
                Error(line, "property '" + prop.Name + "': int default must be an integer");
                return false;
            }
            prop.Default[0] = static_cast<float>(*v);
            return true;
        }
        case ShaderPropertyType::Enum:
        {
            if (!hasDefault)
                return true;
            const std::string label(TrimWhitespaceView(text));
            const auto it = std::find(prop.EnumValues.begin(), prop.EnumValues.end(), label);
            if (it != prop.EnumValues.end())
            {
                prop.Default[0] = static_cast<float>(it - prop.EnumValues.begin());
                return true;
            }
            const std::optional<int> v = ParseTrimmedInt(label);
            if (v && *v >= 0 && static_cast<size_t>(*v) < prop.EnumValues.size())
            {
                prop.Default[0] = static_cast<float>(*v);
                return true;
            }
            Error(line, "property '" + prop.Name + "': enum default '" + label + "' is not one of its values");
            return false;
        }
        case ShaderPropertyType::Color:
        {
            prop.Default = {1.0f, 1.0f, 1.0f, 1.0f};
            if (!hasDefault)
                return true;
            const auto parts = SplitCommas(text);
            if (parts.size() != 3 && parts.size() != 4)
            {
                Error(line, "property '" + prop.Name + "': color default needs 3 (rgb) or 4 (rgba) numbers");
                return false;
            }
            for (size_t i = 0; i < parts.size(); ++i)
            {
                if (!ParseFloat(parts[i], prop.Default[i]))
                {
                    Error(line, "property '" + prop.Name + "': color default component '" + parts[i] +
                                    "' is not a number");
                    return false;
                }
            }
            prop.HasAlpha = parts.size() == 4;
            return true;
        }
        case ShaderPropertyType::Float:
        case ShaderPropertyType::Vec2:
        case ShaderPropertyType::Vec3:
        case ShaderPropertyType::Vec4:
        {
            if (!hasDefault)
                return true;
            const uint32_t n = prop.ComponentCount();
            const auto parts = SplitCommas(text);
            if (parts.size() != n)
            {
                Error(line, "property '" + prop.Name + "': " + ShaderPropertyTypeName(prop.Type) +
                                " default needs " + std::to_string(n) + " number(s)");
                return false;
            }
            for (uint32_t i = 0; i < n; ++i)
            {
                if (!ParseFloat(parts[i], prop.Default[i]))
                {
                    Error(line, "property '" + prop.Name + "': default component '" + parts[i] +
                                    "' is not a number");
                    return false;
                }
            }
            return true;
        }
        }
        return true;
    }
};

const char* OriginName(ShaderPropertyOrigin origin)
{
    switch (origin)
    {
    case ShaderPropertyOrigin::Adapter: return "adapter";
    case ShaderPropertyOrigin::Surface: return "surface";
    case ShaderPropertyOrigin::VertexModifier: return "vertex modifier";
    }
    return "shader";
}

// Fixed surface lanes store raw IEEE-754 floats; bool clamps non-zero values
// to 1.0, and int/enum store integer bit patterns.
bool IsFloatLaneCompatible(ShaderPropertyType type)
{
    switch (type)
    {
    case ShaderPropertyType::Float:
    case ShaderPropertyType::Vec2:
    case ShaderPropertyType::Vec3:
    case ShaderPropertyType::Vec4:
    case ShaderPropertyType::Color:
        return true;
    case ShaderPropertyType::Bool:
    case ShaderPropertyType::Int:
    case ShaderPropertyType::Enum:
        return false;
    }
    return false;
}

// Greedy first-fit over the lane grid starting at `firstLane`. A vec4 needs a
// whole lane, a vec3 the first three components of a lane (its .w stays free
// for a scalar), a vec2 an 8-byte-aligned pair, a scalar any free component.
bool PlaceProperty(ShaderProperty& prop,
                   std::array<std::array<bool, kComponentsPerLane>, kMaterialParamLaneCount>& used,
                   uint32_t firstLane)
{
    const uint32_t componentCount = prop.ComponentCount();
    for (uint32_t lane = firstLane; lane < kMaterialParamLaneCount; ++lane)
    {
        for (uint32_t component = 0; component + componentCount <= kComponentsPerLane; ++component)
        {
            if ((componentCount == 4 || componentCount == 3) && component != 0)
                break;
            if (componentCount == 2 && (component % 2) != 0)
                continue;
            bool free = true;
            for (uint32_t offset = 0; offset < componentCount; ++offset)
                free = free && !used[lane][component + offset];
            if (!free)
                continue;
            for (uint32_t offset = 0; offset < componentCount; ++offset)
                used[lane][component + offset] = true;
            prop.HasLane = true;
            prop.Lane = lane;
            prop.Component = component;
            prop.ByteOffset = (lane * kComponentsPerLane + component) * kBytesPerComponent;
            prop.ByteSize = componentCount * kBytesPerComponent;
            return true;
        }
    }
    return false;
}

std::string FormatPlacementFailureReason(const ShaderProperty& prop, bool hasSurfaceDeclarations,
                                         uint32_t firstFreeLane, uint32_t availableLanes,
                                         uint32_t availableFloats, uint32_t floatsRequested)
{
    if (hasSurfaceDeclarations)
    {
        return floatsRequested > availableFloats
                   ? "the declared properties need more than the " + std::to_string(availableFloats) +
                         " floats the material parameter block holds (" + std::to_string(floatsRequested) +
                         " requested so far)"
                   : "the block still has floats free (" + std::to_string(floatsRequested) + " of " +
                         std::to_string(availableFloats) + " requested) but no lane placement is left for a " +
                         prop.GlslType() + " — a vec4 or vec3 must start a lane and a vec2 needs an "
                         "aligned pair; reorder declarations (wider types first) or drop one";
    }
    const uint32_t fullBlockFloats = kMaterialParamLaneCount * kComponentsPerLane;
    return floatsRequested > availableFloats
               ? "the vertex modifier's declared properties need more than the " + std::to_string(availableFloats) +
                     " floats available after the " + std::to_string(firstFreeLane) +
                     " reserved legacy surface lanes (" + std::to_string(floatsRequested) +
                     " requested so far); declare the surface's properties with // @property to use all " +
                     std::to_string(fullBlockFloats) + " floats"
               : "the " + std::to_string(availableLanes) + " lanes after the " + std::to_string(firstFreeLane) +
                     " reserved legacy surface lanes still have floats free (" + std::to_string(floatsRequested) +
                     " of " + std::to_string(availableFloats) + " requested) but no lane placement is left for a " +
                     prop.GlslType() + " — a vec4 or vec3 must start a lane and a vec2 needs an aligned pair; "
                     "reorder declarations (wider types first), drop one, or declare the surface's properties "
                     "with // @property";
}

} // namespace

const char* ShaderPropertyTypeName(ShaderPropertyType type)
{
    switch (type)
    {
    case ShaderPropertyType::Float: return "float";
    case ShaderPropertyType::Vec2: return "vec2";
    case ShaderPropertyType::Vec3: return "vec3";
    case ShaderPropertyType::Vec4: return "vec4";
    case ShaderPropertyType::Color: return "color";
    case ShaderPropertyType::Bool: return "bool";
    case ShaderPropertyType::Int: return "int";
    case ShaderPropertyType::Enum: return "enum";
    }
    return "?";
}

uint32_t ShaderProperty::ComponentCount() const
{
    switch (Type)
    {
    case ShaderPropertyType::Vec2: return 2;
    case ShaderPropertyType::Vec3: return 3;
    case ShaderPropertyType::Vec4: return 4;
    case ShaderPropertyType::Color: return HasAlpha ? 4 : 3;
    case ShaderPropertyType::Float:
    case ShaderPropertyType::Bool:
    case ShaderPropertyType::Int:
    case ShaderPropertyType::Enum: return 1;
    }
    return 0;
}

const char* ShaderProperty::GlslType() const
{
    switch (Type)
    {
    case ShaderPropertyType::Float: return "float";
    case ShaderPropertyType::Vec2: return "vec2";
    case ShaderPropertyType::Vec3: return "vec3";
    case ShaderPropertyType::Vec4: return "vec4";
    case ShaderPropertyType::Color: return HasAlpha ? "vec4" : "vec3";
    case ShaderPropertyType::Bool: return "bool";
    case ShaderPropertyType::Int:
    case ShaderPropertyType::Enum: return "int";
    }
    return "float";
}

std::string ShaderPropertyDiagnostic::Format(const char* severity) const
{
    return File + ":" + std::to_string(Line) + ": " + severity + ": " + Message;
}

const ShaderProperty* ShaderPropertyTable::Find(std::string_view name) const
{
    for (const ShaderProperty& p : Properties)
        if (p.Name == name)
            return &p;
    return nullptr;
}

ShaderPropertyTable ParseDeclaredProperties(const ShaderPropertySource& source)
{
    ShaderPropertyTable table{};
    Parser parser{source, table};
    for (const LineScan& scan : FindDeclarationLines(source.Text))
        parser.ParseLine(scan);
    return table;
}

ShaderPropertyTable BuildShaderPropertyTable(const std::vector<ShaderPropertySource>& sources)
{
    ShaderPropertyTable table{};
    std::vector<bool> declaredByProducer; // parallel to table.Properties

    for (const ShaderPropertySource& source : sources)
    {
        if (source.Origin == ShaderPropertyOrigin::VertexModifier)
            table.DeformationEnvelope = ParseDeformationEnvelope(source);
        ShaderPropertyTable parsed = ParseDeclaredProperties(source);
        table.Errors.insert(table.Errors.end(), parsed.Errors.begin(), parsed.Errors.end());
        const bool fromSurface = source.Origin == ShaderPropertyOrigin::Surface;
        const bool fromProducer = source.Origin != ShaderPropertyOrigin::Adapter;
        for (ShaderProperty& prop : parsed.Properties)
        {
            if (fromSurface)
                table.HasSurfaceDeclarations = true;
            auto existing = std::find_if(table.Properties.begin(), table.Properties.end(),
                                         [&prop](const ShaderProperty& candidate) { return candidate.Name == prop.Name; });
            if (existing == table.Properties.end())
            {
                table.Properties.push_back(std::move(prop));
                declaredByProducer.push_back(fromProducer);
                continue;
            }
            if (existing->Type != prop.Type || existing->HasAlpha != prop.HasAlpha)
            {
                table.Errors.push_back(
                    {prop.SourceFile, prop.SourceLine,
                     "property '" + prop.Name + "' is declared as " + existing->GlslType() + " by the " +
                         OriginName(existing->Origin) + " (" + existing->SourceFile + ":" +
                         std::to_string(existing->SourceLine) + ") but as " + prop.GlslType() +
                         " here; the two must agree"});
                continue;
            }
            // Same name, same type: one slot at the first declaration's position;
            // a surface declaration keeps ownership over a vertex modifier.
            const size_t index = static_cast<size_t>(existing - table.Properties.begin());
            if (existing->Origin != ShaderPropertyOrigin::Surface || fromSurface)
                *existing = std::move(prop);
            declaredByProducer[index] = declaredByProducer[index] || fromProducer;
        }
    }

    if (table.Rejected())
        return table;
    ValidateDeformationEnvelopeScale(table.DeformationEnvelope, table);

    std::array<std::array<bool, kComponentsPerLane>, kMaterialParamLaneCount> used{};
    const uint32_t firstFreeLane = table.HasSurfaceDeclarations ? 0u : kGenericLaneFirst;
    const uint32_t availableLanes = kMaterialParamLaneCount - firstFreeLane;
    const uint32_t availableFloats = availableLanes * kComponentsPerLane;
    uint32_t floatsRequested = 0;
    for (size_t index = 0; index < table.Properties.size(); ++index)
    {
        ShaderProperty& prop = table.Properties[index];
        if (!declaredByProducer[index])
            continue; // an adapter read no producer stores: a compile-time constant, no lane
        if (!table.HasSurfaceDeclarations)
        {
            if (const LegacyMaterialLane* fixedLane = FindLegacyMaterialLane(prop.Name);
                fixedLane && fixedLane->Lane < kGenericLaneFirst)
            {
                if (!IsFloatLaneCompatible(prop.Type) || prop.ComponentCount() != fixedLane->Components)
                {
                    table.Errors.push_back(
                        {prop.SourceFile, prop.SourceLine,
                         "property '" + prop.Name + "' collides with reserved legacy surface lane '" +
                             std::string(fixedLane->Name) + "' (" + std::to_string(fixedLane->Components) +
                             " float component(s)) on a surface without @property declarations; match its float "
                             "width, rename the property, or declare the surface's properties"});
                    continue;
                }
                prop.HasLane = true;
                prop.Lane = fixedLane->Lane;
                prop.Component = fixedLane->Component;
                prop.ByteOffset = LegacyLaneByteOffset(*fixedLane);
                prop.ByteSize = LegacyLaneByteSize(*fixedLane);
                table.LanesUsed = std::max(table.LanesUsed, prop.Lane + 1);
                continue;
            }
        }
        floatsRequested += prop.ComponentCount();
        if (!PlaceProperty(prop, used, firstFreeLane))
        {
            const std::string reason = FormatPlacementFailureReason(
                prop, table.HasSurfaceDeclarations, firstFreeLane, availableLanes, availableFloats, floatsRequested);
            table.Errors.push_back({prop.SourceFile, prop.SourceLine,
                                    "property '" + prop.Name + "' does not fit: " + reason});
            return table;
        }
        table.LanesUsed = std::max(table.LanesUsed, prop.Lane + 1);
    }
    return table;
}

int32_t FloatToInt32Clamped(float value)
{
    if (std::isnan(value))
        return 0;
    // -2^31 is exact in IEEE-754 float; +2^31 is the smallest float above INT32_MAX.
    constexpr float kMinInt32Float = -2147483648.0f;
    constexpr float kAboveMaxInt32Float = 2147483648.0f;
    if (value <= kMinInt32Float)
        return std::numeric_limits<int32_t>::min();
    if (value >= kAboveMaxInt32Float)
        return std::numeric_limits<int32_t>::max();
    return static_cast<int32_t>(std::trunc(value));
}

bool ReadDeclaredValue(const MaterialPropertyMap& properties,
                       const ShaderProperty& property, Mathematics::Vector4& out)
{
    out = Mathematics::Vector4(property.Default[0], property.Default[1], property.Default[2], property.Default[3]);
    const auto it = properties.find(property.Name);
    if (it == properties.end())
        return false;
    const MaterialValue& value = it->second;
    if (const float* asFloat = std::get_if<float>(&value))
        out[0] = *asFloat;
    else if (const int32_t* asInt = std::get_if<int32_t>(&value))
        out[0] = static_cast<float>(*asInt);
    else if (const bool* asBool = std::get_if<bool>(&value))
        out[0] = *asBool ? 1.0f : 0.0f;
    else if (const std::vector<float>* components = std::get_if<std::vector<float>>(&value))
    {
        const size_t count = std::min<size_t>(components->size(), property.ComponentCount());
        for (size_t component = 0; component < count; ++component)
            out[component] = (*components)[component];
    }
    return true;
}

int32_t CoerceDeclaredIntValue(const MaterialValue& value, float defaultFloat)
{
    if (const int32_t* authoredInt = std::get_if<int32_t>(&value))
        return *authoredInt;
    if (const bool* authoredBool = std::get_if<bool>(&value))
        return *authoredBool ? 1 : 0;
    if (const float* authoredFloat = std::get_if<float>(&value))
        return FloatToInt32Clamped(*authoredFloat);
    if (const std::vector<float>* vectorValue = std::get_if<std::vector<float>>(&value);
        vectorValue && !vectorValue->empty())
    {
        return FloatToInt32Clamped((*vectorValue)[0]);
    }
    return FloatToInt32Clamped(defaultFloat);
}

bool ReadDeclaredIntValue(const MaterialPropertyMap& properties,
                          const ShaderProperty& property, int32_t& out)
{
    const auto it = properties.find(property.Name);
    if (it == properties.end())
    {
        out = FloatToInt32Clamped(property.Default[0]);
        return false;
    }
    out = CoerceDeclaredIntValue(it->second, property.Default[0]);
    return true;
}

bool EvaluateVisibleIf(const std::string& expression, const ShaderPropertyTable& table,
                       const MaterialDocument& document)
{
    if (expression.empty())
        return true;
    std::string name = expression;
    std::string expected;
    bool negate = false;
    if (const size_t notEqualAt = expression.find("!="); notEqualAt != std::string::npos)
    {
        name = expression.substr(0, notEqualAt);
        expected = expression.substr(notEqualAt + 2);
        negate = true;
    }
    else if (const size_t equalAt = expression.find('='); equalAt != std::string::npos)
    {
        name = expression.substr(0, equalAt);
        expected = expression.substr(equalAt + 1);
    }

    std::string current;
    bool truthy = false;
    if (const ShaderProperty* property = table.Find(name))
    {
        Mathematics::Vector4 value;
        ReadDeclaredValue(document.properties, *property, value);
        truthy = value[0] != 0.0f;
        if (property->Type == ShaderPropertyType::Enum)
        {
            const int index = static_cast<int>(value[0]);
            if (index >= 0 && static_cast<size_t>(index) < property->EnumValues.size())
                current = property->EnumValues[static_cast<size_t>(index)];
        }
        else if (property->Type == ShaderPropertyType::Bool)
            current = truthy ? "true" : "false";
        else
            current = FormatFloat(value[0]);
    }
    else if (name == "alphaMode")
    {
        current = MaterialAlphaModeToString(document.alphaMode);
        truthy = true;
    }
    else if (name == "lightingModel")
    {
        current = document.lightingModel;
        truthy = true;
    }
    else
        return true;

    if (expected.empty())
        return truthy;
    const bool equal = EqualsIgnoreCase(current, expected);
    return negate ? !equal : equal;
}

} // namespace GameEngine::Rendering
