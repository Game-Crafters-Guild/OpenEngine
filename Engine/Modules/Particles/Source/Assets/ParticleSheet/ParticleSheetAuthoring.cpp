#include "Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h"

#include "Core/EngineVersion.h"
#include "Serialization/JsonRead.h"

#include <algorithm>
#include <array>
#include <format>
#include <optional>

#include <nlohmann/json.hpp>

namespace GameEngine::Particles
{
namespace
{
constexpr int kAuthoringIndent = 2;

constexpr std::array<ParticleSheetPacking, 3> kPackings = {
    ParticleSheetPacking::SignedAxes,
    ParticleSheetPacking::RightTopBackRgba,
    ParticleSheetPacking::TopLeftRightBottomBackFront,
};
constexpr std::string_view kImportedSourceName = "Imported";
constexpr std::array<std::string_view, 4> kDocumentKeys = {"source", "engineVersion", "contrast", "imported"};
constexpr std::array<std::string_view, 7> kImportedKeys = {"color",   "lightMapA", "lightMapB", "packing",
                                                           "columns", "rows",      "frameCount"};

std::optional<ParticleSheetPacking> PackingFromName(std::string_view name)
{
    for (const ParticleSheetPacking packing : kPackings)
        if (ParticleSheetPackingName(packing) == name)
            return packing;
    return std::nullopt;
}

std::string PackingNames()
{
    return std::format("{}, {} or {}", ParticleSheetPackingName(kPackings[0]), ParticleSheetPackingName(kPackings[1]),
                       ParticleSheetPackingName(kPackings[2]));
}

// The first key of `object` that `known` does not list, or empty.
template <size_t N>
std::string FirstUnknownKey(const nlohmann::json& object, const std::array<std::string_view, N>& known)
{
    for (const auto& [key, value] : object.items())
        if (std::ranges::find(known, key) == known.end())
            return key;
    return {};
}

// Why a document of a source this engine does not know is refused, and what to do: an older engine
// never reads a newer source as another one.
std::string UnknownSourceRefusal(std::string_view source, std::string_view writtenBy)
{
    const std::string needs = writtenBy.empty() ? std::string("a newer engine")
                                                : std::format("engine {} or newer", writtenBy);
    return std::format("its source {} is not known to engine {}; open the file with {}",
                       Serialization::Quoted(source), kEngineVersion, needs);
}

bool ReadGrid(Serialization::JsonFieldReader& reader, const nlohmann::json& imported, ParticleSheetImported& output,
              std::string& error)
{
    reader.Read(imported, "columns", output.Columns);
    reader.Read(imported, "rows", output.Rows);
    reader.Read(imported, "frameCount", output.FrameCount);
    if (reader.Refused())
        return false;
    for (const auto& [name, value] : {std::pair{"columns", output.Columns}, std::pair{"rows", output.Rows}})
    {
        if (value < 1u || value > kMaxParticleSheetGridCells)
        {
            error = std::format("\"imported.{}\" is {}; write a whole number from 1 to {}", name, value, kMaxParticleSheetGridCells);
            return false;
        }
    }
    return true;
}

bool ReadImported(const nlohmann::json& imported, ParticleSheetImported& output, std::string& error)
{
    if (!imported.is_object())
    {
        error = "\"imported\" is not an object; write it as an object of the textures, the packing and the grid";
        return false;
    }
    if (const std::string unknown = FirstUnknownKey(imported, kImportedKeys); !unknown.empty())
    {
        error = std::format("\"imported\" has the unknown key {}; delete it or correct its spelling",
                            Serialization::Quoted(unknown));
        return false;
    }
    Serialization::JsonFieldReader reader;
    reader.SetContext("imported.");
    reader.Read(imported, "color", output.Color);
    reader.Read(imported, "lightMapA", output.LightMapA);
    reader.Read(imported, "lightMapB", output.LightMapB);
    std::string packing;
    reader.Read(imported, "packing", packing);
    if (!ReadGrid(reader, imported, output, error))
    {
        if (error.empty())
            error = reader.Refusal();
        return false;
    }
    for (const auto& [name, value] : {std::pair{"lightMapA", &output.LightMapA}, std::pair{"lightMapB", &output.LightMapB}})
    {
        if (value->empty())
        {
            error = std::format("\"imported.{}\" is missing; name the light map by its asset path or GUID", name);
            return false;
        }
    }
    const std::optional<ParticleSheetPacking> parsed = PackingFromName(packing);
    if (!parsed)
    {
        error = packing.empty() ? std::format("\"imported.packing\" is missing; write {}", PackingNames())
                                : std::format("\"imported.packing\" is {}; write {}", Serialization::Quoted(packing),
                                              PackingNames());
        return false;
    }
    output.Packing = *parsed;
    return true;
}
} // namespace

std::string_view ParticleSheetPackingName(ParticleSheetPacking packing)
{
    switch (packing)
    {
    case ParticleSheetPacking::SignedAxes:
        return "SignedAxes";
    case ParticleSheetPacking::RightTopBackRgba:
        return "RightTopBackRgba";
    case ParticleSheetPacking::TopLeftRightBottomBackFront:
        return "TopLeftRightBottomBackFront";
    }
    return "SignedAxes";
}

std::string_view ParticleSheetPackingLabel(ParticleSheetPacking packing)
{
    switch (packing)
    {
    case ParticleSheetPacking::SignedAxes:
        return "Signed Axes";
    case ParticleSheetPacking::RightTopBackRgba:
        return "Right Top Back RGBA";
    case ParticleSheetPacking::TopLeftRightBottomBackFront:
        return "Top Left Right / Bottom Back Front";
    }
    return "Signed Axes";
}

bool ParseParticleSheet(std::string_view text, ParticleSheetDocument& output, std::string& error)
{
    nlohmann::json json;
    std::string parseError;
    if (!Serialization::ParseJson(text, json, parseError))
    {
        error = std::format("it is not JSON ({}); fix the text at that place", parseError);
        return false;
    }
    if (!json.is_object())
    {
        error = "its JSON is not an object; write it as an object with \"source\" and the source's section";
        return false;
    }
    ParticleSheetDocument document;
    Serialization::JsonFieldReader reader;
    std::string source;
    reader.Read(json, "source", source);
    reader.Read(json, "engineVersion", document.EngineVersion);
    reader.Read(json, "contrast", document.Contrast);
    if (reader.Refused())
    {
        error = reader.Refusal();
        return false;
    }
    if (source.empty())
    {
        error = std::format("\"source\" is missing; write \"{}\"", kImportedSourceName);
        return false;
    }
    // The source decides which keys belong, so it is read before any key is called unknown.
    if (source != kImportedSourceName)
    {
        error = UnknownSourceRefusal(source, document.EngineVersion);
        return false;
    }
    if (const std::string unknown = FirstUnknownKey(json, kDocumentKeys); !unknown.empty())
    {
        error = std::format("it has the unknown key {}; delete it or correct its spelling", Serialization::Quoted(unknown));
        return false;
    }
    if (!(document.Contrast >= 0.0f))
    {
        error = std::format("\"contrast\" is {}; write 0 or more (1 keeps the light maps as made)", document.Contrast);
        return false;
    }
    const auto imported = json.find("imported");
    if (imported == json.end())
    {
        error = "\"imported\" is missing; write the light maps, the packing and the grid there";
        return false;
    }
    if (!ReadImported(*imported, document.Imported, error))
        return false;
    output = std::move(document);
    return true;
}

std::string SerializeParticleSheet(const ParticleSheetDocument& document)
{
    nlohmann::ordered_json imported;
    if (!document.Imported.Color.empty())
        imported["color"] = document.Imported.Color;
    imported["lightMapA"] = document.Imported.LightMapA;
    imported["lightMapB"] = document.Imported.LightMapB;
    imported["packing"] = std::string(ParticleSheetPackingName(document.Imported.Packing));
    imported["columns"] = document.Imported.Columns;
    imported["rows"] = document.Imported.Rows;
    imported["frameCount"] = document.Imported.FrameCount;
    nlohmann::ordered_json json;
    json["source"] = std::string(kImportedSourceName);
    json["engineVersion"] = kEngineVersion;
    json["contrast"] = document.Contrast;
    json["imported"] = std::move(imported);
    return json.dump(kAuthoringIndent) + "\n";
}

} // namespace GameEngine::Particles
