// A copied component has its bytes in the clipboard text. The number of an entity in them is right only in the world of
// the copy, and the number of a mesh only in the editor of the copy.

#include "Inspectors/ComponentClipboard/ComponentClipboardText.h"

#include "AssetCore/GUID.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Inspectors/ComponentClipboard/ComponentPaste.h"
#include "Inspectors/InspectorComponent/ComponentTitle.h"
#include "SharedEditorEngineTest.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine;
using Components::MeshRenderer;
using Components::SkyEnvironment;

struct Squad
{
    ECS::EntityHandle Members[2];
    float32 Range = 0.0f;
};

class PastedLinkTests : public EditorTesting::SharedEditorEngineTest
{
  protected:
    Editor::CopiedComponent Copy(ECS::EntityHandle entity, ECS::ComponentTypeId typeId) const
    {
        std::optional<Editor::CopiedComponent> copied = Editor::CopyComponent(m_World, entity, typeId);
        EXPECT_TRUE(copied);
        return copied.value_or(Editor::CopiedComponent{});
    }

    // Pastes the text of `copied` onto `target`. `m_Notice` gets the text for the user.
    void Paste(const Editor::CopiedComponent& copied, ECS::EntityHandle target)
    {
        const Editor::ComponentClipboardPaste paste =
            Editor::ResolveComponentPaste(Editor::EncodeComponentClipboard({&copied, 1}));
        const Editor::ComponentPasteResult result = Editor::CommitComponentPaste(
            m_World, &m_Undo, nullptr, target, "Paste", paste.Components, nullptr, nullptr);
        EXPECT_TRUE(result.Pasted) << paste.Refusal << result.Notice;
        m_Notice = result.Notice;
    }

    template <typename T>
    ECS::EntityHandle Make(const T& component)
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, component);
        return entity;
    }

    void ExpectNoticeNames(ECS::ComponentTypeId typeId, const std::string& field) const
    {
        const std::string text = "Not pasted: " + Editor::ComponentTitle(typeId) + "." + field + ".";
        EXPECT_NE(m_Notice.find(text), std::string::npos) << m_Notice;
    }

    // Two copies whose numbers name nothing here: one of another editor, and one of another scene of this one.
    static std::vector<Editor::CopiedComponent> FromElsewhere(const Editor::CopiedComponent& here)
    {
        std::vector<Editor::CopiedComponent> copies(2, here);
        copies[0].Origin.Session = GUID::Generate().ToString();
        copies[1].Origin.World += "1";
        return copies;
    }

    ECS::World m_World;
    Editor::UndoRedoService m_Undo;
    std::string m_Notice;
};
} // namespace

TEST_F(PastedLinkTests, ALinkIsPastedOnlyWhereItNamesTheSameEntity)
{
    const ECS::EntityHandle sun = m_World.CreateEntity();
    const ECS::EntityHandle ownSun = m_World.CreateEntity();
    SkyEnvironment sky{};
    sky.SunLight = sun;
    sky.SunSize = 3.0f;
    const ECS::EntityHandle source = Make(sky);
    const ECS::ComponentTypeId type = ECS::GetComponentTypeId<SkyEnvironment>();
    const Editor::CopiedComponent here = Copy(source, type);
    SkyEnvironment own{};
    own.SunLight = ownSun;
    const ECS::EntityHandle target = Make(own);

    Paste(here, target);
    EXPECT_TRUE(m_World.GetComponent<SkyEnvironment>(target)->SunLight == sun);
    EXPECT_EQ(m_Notice, "");
    m_Undo.Undo();

    std::vector<Editor::CopiedComponent> elsewhere = FromElsewhere(here);
    m_World.DestroyEntityImmediate(sun);
    elsewhere.push_back(here); // the entity of the link is gone
    for (const Editor::CopiedComponent& copied : elsewhere)
    {
        Paste(copied, target);
        EXPECT_TRUE(m_World.GetComponent<SkyEnvironment>(target)->SunLight == ownSun) << "the sky lost its own light";
        EXPECT_FLOAT_EQ(m_World.GetComponent<SkyEnvironment>(target)->SunSize, 3.0f);
        ExpectNoticeNames(type, "SunLight");
        m_Undo.Undo();

        const ECS::EntityHandle added = m_World.CreateEntity();
        Paste(copied, added);
        EXPECT_FALSE(m_World.GetComponent<SkyEnvironment>(added)->SunLight.IsValid());
        ExpectNoticeNames(type, "SunLight");
    }
}

// The number of an entity of another scene can be that of a live entity here.
TEST_F(PastedLinkTests, ALinkInAListIsEmptyWhenItsEntityIsNotHere)
{
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::RegisterBlobComponent("PastedLinkSquad", sizeof(Squad));
    const std::vector<ECS::FieldInfo> fields = {
        {"Members", offsetof(Squad, Members), sizeof(Squad::Members), ECS::FieldTypeId::EntityHandle},
        {"Range", offsetof(Squad, Range), sizeof(float32), ECS::FieldTypeId::Float}};
    ECS::ComponentFieldRegistry::RegisterOwned(type, fields, "PastedLinkSquad");
    const Squad defaults{};
    ECS::ComponentFactory::RegisterDefaultBytes(type, &defaults, sizeof(Squad), false);
    const ECS::EntityHandle first = m_World.CreateEntity();
    const ECS::EntityHandle second = m_World.CreateEntity();
    const Squad squad{{first, second}, 10.0f};
    std::vector<std::uint8_t> bytes(sizeof(Squad));
    std::memcpy(bytes.data(), &squad, sizeof(Squad));
    const ECS::EntityHandle source = m_World.CreateEntity();
    ASSERT_TRUE(m_World.ApplyComponentBytesImmediate(source, type, bytes));
    const Editor::CopiedComponent here = Copy(source, type);
    const auto pasteOnto = [&](const Editor::CopiedComponent& copied, ECS::EntityHandle target)
    {
        Paste(copied, target);
        std::vector<std::uint8_t> pasted;
        EXPECT_TRUE(m_World.CaptureComponentBytes(target, type, pasted));
        Squad result;
        std::memcpy(&result, pasted.data(), sizeof(Squad));
        EXPECT_FLOAT_EQ(result.Range, 10.0f);
        return result;
    };

    for (const Editor::CopiedComponent& copied : FromElsewhere(here))
    {
        const Squad pasted = pasteOnto(copied, m_World.CreateEntity());
        EXPECT_FALSE(pasted.Members[0].IsValid() || pasted.Members[1].IsValid());
        ExpectNoticeNames(type, "Members");
    }
    m_World.DestroyEntityImmediate(first);
    const Squad pasted = pasteOnto(here, m_World.CreateEntity());
    EXPECT_FALSE(pasted.Members[0].IsValid()) << "a link names an entity that is gone";
    EXPECT_TRUE(pasted.Members[1] == second) << "a link to an entity of this scene is lost";
    ExpectNoticeNames(type, "Members");
}

// The bind takes only a renderer without a handle, so a handle of another editor would stay and draw another mesh. A
// mesh without a model ends with the object of its scene that made it.
TEST_F(PastedLinkTests, AMeshThatIsNotHereIsBoundAgainFromItsModelOrNamed)
{
    constexpr uint64 kHandle = 77;
    MeshRenderer renderer{};
    renderer.meshGpuHandleId = kHandle;
    const ECS::ComponentTypeId type = ECS::GetComponentTypeId<MeshRenderer>();
    const Editor::CopiedComponent withoutModel = Copy(Make(renderer), type);
    renderer.modelAssetGuid = Components::ModelRef(GUID::Generate());
    const Editor::CopiedComponent withModel = Copy(Make(renderer), type);
    const auto handleAfterPaste = [&](const Editor::CopiedComponent& copied)
    {
        const ECS::EntityHandle target = m_World.CreateEntity();
        Paste(copied, target);
        return m_World.GetComponent<MeshRenderer>(target)->meshGpuHandleId;
    };

    EXPECT_EQ(handleAfterPaste(withModel), kHandle);
    EXPECT_EQ(handleAfterPaste(FromElsewhere(withModel)[1]), kHandle) << "both scenes are of one editor";
    EXPECT_EQ(handleAfterPaste(FromElsewhere(withModel)[0]), 0u);
    EXPECT_EQ(m_Notice, "");
    EXPECT_EQ(handleAfterPaste(withoutModel), kHandle);
    EXPECT_EQ(m_Notice, "");
    for (const Editor::CopiedComponent& copied : FromElsewhere(withoutModel))
    {
        EXPECT_EQ(handleAfterPaste(copied), 0u);
        ExpectNoticeNames(type, "Mesh");
    }
}
