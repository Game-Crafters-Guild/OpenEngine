#pragma once

#include "AssetCore/Asset.h"
#include "Graph/GraphModel.h"
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace GameEngine {

/**
 * Asset type for .graph files (node-based game logic or material graphs).
 * Loads/serializes Graph::Model from/to JSON.
 */
class GraphAsset : public Asset {
public:
    GraphAsset(const GUID& guid, const std::filesystem::path& path);

    bool Load() override;
    bool LoadFromData(std::span<const uint8> data) override;
    void Unload() override;

    const Graph::Model& GetModel() const { return m_Model; }
    Graph::Model& GetModelMutable() { return m_Model; }

private:
    Graph::Model m_Model;
};

/** Shader-graph .glsl text for a material-kind model: `@sg-*` tags, the authoring
 *  JSON fence, and the compiled `EvaluateSurface` body. The body is empty when the
 *  model does not compile; the tags and fence still round-trip. */
std::string SerializeMaterialGraphGlsl(const Graph::Model& model, const std::string& graphName);

/** Save the graph model to `path`: JSON, or for a material model a `.glsl` with tags, fence and body. A new file
 *  takes the place of the old one, so a write that fails keeps the old file whole. Returns the text that the file has
 *  now; empty when the write fails, and `reason` (when not null) then gets the reason of
 *  FileSystem::ReplaceFileContents. */
std::optional<std::string> SaveGraphToPath(const Graph::Model& model, const std::filesystem::path& path,
                                           std::string* reason = nullptr);

} // namespace GameEngine
