#include "Particles/Assets/ParticleSheet/ParticleSheetParser.h"

#include "Assets/Parsers/ParserExtractionHelpers.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h"

#include <memory>

namespace GameEngine::Particles
{

std::vector<std::string> ParticleSheetParser::GetSupportedExtensions() const
{
    return {std::string(kParticleSheetExtension)};
}

AssetParseResult ParticleSheetParser::Parse(const AssetMetadata& metadata, AssetManager&)
{
    return AssetParseResult(std::make_shared<ParticleSheetAsset>(metadata.Guid, metadata.Path));
}

bool ParticleSheetParser::ExtractDependencies(const GUID& referrer, const AssetMetadata& metadata,
                                              DepEdgeSink& sink) const
{
    ParticleSheetDocument document;
    std::string error;
    if (!ParseParticleSheet(ParserExtraction::ReadFileBody(metadata.Path), document, error))
    {
        sink.ReportParseError(std::move(error));
        return true;
    }
    using ParserExtraction::EmitReferenceEdge;
    EmitReferenceEdge(sink, referrer, DepEdgeKind::Other, "imported.color", document.Imported.Color);
    EmitReferenceEdge(sink, referrer, DepEdgeKind::Other, "imported.lightMapA", document.Imported.LightMapA);
    EmitReferenceEdge(sink, referrer, DepEdgeKind::Other, "imported.lightMapB", document.Imported.LightMapB);
    return true;
}

} // namespace GameEngine::Particles
