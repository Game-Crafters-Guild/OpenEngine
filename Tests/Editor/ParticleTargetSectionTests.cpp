// The Targets section of the emitter inspector: a card names the slots that the stack follows and that have nothing to
// follow, once and not in the log, and a slot's edit is one undo step.

#include "Assets/AssetManager.h"
#include "Components/Rendering/Particles.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "InspectorRegistry.h"
#include "Inspectors/Particles/ParticleTargetSection.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "UI/Controls/CollapsibleInfoCard.h"
#include "UI/EntityField.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using Components::ParticleEmitter3D;
using EditorTesting::FindFirst;

namespace
{
// A stack that pulls to the entity in slot 1 and turns around the one in slot 3.
constexpr const char* kFollowingStack =
    R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
    R"({"type":"attract","id":2,"stage":"update","parameters":{"anchor":"target1"}},)"
    R"({"type":"orbit","id":3,"stage":"update","parameters":{"anchor":"target3"}}]}]})";

// A stack that anchors nothing to a slot: its size is a curve over the distance to the entity in slot 2.
constexpr const char* kMeasuringStack =
    R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
    R"({"type":"property","id":2,"stage":"update","parameters":{"target":"size","input":{"driver":"distanceToTarget2"},)"
    R"("value":[{"mode":"curve","curve":[{"time":0,"value":0},{"time":1,"value":1}]}]}}]}]})";

class ParticleTargetSectionTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Emitter = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Emitter, ParticleEmitter3D{});
        SetStack(kFollowingStack);
    }

    // Gives the emitter a loaded stack read from `json`.
    void SetStack(const std::string& json)
    {
        const GUID guid = GUID::Generate();
        auto asset = std::make_shared<Particles::ParticleStackAsset>(guid, "targets.particlestack");
        ASSERT_TRUE(asset->LoadFromData(Vector<uint8>(json.begin(), json.end())));
        m_Assets.RegisterLoadedAsset(guid, asset);
        m_World.GetComponentForWrite<ParticleEmitter3D>(m_Emitter)->Stack.Set(guid);
    }

    ECS::EntityHandle AddPlace()
    {
        const auto entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, Components::WorldTransform{});
        return entity;
    }

    void SetTarget(uint32 slot, ECS::EntityHandle entity)
    {
        m_World.GetComponentForWrite<ParticleEmitter3D>(m_Emitter)->Targets[slot].Entity = entity;
    }

    // Builds the section anew and returns the text of its card, empty for none.
    std::string BuildAndReadCard()
    {
        m_Root = std::make_unique<UIElement>();
        m_Refreshes.clear();
        m_Rebuilds = 0;
        InspectorContext context{};
        context.Parent = m_Root.get();
        context.World = &m_World;
        context.Entity = m_Emitter;
        context.Entities = m_Selection;
        context.Undo = &m_Undo;
        context.SimulationRefreshCallbacks = &m_Refreshes;
        context.RequestInspectorRefresh = [this] { ++m_Rebuilds; };
        ParticleInspectors::AddTargetSection(context, &m_Assets);
        const auto* card = FindFirst<EditorUI::CollapsibleInfoCard>(*m_Root);
        return card ? card->GetFullText() : std::string{};
    }

    // Runs what the inspector runs after each simulation update, and returns the rebuilds it asked for so far.
    int Refresh()
    {
        for (const auto& refresh : m_Refreshes)
            refresh();
        return m_Rebuilds;
    }

    AssetManager m_Assets;
    ECS::World m_World;
    Editor::UndoRedoService m_Undo;
    ECS::EntityHandle m_Emitter;
    // Every selected entity, the emitter with them; empty while it alone is selected.
    std::vector<ECS::EntityHandle> m_Selection;
    std::unique_ptr<UIElement> m_Root;
    std::vector<std::function<void()>> m_Refreshes;
    int m_Rebuilds = 0;
};
} // namespace

TEST_F(ParticleTargetSectionTest, TheCardNamesTheSlotsWithNothingToFollow)
{
    std::string card = BuildAndReadCard();
    EXPECT_NE(card.find("Target 1, Target 3."), std::string::npos) << card;
    SetTarget(0, AddPlace());
    card = BuildAndReadCard();
    EXPECT_EQ(card.find("Target 1"), std::string::npos) << card;
    EXPECT_NE(card.find("Target 3."), std::string::npos) << card;
    SetTarget(2, AddPlace());
    EXPECT_EQ(BuildAndReadCard(), "");
}

TEST_F(ParticleTargetSectionTest, TheCardNamesASlotThatOnlyADistanceReads)
{
    SetStack(kMeasuringStack);
    const std::string card = BuildAndReadCard();
    EXPECT_NE(card.find("Target 2."), std::string::npos) << card;
    EXPECT_NE(card.find("far away"), std::string::npos) << card;
    SetTarget(1, AddPlace());
    EXPECT_EQ(BuildAndReadCard(), "");
}

TEST_F(ParticleTargetSectionTest, AnEntityThatGoesAsksForOneRebuild)
{
    const auto hand = AddPlace();
    SetTarget(0, hand);
    SetTarget(2, AddPlace());
    ASSERT_EQ(BuildAndReadCard(), "");
    EXPECT_EQ(Refresh(), 0) << "nothing changed";
    m_World.DestroyEntityImmediate(hand);
    EXPECT_EQ(Refresh(), 1);
    EXPECT_EQ(Refresh(), 1) << "the rebuild was asked for";
    EXPECT_NE(BuildAndReadCard().find("Target 1."), std::string::npos);
}

TEST_F(ParticleTargetSectionTest, ASlotsEditIsOneUndoStepOnEverySelectedEmitter)
{
    // Each slot of both emitters has an entity of its own, so an edit of another slot or another emitter shows.
    const auto second = m_World.CreateEntity();
    m_World.AddComponentImmediate(second, *m_World.GetComponent<ParticleEmitter3D>(m_Emitter));
    using Slots = std::array<ECS::EntityHandle, Components::ParticleMaxTargets>;
    const std::array emitters{m_Emitter, second};
    std::array<Slots, 2> before;
    for (size_t emitter = 0; emitter < emitters.size(); ++emitter)
        for (uint32 slot = 0; slot < Components::ParticleMaxTargets; ++slot)
        {
            before[emitter][slot] = AddPlace();
            m_World.GetComponentForWrite<ParticleEmitter3D>(emitters[emitter])->Targets[slot].Entity = before[emitter][slot];
        }
    const auto slotsNow = [&]
    {
        std::array<Slots, 2> now;
        for (size_t emitter = 0; emitter < emitters.size(); ++emitter)
            for (uint32 slot = 0; slot < Components::ParticleMaxTargets; ++slot)
                now[emitter][slot] = m_World.GetComponent<ParticleEmitter3D>(emitters[emitter])->Targets[slot].Entity;
        return now;
    };
    auto edited = before;
    edited[0][2] = edited[1][2] = {};

    m_Selection = {m_Emitter, second};
    BuildAndReadCard();
    std::vector<EntityField*> fields;
    EditorTesting::CollectAll(*m_Root, fields);
    ASSERT_EQ(fields.size(), Components::ParticleMaxTargets);
    ASSERT_EQ(fields[2]->GetValue(), before[0][2]);
    fields[2]->Clear();
    EXPECT_EQ(slotsNow(), edited);
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Undo.Undo();
    EXPECT_EQ(slotsNow(), before);
    m_Undo.Redo();
    EXPECT_EQ(slotsNow(), edited);
}
