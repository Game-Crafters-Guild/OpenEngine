#include "Assets/Parsers/LensFlareParsers.h"
#include "Assets/Parsers/ParserExtractionHelpers.h"

#include "AssetCore/DepEdge.h"
#include "AssetCore/GUID.h"

#include <nlohmann/json.hpp>

#include <string>

namespace GameEngine {

namespace {

// Emit a single GUID-or-path reference edge; drops empty refs.
void EmitRefEdge(DepEdgeSink& sink, const GUID& referrer, std::string fieldLocator,
                 const std::string& rawValue)
{
    if (rawValue.empty())
        return;

    DepEdge edge;
    edge.Referrer = referrer;
    edge.Kind = DepEdgeKind::Other;
    edge.FieldLocator = std::move(fieldLocator);

    if (ParserExtraction::LooksLikeGuid(rawValue))
        edge.Target = GUID(rawValue.c_str());
    else
        edge.TargetPath = ParserExtraction::NormalizeAuthoredPath(rawValue);

    if (!IsValidDepEdge(edge))
        return;

    sink.Emit(std::move(edge));
}

// The string `field` of the JSON object in the file at `path`, or empty. A file that does not parse gives the
// sink the parser's error.
std::string ReadJsonStringField(const std::filesystem::path& path, const char* field, DepEdgeSink& sink)
{
    nlohmann::json doc;
    try
    {
        doc = nlohmann::json::parse(ParserExtraction::ReadFileBody(path));
    }
    catch (const nlohmann::json::exception& e)
    {
        sink.ReportParseError(e.what());
        return {};
    }
    if (!doc.is_object())
    {
        sink.ReportParseError("the file holds no JSON object");
        return {};
    }
    const auto value = doc.find(field);
    if (value == doc.end())
        return {};
    if (!value->is_string())
    {
        sink.ReportParseError(std::string("the field \"") + field + "\" is not a string");
        return {};
    }
    return value->get<std::string>();
}

} // namespace

bool FlareAtlasParser::ExtractDependencies(const GUID& referrer, const AssetMetadata& metadata,
                                           DepEdgeSink& sink) const
{
    EmitRefEdge(sink, referrer, "texture", ReadJsonStringField(metadata.Path, "texture", sink));
    return true;
}

bool LensFlareDefinitionParser::ExtractDependencies(const GUID& referrer, const AssetMetadata& metadata,
                                                    DepEdgeSink& sink) const
{
    EmitRefEdge(sink, referrer, "atlas", ReadJsonStringField(metadata.Path, "atlas", sink));
    return true;
}

} // namespace GameEngine
