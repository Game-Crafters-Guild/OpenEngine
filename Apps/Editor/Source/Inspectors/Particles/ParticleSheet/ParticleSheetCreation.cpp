#include "Inspectors/Particles/ParticleSheet/ParticleSheetRegistration.h"

#include "Assets/AssetCreation.h"
#include "Assets/AssetManager.h"
#include "Assets/TextureAlphaProbe.h"
#include "AssetCore/AssetTypes.h"
#include "Core/Engine.h"
#include "Editor/Registries/EditorMenuRegistry.h"
#include "Logger/Logger.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDetection.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UI/EditorIcons.h"

#include <algorithm>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ParticleInspectors
{
namespace
{
using Editor::EditorMenuItemOutcome;

// The item's name in messages: its path without the submenu.
constexpr std::string_view kCreateItemName =
    kCreateParticleSheetItemPath.substr(kCreateParticleSheetItemPath.rfind('/') + 1);
constexpr const char* kFallbackSheetName = "NewParticleSheet";

bool IsTexturePath(const std::filesystem::path& path)
{
    return path.has_extension() && GetAssetTypeFromExtension(LowerCaseExtension(path)) == AssetType::Texture;
}

bool AreSheetTextures(std::span<const std::filesystem::path> files)
{
    if (files.size() != 2 && files.size() != 3)
        return false;
    for (const std::filesystem::path& file : files)
        if (!IsTexturePath(file))
            return false;
    return true;
}

// The stem the textures share, without a cut character or separators at its ends ("Smoke" of "Smoke_RTBA" and
// "Smoke_LBFE"), or the fallback name when they share none.
std::string SheetBaseName(std::span<const std::filesystem::path> files)
{
    std::string shared = PathToUtf8(files.front().stem());
    for (const std::filesystem::path& file : files.subspan(1))
    {
        const std::string stem = PathToUtf8(file.stem());
        const auto differ = std::ranges::mismatch(shared, stem);
        shared.resize(static_cast<size_t>(differ.in1 - shared.begin()));
    }
    while (!shared.empty() && !IsValidUtf8(shared))
        shared.pop_back();
    const std::string_view trimmed = TrimAnyOfView(shared, "_-. ");
    return trimmed.empty() ? kFallbackSheetName : std::string(trimmed);
}

// Sets `reference` to the GUID of `file`. Logs the file and the fix when the asset database gives it none.
bool SetTextureReference(AssetManager& assets, const std::filesystem::path& file, std::string& reference)
{
    const GUID guid = assets.ResolveAssetGuid(file);
    if (guid.IsNull())
    {
        Logger::Log::Error("{}: the asset database gives \"{}\" no GUID; check that it is a texture of the project, "
                           "and create the sheet again",
                           kCreateItemName, PathToUtf8(file));
        return false;
    }
    reference = guid.ToString();
    return true;
}

EditorMenuItemOutcome CreateSheetFromTextures(std::span<const std::filesystem::path> files,
                                              Editor::UndoRedoService* undo)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return EditorMenuItemOutcome::CreateFailed();
    std::vector<Particles::ParticleSheetTextureEvidence> evidence;
    for (const std::filesystem::path& file : files)
        evidence.push_back({PathToUtf8(file.filename()),
                            ProbeTextureFileAlpha(file) != TextureAlphaContent::NoAlphaSource});
    const Particles::ParticleSheetTextureDetection detection = Particles::DetectParticleSheetTextures(evidence);
    if (detection.LightMapA < 0 || detection.LightMapB < 0)
    {
        Logger::Log::Error("{}: {}", kCreateItemName, detection.Packing.Explanation);
        return EditorMenuItemOutcome::CreateFailed();
    }
    Particles::ParticleSheetDocument document;
    Particles::ParticleSheetImported& imported = document.Imported;
    if (!SetTextureReference(*assets, files[static_cast<size_t>(detection.LightMapA)], imported.LightMapA) ||
        !SetTextureReference(*assets, files[static_cast<size_t>(detection.LightMapB)], imported.LightMapB) ||
        (detection.Color >= 0 &&
         !SetTextureReference(*assets, files[static_cast<size_t>(detection.Color)], imported.Color)))
        return EditorMenuItemOutcome::CreateFailed();
    if (detection.Packing.Packing)
        imported.Packing = *detection.Packing.Packing;
    else
        Logger::Log::Warning("{}: {}. The sheet takes {} until you pick its Light Map Channels.", kCreateItemName,
                             detection.Packing.Explanation, Particles::ParticleSheetPackingLabel(imported.Packing));
    const std::string text = Particles::SerializeParticleSheet(document);
    return EditorMenuItemOutcome::Created(
        Editor::CreateAssetFile(files.front().parent_path(), SheetBaseName(files),
                                std::string(Particles::kParticleSheetExtension),
                                [&text](const std::string&) { return text; }, "Create Particle Sheet", undo, assets)
            .path);
}
} // namespace

void RegisterParticleSheetCreation()
{
    Editor::EditorMenuRegistry::Get().RegisterAssetMenuItem(
        {std::string(kCreateParticleSheetItemPath), 0, EditorIcons::kSparkles, &AreSheetTextures,
         &CreateSheetFromTextures});
}

} // namespace GameEngine::ParticleInspectors
