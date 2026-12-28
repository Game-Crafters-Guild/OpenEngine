#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"

#include "Assets/AssetManager.h"
#include "Assets/Parsers/ParserExtractionHelpers.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h"
#include "Types/PathUtils.h"

#include <string_view>
#include <utility>

namespace GameEngine::Particles
{
namespace
{
// The GUID a sheet's texture reference names: the GUID it holds, or the asset at the path it holds.
GUID ResolveTexture(AssetManager& assets, const std::string& reference)
{
    if (reference.empty())
        return GUID::Null();
    if (ParserExtraction::LooksLikeGuid(reference))
        return GUID(reference);
    return assets.ResolveAssetGuid(ParserExtraction::NormalizeAuthoredPath(reference));
}
} // namespace

ParticleSheetAsset::ParticleSheetAsset(const GUID& guid, const std::filesystem::path& path)
    : Asset(guid, AssetType::ParticleSheet, path)
{
}

bool ParticleSheetAsset::Load()
{
    ByteBuffer bytes;
    if (!ReadFileBytesShared(GetPath(), bytes))
    {
        m_Error = "the file cannot be read";
        SetState(AssetState::Failed);
        return false;
    }
    return LoadFromData(bytes);
}

bool ParticleSheetAsset::LoadFromData(std::span<const uint8> data)
{
    // A first load that fails holds no document; only a reload keeps the last valid one.
    m_Document.reset();
    const bool loaded = Adopt(data);
    SetState(loaded ? AssetState::Loaded : AssetState::Failed);
    return loaded;
}

void ParticleSheetAsset::Unload()
{
    m_Document.reset();
    m_Error.clear();
    SetState(AssetState::Unloaded);
}

bool ParticleSheetAsset::ReloadFromData(std::span<const uint8> data)
{
    // A refused file keeps the last valid document; the asset stays loaded.
    if (!Adopt(data))
        return false;
    // A load that failed before left the state Failed.
    SetState(AssetState::Loaded);
    return true;
}

ParticleSheet ParticleSheetAsset::Resolve(AssetManager& assets) const
{
    ParticleSheet sheet;
    if (!m_Document)
        return sheet;
    const ParticleSheetImported& imported = m_Document->Imported;
    sheet.Color = ResolveTexture(assets, imported.Color);
    sheet.LightMapA = ResolveTexture(assets, imported.LightMapA);
    sheet.LightMapB = ResolveTexture(assets, imported.LightMapB);
    sheet.Packing = imported.Packing;
    sheet.Columns = imported.Columns;
    sheet.Rows = imported.Rows;
    sheet.FrameCount = imported.FrameCount;
    sheet.Contrast = m_Document->Contrast;
    return sheet;
}

bool ParticleSheetAsset::Adopt(std::span<const uint8> bytes)
{
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    ParticleSheetDocument document;
    std::string error;
    if (!ParseParticleSheet(text, document, error))
    {
        m_Error = std::move(error);
        Logger::Log::Error("{} '{}' is not loaded: {}", kParticleSheetName, PathToUtf8(GetPath()), m_Error);
        return false;
    }
    m_Document = std::make_shared<const ParticleSheetDocument>(std::move(document));
    m_Error.clear();
    KeepSourceContent(text);
    ++m_Revision;
    return true;
}

} // namespace GameEngine::Particles
