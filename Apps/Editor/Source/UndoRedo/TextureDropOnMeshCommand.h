#pragma once

#include "Components/Rendering/MeshRenderer.h"
#include "ECS/ECS.h"
#include "Editor/Entities/EntityMaterialTextureAssign.h"
#include "EditorChangeNotifications.h"
#include "Logger/Logger.h"
#include "UndoRedo/IEditorCommand.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>

namespace GameEngine::ECS { class World; }

namespace GameEngine::Editor
{

// Undo step for a texture-onto-mesh drop (scene view, hierarchy panel, Polyhaven).
// Do assigns the texture to the entity's material slot and captures the state
// Undo and Redo need; run it through UndoRedoService::Execute.
//
// When the drop creates a fresh .material file (because the entity had no
// resolvable material), Undo also undoes that create, and Redo redoes it
// (CreateAssetFileCommand), so the user's later edits of the file come back
// too. The renderer keeps the runtime Material of a deleted file.
//
// A failed assignment logs an error and leaves the command inert.
class TextureDropOnMeshCommand final : public IEditorCommand
{
  public:
    using SceneDirtyFn = std::function<void()>;

    // surfaceShaderOverride names the surface shader for a material the drop
    // has to create; empty uses the default surface.
    TextureDropOnMeshCommand(std::string name,
                             ECS::World* world,
                             ECS::EntityHandle entity,
                             GUID textureGuid,
                             std::string slotKey,
                             std::string surfaceShaderOverride,
                             SceneDirtyFn onSceneDirty,
                             EditorChangeNotifications* changeNotifications)
        : m_Name(std::move(name))
        , m_World(world)
        , m_Entity(entity)
        , m_TextureGuid(textureGuid)
        , m_SlotKey(std::move(slotKey))
        , m_SurfaceShaderOverride(std::move(surfaceShaderOverride))
        , m_OnSceneDirty(std::move(onSceneDirty))
        , m_ChangeNotifications(changeNotifications)
    {
    }

    const char* GetName() const override { return m_Name.c_str(); }
    bool HoldsFileContent() const override { return true; } // the texture that the material file had before

    void Do() override
    {
        if (!m_World)
            return;

        const char* surfaceShader =
            m_SurfaceShaderOverride.empty() ? nullptr : m_SurfaceShaderOverride.c_str();
        m_Applied = AssignTextureToEntityMaterialSlot(*m_World, m_Entity, m_TextureGuid, m_SlotKey,
                                                      &m_State, surfaceShader);
        if (!m_Applied)
        {
            Logger::Log::Error("{}: could not assign texture {} to slot '{}' on entity {}",
                               m_Name, m_TextureGuid.ToString(), m_SlotKey,
                               m_Entity.ToString());
            return;
        }

        NotifyMeshRendererChanged(EditorChangeNotifications::ChangeKind::Commit);
        m_OnSceneDirty();
    }

    void Undo() override { (void)TryUndo(); }
    void Redo() override { (void)TryRedo(); }
    std::string GetSkipReason() const override
    {
        return m_State.createdMaterial ? m_State.createdMaterial->GetSkipReason() : std::string();
    }

    // Refused when the material that the drop made cannot be deleted, or when it changed since and the user did not
    // agree yet: the mesh keeps it then.
    ReplayResult TryUndo() override
    {
        if (!m_World || !m_Applied)
            return ReplayResult::Written;
        if (m_State.createdMaterial && m_State.createdMaterial->TryUndo() == ReplayResult::Refused)
            return ReplayResult::Refused;

        SetEntityMaterialPointer(*m_World, m_State.entity, m_State.prevMaterialGuid);
        if (!m_State.createdMaterial)
            (void)RestoreMaterialTextureSlot(m_State);
        NotifyReplayed();
        return ReplayResult::Written;
    }

    // Refused or PassedOver when the material that the drop made does not come back: the mesh stays as
    // the undo left it.
    ReplayResult TryRedo() override
    {
        if (!m_World || !m_Applied)
            return ReplayResult::Written;
        if (m_State.createdMaterial)
        {
            const ReplayResult result = m_State.createdMaterial->TryRedo();
            if (result != ReplayResult::Written)
                return result;
        }

        SetEntityMaterialPointer(*m_World, m_State.entity, m_State.newMaterialGuid);
        if (!m_State.createdMaterial)
            (void)ReplayMaterialTextureSlot(m_State);
        NotifyReplayed();
        return ReplayResult::Written;
    }

    std::size_t EstimateMemoryBytes() const override { return m_State.fileChange.MemoryBytes(); }

  private:
    void NotifyReplayed()
    {
        NotifyMeshRendererChanged(EditorChangeNotifications::ChangeKind::UndoRedo);
        m_OnSceneDirty();
    }

    void NotifyMeshRendererChanged(EditorChangeNotifications::ChangeKind kind)
    {
        if (!m_ChangeNotifications || !m_World || !m_State.entity.IsValid())
            return;
        EditorChangeNotifications::ComponentChangedEvent e{};
        e.world = m_World;
        e.entity = m_State.entity;
        e.componentType = ECS::GetComponentTypeId<Components::MeshRenderer>();
        e.kind = kind;
        m_ChangeNotifications->NotifyComponentChanged(e);
    }

    std::string m_Name;
    ECS::World* m_World = nullptr;
    ECS::EntityHandle m_Entity{};
    GUID m_TextureGuid;
    std::string m_SlotKey;
    std::string m_SurfaceShaderOverride;
    TextureOnMeshAssignState m_State;
    bool m_Applied = false;
    SceneDirtyFn m_OnSceneDirty;
    EditorChangeNotifications* m_ChangeNotifications = nullptr; // not owned
};

} // namespace GameEngine::Editor
