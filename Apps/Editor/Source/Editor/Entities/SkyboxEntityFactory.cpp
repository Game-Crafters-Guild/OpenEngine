#include "Editor/Entities/SkyboxEntityFactory.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Polyhaven/PolyhavenDownloadManager.h"
#include "Assets/Polyhaven/PolyhavenService.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "EditorChangeNotifications.h"
#include "EditorContext.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <cstring>
#include <string>

namespace GameEngine::Editor
{
namespace
{
// The resolution fetched first when the preferred one is not on disk: small
// enough to arrive quickly and bind as a preview.
constexpr std::string_view kPreviewHdriResolution = "1k";

ECS::EntityHandle MakeSkyEntity(ECS::World& world, const std::string& name)
{
    Components::Transform transform{};
    transform.SetIdentity();
    return MakeSceneEntity(world, name, transform);
}

// A Skybox with no HDRI bound yet, waiting for a Polyhaven download.
ECS::EntityHandle CreatePendingHDRISkybox(ECS::World& world,
                                          std::string_view displayName,
                                          std::string_view sourceSlug,
                                          std::string_view resolution)
{
    const ECS::EntityHandle skyEntity =
        MakeSkyEntity(world, displayName.empty() ? std::string("Skybox") : "Skybox - " + std::string(displayName));
    if (!skyEntity.IsValid())
        return {};

    Components::Skybox sky{};
    sky.HDRIIntensity = 1.0f;
    sky.RotationDegrees = 0.0f;
    std::strncpy(sky.SourceSlug, std::string(sourceSlug).c_str(), sizeof(sky.SourceSlug) - 1);
    std::strncpy(sky.Resolution,
                 std::string(resolution.empty() ? kPreviewHdriResolution : resolution).c_str(),
                 sizeof(sky.Resolution) - 1);
    world.AddComponentImmediate(skyEntity, sky);

    return skyEntity;
}
} // namespace

bool IsHdriPath(const std::filesystem::path& path)
{
    const std::string ext = LowerCaseExtension(path);
    return ext == ".hdr";
}

ECS::EntityHandle CreateSkyboxEntityFromHdri(ECS::World& world,
                                             AssetManager& assets,
                                             const std::filesystem::path& hdriPath,
                                             std::string_view sourceSlug,
                                             std::string_view resolution)
{
    if (hdriPath.empty())
        return {};

    const GUID guid = assets.ResolveAssetGuid(hdriPath);
    if (guid.IsNull())
        return {};

    const ECS::EntityHandle skyEntity = MakeSkyEntity(world, "Skybox - " + PathToUtf8(hdriPath.stem()));
    if (!skyEntity.IsValid())
        return {};

    Components::Skybox sky{};
    sky.HDRIIntensity = 1.0f;
    sky.RotationDegrees = 0.0f;

    // HDRIPath is persisted into the scene, so it must be project-relative.
    std::string pathString = assets.GetRegistry().GetPathInSource(hdriPath);
    if (pathString.empty())
        pathString = PathToUtf8(hdriPath);

    const std::string guidString = guid.ToString();
    std::memset(sky.HDRIAssetGuid, 0, sizeof(sky.HDRIAssetGuid));
    std::memset(sky.HDRIPath, 0, sizeof(sky.HDRIPath));
    std::memset(sky.SourceSlug, 0, sizeof(sky.SourceSlug));
    std::memset(sky.Resolution, 0, sizeof(sky.Resolution));
    std::strncpy(sky.HDRIAssetGuid, guidString.c_str(), sizeof(sky.HDRIAssetGuid) - 1);
    std::strncpy(sky.HDRIPath, pathString.c_str(), sizeof(sky.HDRIPath) - 1);
    std::strncpy(sky.SourceSlug, std::string(sourceSlug).c_str(), sizeof(sky.SourceSlug) - 1);
    std::strncpy(sky.Resolution,
                 std::string(resolution.empty() ? kPreviewHdriResolution : resolution).c_str(),
                 sizeof(sky.Resolution) - 1);
    world.AddComponentImmediate(skyEntity, sky);

    return skyEntity;
}

ECS::EntityHandle CreateSkyboxEntityFromPolyhavenHdri(ECS::World& world,
                                                      const EditorContext& context,
                                                      std::string_view slug,
                                                      std::string_view displayName,
                                                      EditorChangeNotifications* notifications)
{
    if (slug.empty())
        return {};

    const std::string slugString(slug);
    const std::string preview(kPreviewHdriResolution);
    const std::string preferred = PolyhavenService::GetPreferredHDRIResolution();
    PolyhavenDownloadManager* downloads = context.DownloadManager;

    std::filesystem::path mainFilePath =
        PolyhavenService::FindOrMoveDownloadedHDRI(slugString, context.AssetsRoot, preferred);
    const bool preferredOnDisk = !mainFilePath.empty();
    std::string initialResolution = preferred;
    if (!preferredOnDisk && preferred != preview)
    {
        mainFilePath = PolyhavenService::FindOrMoveDownloadedHDRI(slugString, context.AssetsRoot, preview);
        if (!mainFilePath.empty())
            initialResolution = preview;
    }

    if (!mainFilePath.empty() && context.Assets)
    {
        const ECS::EntityHandle skyEntity = CreateSkyboxEntityFromHdri(world, *context.Assets, mainFilePath,
                                                                       slug, initialResolution);
        if (skyEntity.IsValid() && !preferredOnDisk && downloads)
        {
            downloads->AssignHDRIToSkyboxOnComplete(slugString, preferred, skyEntity, notifications);
            downloads->StartHDRIDownload(slugString, preferred, context.AssetsRoot);
        }
        return skyEntity;
    }

    const ECS::EntityHandle pendingSkybox = CreatePendingHDRISkybox(
        world, displayName.empty() ? slug : displayName, slug, preferred);
    if (pendingSkybox.IsValid() && downloads)
    {
        if (preferred != preview)
        {
            downloads->AssignHDRIToSkyboxOnComplete(slugString, preview, pendingSkybox, notifications,
                                                    /*previewFallback*/ true);
            downloads->StartHDRIDownload(slugString, preview, context.AssetsRoot);
        }
        downloads->AssignHDRIToSkyboxOnComplete(slugString, preferred, pendingSkybox, notifications);
        downloads->StartHDRIDownload(slugString, preferred, context.AssetsRoot);
    }
    Logger::Log::Info("CreateSkyboxEntityFromPolyhavenHdri: created pending skybox for Polyhaven HDRI '{}'", slugString);
    return pendingSkybox;
}

} // namespace GameEngine::Editor
