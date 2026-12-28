#include "Scene/SubsceneChanges/SubsceneChangeNotice.h"

#include "Editor/Registries/EditorSceneCommands.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "SceneView/SceneViewNoticeOverlay.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/SceneSubsceneInstance.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <format>
#include <functional>
#include <string>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

constexpr const char* kOpenSceneTooltip =
    "Open the scene of this object. The editor first asks about the changes that are not saved.";

// The scene file of `subscene`, in the order of the scene loader: the GUID finds a file that moved, and the path is for
// a line without a GUID.
std::filesystem::path SceneFileOf(const Components::SceneSubsceneInstance& subscene)
{
    const AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    AssetMetadata metadata{};
    if (const GUID guid(std::string(subscene.SourceGuid()));
        assets && !guid.IsNull() && assets->GetRegistry().TryGetAssetMetadata(guid, metadata) && !metadata.Path.empty())
        return metadata.Path;
    const std::filesystem::path authored =
        PathFromUtf8IfValid(subscene.SourcePath()).value_or(std::filesystem::path{});
    if (!assets || authored.empty() || authored.is_absolute())
        return authored;
    return AssetPath(assets->ResolveAssetPath(authored)).WithNameOnDisk();
}

// The text and the button that the notice and the banner share.
struct SubsceneChangeMessage
{
    std::string Text;
    std::string ButtonLabel;
    std::function<void()> OpenScene;
};

SubsceneChangeMessage MessageFor(const Components::SceneSubsceneInstance& subscene)
{
    std::filesystem::path file = SceneFileOf(subscene);
    const std::string scene = PathToUtf8(file.filename());
    return {.Text = std::format("This object is part of another scene, {0}. A save of the open scene does not keep a "
                                "change of it. Make it in {0} instead.",
                                scene),
            .ButtonLabel = "Open " + scene,
            .OpenScene = [file = std::move(file)] { EditorSceneCommands::Get().OpenScene(file); }};
}

} // namespace

void ShowSubsceneChangeNotice(const ECS::World& world, ECS::EntityHandle subscene)
{
    const auto* instance = world.GetComponent<Components::SceneSubsceneInstance>(subscene);
    if (!instance)
        return;
    SubsceneChangeMessage message = MessageFor(*instance);
    ShowSceneViewNoticeWithAction(std::move(message.Text), std::move(message.ButtonLabel), kOpenSceneTooltip,
                                  std::move(message.OpenScene));
}

void AddSubsceneChangeBanner(const InspectorContext& context)
{
    if (!context.World || !context.Parent)
        return;
    const auto* instance = context.World->GetComponent<Components::SceneSubsceneInstance>(
        Scene::FindSubsceneOf(*context.World, context.Entity));
    if (!instance)
        return;
    SubsceneChangeMessage message = MessageFor(*instance);
    InspectorUI::AddNotice(context.Parent, message.Text, EditorUI::InspectorNotice::Kind::Information)
        ->SetAction(message.ButtonLabel, kOpenSceneTooltip, std::move(message.OpenScene));
}

} // namespace GameEngine::Editor
