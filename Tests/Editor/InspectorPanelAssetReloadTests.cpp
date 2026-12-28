// The Inspector shows a material, and its file gets another content. The panel, the asset manager with its database and
// the reload are the ones of the editor.
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Inspectors/MaterialInspector.h"
#include "Panels/InspectorPanel.h"
#include "ScopedProjectSource.h"
#include "TestTempDir.h"
#include "Types/StringId.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/FloatField.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"
#include "UIElementSearch.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace GameEngine;
using GameEngine::EditorTesting::ProjectSession;

namespace
{
void WriteMaterial(const std::filesystem::path& path, float roughness)
{
    std::ofstream(path, std::ios::binary) << std::format(
        R"({{"schemaVersion": 3, "materialName": "M", "lightingModel": "StandardPBR",
"properties": {{"roughness": {}}}}})",
        roughness);
}
} // namespace

class InspectorPanelAssetReloadTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        RegisterMaterialInspector();
        m_WasHotReloadEnabled = Assets().IsHotReloadEnabled();
        Assets().SetHotReloadEnabled(true);
        std::filesystem::create_directories(m_Dir.Path() / "Assets");
        m_Project.emplace();
        ASSERT_NO_FATAL_FAILURE(m_Project->Open(m_Dir.Path(), Session()));
        m_Ui.SetRoot(std::make_unique<UIElement>());
    }

    virtual ProjectSession Session() const { return ProjectSession::Later; }

    void TearDown() override
    {
        m_Ui.SetRoot(std::make_unique<UIElement>());
        m_Ui.GetDispatcher()->Drain();
        Assets().SetHotReloadEnabled(m_WasHotReloadEnabled);
        m_Project.reset();
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    // Runs frames until `isDone`, for ten seconds at most.
    template <typename Condition>
    bool UpdateUntil(const Condition& isDone)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!isDone() && std::chrono::steady_clock::now() < deadline)
        {
            Assets().Update();
            m_Ui.GetDispatcher()->Drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return isDone();
    }

    // Loads a new material with the roughness 0.25 and shows it in a new panel.
    void ShowNewMaterial(bool isLocked)
    {
        m_Path = m_Dir.Path() / "Assets" / std::format("Shown{}.material", ++m_Number);
        WriteMaterial(m_Path, 0.25f);
        const GUID guid = Assets().ResolveAssetGuid(m_Path);
        m_Material = std::dynamic_pointer_cast<MaterialAsset>(Assets().LoadAssetAsync(guid).get());
        ASSERT_NE(m_Material, nullptr);
        m_Ui.SetRoot(std::make_unique<UIElement>());
        auto panel = std::make_unique<InspectorPanel>();
        m_Panel = panel.get();
        m_Ui.GetRootElement()->AddChild(std::move(panel));
        m_Panel->ShowSelectedAssets({m_Path.parent_path()}); // Back leads to the folder
        m_Panel->ShowSelectedAssets({m_Path});
        m_Ui.GetDispatcher()->Drain();
        ASSERT_FLOAT_EQ(ShownRoughness(), 0.25f);
        m_Panel->SetLocked(isLocked);
    }

    // Another program writes the roughness 0.75 into the file, and the editor reads it.
    void Pull()
    {
        ExpectedAssetWrite pull = Assets().ExpectWrite(m_Path);
        WriteMaterial(m_Path, 0.75f);
        pull.Report(m_Path);
        WaitForTheReload();
    }

    // Deletes the file, and gives its name to another material with the roughness 0.75.
    void PutAnotherMaterialAtThePath()
    {
        const std::filesystem::path other = m_Dir.Path() / "Assets" / std::format("Other{}.material", m_Number);
        WriteMaterial(other, 0.75f);
        ASSERT_FALSE(Assets().ResolveAssetGuid(other).IsNull());
        Assets().UnregisterAssetPath(m_Path);
        std::filesystem::remove(m_Path);
        ExpectedAssetWrite move = Assets().ExpectWritesUnder(m_Path);
        std::filesystem::rename(other, m_Path);
        ASSERT_TRUE(Assets().RenameAssetPath(other, m_Path));
        move.Report(m_Path);
    }

    void WaitForTheReload()
    {
        ASSERT_TRUE(UpdateUntil([this]
        { return std::get<float>(m_Material->GetDocument().properties.at("roughness")) == 0.75f; }));
        m_Ui.GetDispatcher()->Drain();
    }

    FloatField* RoughnessField() const
    {
        UIElement* row = ::EditorTesting::FindLabelRow(*m_Panel, "Roughness");
        return row ? ::EditorTesting::FindFirst<FloatField>(*row) : nullptr;
    }

    // The value that a person sees, or -1 without the row.
    float ShownRoughness() const
    {
        const FloatField* field = RoughnessField();
        return field ? field->GetValue() : -1.0f;
    }

    TestUtils::ScopedTempDir m_Dir{TestUtils::MakeUniqueTempDirectory("ge_inspector_panel_reload")};
    std::optional<GameEngine::EditorTesting::ScopedProjectSource> m_Project;
    UIManager m_Ui{nullptr};
    InspectorPanel* m_Panel = nullptr;
    std::shared_ptr<MaterialAsset> m_Material;
    std::filesystem::path m_Path;
    int m_Number = 0;
    bool m_WasHotReloadEnabled = false;
};

// A locked panel keeps its material, not the old values: the next edit would write one of them into the new content.
TEST_F(InspectorPanelAssetReloadTests, ALockedPanelShowsWhatAPullWrote)
{
    for (const bool isLocked : {false, true})
    {
        SCOPED_TRACE(isLocked ? "locked" : "not locked");
        ASSERT_NO_FATAL_FAILURE(ShowNewMaterial(isLocked));
        ASSERT_NO_FATAL_FAILURE(Pull());
        EXPECT_FLOAT_EQ(ShownRoughness(), 0.75f);
        EXPECT_EQ(m_Panel->IsLocked(), isLocked);
        const auto* back = dynamic_cast<const Button*>(m_Panel->FindById("inspector-history-back"_sid));
        ASSERT_NE(back, nullptr);
        EXPECT_EQ(back->IsEnabled(), !isLocked) << "the lock keeps the target, so Back is off";
    }
}

// A rename loads the shown material again. The panel follows it to its new name, and a new file with the old name is
// another material.
TEST_F(InspectorPanelAssetReloadTests, ARenamedMaterialStaysInThePanel)
{
    for (const bool isLocked : {false, true})
    {
        SCOPED_TRACE(isLocked ? "locked" : "not locked");
        ASSERT_NO_FATAL_FAILURE(ShowNewMaterial(isLocked));
        int reloads = 0;
        AssetEventDispatcher& events = Assets().GetEventDispatcher();
        const uint32 handle = events.AddCallback(
            [&reloads, guid = m_Material->GetGUID()](const AssetEvent& event)
            {
                if (event.AssetGuid == guid && (event.EventType == AssetEventType::AssetReloaded ||
                                                event.EventType == AssetEventType::AssetReloadUnchanged))
                    ++reloads;
            });
        const std::filesystem::path renamed = m_Path.parent_path() / std::format("Renamed{}.material", m_Number);
        {
            ExpectedAssetWrite move = Assets().ExpectWritesUnder(renamed);
            std::filesystem::rename(m_Path, renamed);
            ASSERT_TRUE(Assets().RenameAssetPath(m_Path, renamed));
            move.Report(renamed);
        }
        EXPECT_TRUE(UpdateUntil([&reloads] { return reloads != 0; })) << "control: the rename loads the material again";
        events.RemoveCallback(handle);
        m_Ui.GetDispatcher()->Drain();
        EXPECT_FLOAT_EQ(ShownRoughness(), 0.25f);

        const std::filesystem::path oldPath = std::exchange(m_Path, renamed);
        ASSERT_NO_FATAL_FAILURE(Pull());
        EXPECT_FLOAT_EQ(ShownRoughness(), 0.75f);

        WriteMaterial(oldPath, 0.5f);
        ASSERT_FALSE(Assets().RegisterCreatedFile(oldPath).IsNull());
        m_Panel->RefreshCurrentTarget();
        m_Ui.GetDispatcher()->Drain();
        EXPECT_FLOAT_EQ(ShownRoughness(), 0.75f) << "the panel shows the new file";
    }
}

// A pull comes while a typed value waits for Enter. The lock makes no difference to what happens to the value.
TEST_F(InspectorPanelAssetReloadTests, ATypedValueMeetsAReloadTheSameWithAndWithoutTheLock)
{
    std::vector<std::string> results;
    for (const bool isLocked : {false, true})
    {
        ASSERT_NO_FATAL_FAILURE(ShowNewMaterial(isLocked));
        FloatField* field = RoughnessField();
        m_Ui.FocusElement(field);
        field->OnFocusChanged(true);
        field->SelectAll();
        for (const char letter : std::string("0.5"))
            ASSERT_TRUE(field->OnChar(static_cast<unsigned int>(letter)));
        ASSERT_NO_FATAL_FAILURE(Pull());
        std::ifstream file(m_Path, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(file), {}};
        field = RoughnessField();
        ASSERT_NE(field, nullptr);
        results.push_back(std::format("shown {}, focus {}, {}", ShownRoughness(),
                                      field->IsFocusTargetForId(m_Ui.GetFocusedElementId()), text));
    }
    EXPECT_EQ(results.front(), results.back());
}

// Whose is the file at the path? In a later session of a project the asset database has a cache, and the registry then
// forgets a deleted file, unless it has read a file that uses it. In the first session it forgets none.
class InspectorPanelMaterialNameTests : public InspectorPanelAssetReloadTests,
                                        public ::testing::WithParamInterface<ProjectSession>
{
protected:
    ProjectSession Session() const override { return GetParam(); }

    // Writes a file that uses the shown material, and the registry reads it.
    void UseTheMaterial()
    {
        const std::filesystem::path user = m_Dir.Path() / "Assets" / std::format("Uses{}.txt", m_Number);
        std::ofstream(user) << "{ \"material\": \"" << m_Material->GetGUID().ToString() << "\" }";
        AssetRegistry& registry = Assets().GetRegistry();
        ASSERT_TRUE(registry.RegisterAsset(user));
        (void)registry.RefreshDependencies(registry.GetAssetGUID(user));
    }

    // Drags Roughness up by 0.05 in the panel.
    void DragRoughness()
    {
        FloatField* field = RoughnessField();
        ASSERT_NE(field, nullptr);
        field->SetValueWithoutNotify(field->GetValue() + 0.05f);
        field->NotifyValueChanging();
        field->NotifyValueChanged();
        m_Ui.GetDispatcher()->Drain();
    }

    static float RoughnessIn(const std::filesystem::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return nlohmann::json::parse(file).at("properties").at("roughness").get<float>();
    }

    void RunFrames()
    {
        int frames = 0;
        (void)UpdateUntil([&frames] { return ++frames > 60; });
    }
};

INSTANTIATE_TEST_SUITE_P(Sessions, InspectorPanelMaterialNameTests,
                         ::testing::Values(ProjectSession::First, ProjectSession::Later),
                         [](const auto& session)
                         { return session.param == ProjectSession::Later ? "Later" : "First"; });

// A material that keeps its GUID at the path shows the new content, and an edit goes into it. When the registry forgot
// it, the file belongs to the material that took the name, and an edit of the deleted one stays out of the file.
TEST_P(InspectorPanelMaterialNameTests, AnEditOfADeletedMaterialStaysOutOfTheFileThatTookItsName)
{
    for (const bool isUsed : {true, false})
        for (const bool isLocked : {false, true})
        {
            SCOPED_TRACE(std::format("{}, {}", isUsed ? "used" : "not used", isLocked ? "locked" : "not locked"));
            ASSERT_NO_FATAL_FAILURE(ShowNewMaterial(isLocked));
            if (isUsed)
                ASSERT_NO_FATAL_FAILURE(UseTheMaterial());
            ASSERT_NO_FATAL_FAILURE(PutAnotherMaterialAtThePath());
            const bool isTheSame = isUsed || Session() == ProjectSession::First;
            ASSERT_EQ(Assets().GetRegistry().GetAssetGUID(m_Path) == m_Material->GetGUID(), isTheSame) << "control";
            RunFrames();
            EXPECT_FLOAT_EQ(ShownRoughness(), isTheSame ? 0.75f : 0.25f);

            ASSERT_NO_FATAL_FAILURE(DragRoughness());
            EXPECT_FLOAT_EQ(RoughnessIn(m_Path), isTheSame ? 0.8f : 0.75f);
        }
}

// New Material, a rename, and New Material again: the loaded material keeps the GUID that the new file has now, and the
// renamed file is still its own.
TEST_P(InspectorPanelMaterialNameTests, ARenamedMaterialTakesEditsWhenANewOneGetsItsFirstName)
{
    for (const bool isLocked : {false, true})
    {
        SCOPED_TRACE(isLocked ? "locked" : "not locked");
        ASSERT_NO_FATAL_FAILURE(ShowNewMaterial(isLocked));
        const std::filesystem::path renamed = m_Path.parent_path() / std::format("Renamed{}.material", m_Number);
        {
            ExpectedAssetWrite move = Assets().ExpectWritesUnder(renamed);
            std::filesystem::rename(m_Path, renamed);
            ASSERT_TRUE(Assets().RenameAssetPath(m_Path, renamed));
            move.Report(renamed);
        }
        WriteMaterial(m_Path, 0.5f);
        ASSERT_FALSE(Assets().RegisterCreatedFile(m_Path).IsNull());
        RunFrames();

        ASSERT_NO_FATAL_FAILURE(DragRoughness());
        EXPECT_FLOAT_EQ(RoughnessIn(renamed), 0.3f);
        EXPECT_FLOAT_EQ(RoughnessIn(m_Path), 0.5f);
    }
}

// The name of a deleted material goes to another one, and the old name of that one to a new file. In a later session
// the file at the path then has the GUID of the deleted material too, and still belongs to the other one.
TEST_P(InspectorPanelMaterialNameTests, AnEditOfADeletedMaterialStaysOutOfAFileThatGotItsGuid)
{
    ASSERT_NO_FATAL_FAILURE(ShowNewMaterial(/*isLocked=*/false));
    const std::filesystem::path other = m_Dir.Path() / "Assets" / std::format("Other{}.material", m_Number);
    WriteMaterial(other, 0.75f);
    const SharedPtr<Asset> loadedOther = Assets().LoadAssetAsync(Assets().ResolveAssetGuid(other)).get();
    ASSERT_NE(loadedOther, nullptr);
    ASSERT_NO_FATAL_FAILURE(PutAnotherMaterialAtThePath());
    RunFrames(); // the reload of the moved file ends first
    WriteMaterial(other, 0.5f);
    ASSERT_FALSE(Assets().RegisterCreatedFile(other).IsNull());
    ASSERT_EQ(Assets().GetRegistry().GetAssetGUID(m_Path), m_Material->GetGUID()) << "control";
    RunFrames();

    const bool isTheSame = ShownRoughness() == 0.75f;
    EXPECT_EQ(isTheSame, Session() == ProjectSession::First);
    ASSERT_NO_FATAL_FAILURE(DragRoughness());
    EXPECT_FLOAT_EQ(RoughnessIn(m_Path), isTheSame ? 0.8f : 0.75f);
    EXPECT_FLOAT_EQ(RoughnessIn(other), 0.5f);
}
