#include "Inspectors/ComponentClipboard/PastedGround.h"

#include "Components/Terrain/Terrain.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/ScenePayloadRoot.h"
#include "Terrain/GroundFile.h"
#include "Terrain/TerrainBrush/TerrainStrokeSaving.h"
#include "Terrain/TerrainZonePayloadSaver.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "UndoRedo/History/HistoryWorldRef.h"
#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <filesystem>
#include <memory>

namespace GameEngine::Editor
{
namespace
{
bool IsNamedInWorld(ECS::World& world, const GUID& ground, const std::filesystem::path& file)
{
    bool isNamed = false;
    world.Query<ECS::Read<Components::Terrain>>().IncludeDisabled().Each(
        [&](const Components::Terrain& terrain)
        { isNamed = isNamed || NamesGround(terrain.HeightLayerGuid.ToGuid(), ground, file); });
    TerrainECS::ForEachZoneKind([&]<typename TZone>()
    {
        world.Query<ECS::Read<TZone>>().IncludeDisabled().Each(
            [&](const TZone& zone) { isNamed = isNamed || NamesGround(zone.PayloadRef.ToGuid(), ground, file); });
    });
    return isNamed;
}

bool IsFileOfOpenScene(const std::filesystem::path& file, const SceneDocumentManager* document)
{
    return document && document->GetScenePath() &&
           ScenePayloadRoot(*document->GetScenePath(), document->GetScenePath(), {}).IsInZonesFolder(file);
}

// The ground that the modifier `typeId` of `entity` names; null when it names none.
GUID GroundOf(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId)
{
    GUID ground;
    TerrainECS::ForEachZoneKind([&]<typename TZone>()
    {
        if (typeId != ECS::GetComponentTypeId<TZone>())
            return;
        if (const auto* zone = world.GetComponent<TZone>(entity))
            ground = zone->PayloadRef.ToGuid();
    });
    return ground;
}

// Its undo runs while the pasted modifiers are still there. So it marks the ground that they name now: a save can have
// given that ground another GUID after the paste.
class MarkGroundLeftByUndoCommand final : public IEditorCommand
{
public:
    MarkGroundLeftByUndoCommand(ECS::World& world, ECS::EntityHandle entity,
                                std::vector<ECS::ComponentTypeId> modifiers)
        : m_World(&world), m_Entity(entity), m_Modifiers(std::move(modifiers))
    {
    }

    const char* GetName() const override { return "Mark Pasted Ground"; }
    const char* GetTypeName() const override { return "MarkGroundLeftByUndoCommand"; }
    void Do() override {}
    void Undo() override { (void)TryUndo(); }
    // The marks are no data of the scene, so the command of the components decides what the replay was.
    ReplayResult TryUndo() override
    {
        const ECS::World* world = m_World.Resolve();
        TerrainECS::TerrainService* service = TerrainECS::TerrainService::TryGet();
        if (world && service && world->IsValid(m_Entity))
            for (const ECS::ComponentTypeId modifier : m_Modifiers)
                service->MarkZonePayloadLeftByUndo(GroundOf(*world, m_Entity, modifier));
        return ReplayResult::PassedOver;
    }
    ReplayResult TryRedo() override { return ReplayResult::PassedOver; }

private:
    HistoryWorldRef m_World;
    ECS::EntityHandle m_Entity;
    std::vector<ECS::ComponentTypeId> m_Modifiers;
};
} // namespace

void PastedGround::AddLeftOut(ECS::ComponentTypeId typeId, const GUID& file, AssetType type, bool isAdded)
{
    if (type != AssetType::TerrainZoneData && type != AssetType::TerrainHeightLayer)
        return;
    if (isAdded)
        m_ToPlace.emplace_back(typeId, file);
    else
        m_IsLeftOut = true;
}

void PastedGround::Place(ECS::World& world, ECS::EntityHandle entity, const SceneDocumentManager* document)
{
    if (m_ToPlace.empty())
        return;
    // No save writes a component of a subscene, so none would write or name the ground.
    if (!SceneTools::SaveKeepsStroke(world, entity, GUID::Null()))
    {
        m_IsLeftOut = true;
        return;
    }
    TerrainECS::TerrainService* service = TerrainECS::TerrainService::TryGet();
    for (const auto& [typeId, pasted] : m_ToPlace)
    {
        const bool isPlanet = typeId == ECS::GetComponentTypeId<Components::Terrain>();
        const GUID ground = document ? document->ResolveReplacedZonePayload(pasted) : pasted;
        const std::filesystem::path file = GroundFileOf(ground);
        const TerrainECS::TerrainZonePayload* held = service ? service->GetZonePayload(ground) : nullptr;
        const bool isOfOpenScene = file.empty() ? held != nullptr : IsFileOfOpenScene(file, document);
        // A prefab can name this ground too. The first stroke on the object, or the save of it, makes a copy then.
        if (isOfOpenScene && !IsNamedInWorld(world, ground, file))
        {
            // An undo of the paste gives the ground back the state that it had before.
            if (held && held->LeftByUndo)
                m_LeftByUndo.push_back(typeId);
            SetPayloadReference(world, entity, typeId, ground);
            continue;
        }
        if (isPlanet)
        {
            m_IsLeftOut = true;
            continue;
        }
        const GUID copy = service ? service->CopyZonePayload(ground) : GUID::Null();
        if (copy.IsNull())
        {
            m_IsMissing = true;
            continue;
        }
        m_LeftByUndo.push_back(typeId);
        SetPayloadReference(world, entity, typeId, copy);
    }
}

void PastedGround::CommitUndoMark(ECS::World& world, ECS::EntityHandle entity, UndoRedoService& undo) const
{
    if (!m_LeftByUndo.empty())
        undo.CommitAlreadyApplied(std::make_unique<MarkGroundLeftByUndoCommand>(world, entity, m_LeftByUndo));
}

std::string PastedGround::Notice() const
{
    if (m_IsMissing)
        return "Only the values are pasted. The sculpted or painted ground was not found: its file is gone or "
               "cannot be read, or its scene closed without a save. When the copied object still has the ground, copy "
               "the component again.";
    if (m_IsLeftOut)
        return "Only the values are pasted, without the sculpted or painted ground. To get the ground too, duplicate "
               "the object that has it. If you removed it, undo that first.";
    return {};
}

} // namespace GameEngine::Editor
