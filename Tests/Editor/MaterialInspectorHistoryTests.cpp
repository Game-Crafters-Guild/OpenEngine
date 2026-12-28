#include "Assets/MaterialAsset.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/MaterialInspector.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UIMouseEvents.h"
#include "UndoRedo/UndoRedoService.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace GameEngine;

namespace
{
using EditorTesting::FindFirst;
using EditorTesting::FindLabelRow;
using EditorTesting::SendLabelMouse;

UIElement* FindGrid(UIElement& root)
{
    if (root.HasClass("material-tiling-grid"))
        return &root;
    for (const auto& child : root.GetChildren())
        if (auto* grid = FindGrid(*child))
            return grid;
    return nullptr;
}
} // namespace

class MaterialInspectorHistoryTests : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        auto& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void SetUp() override
    {
        m_Path = std::filesystem::temp_directory_path() / (GUID::Generate().ToString() + ".material");
        auto document = MaterialDocument::CreateDefaultPBR("History test");
        document.surfaceShader.clear();
        document.textures["albedoMap"] = "";
        {
            std::ofstream output(m_Path);
            output << SerializeMaterialDocument(document).dump(2);
        }
        m_Material = std::make_unique<MaterialAsset>(GUID::Generate(), m_Path);
        ASSERT_TRUE(m_Material->Load());
        BuildMaterialInspectorUI(&m_Root, m_Material.get(), {}, {}, &m_History);
    }

    void TearDown() override
    {
        InspectorDrag::GetDragState().draggingLabel = nullptr;
        m_Root.RemoveAllChildren();
        m_History.Clear();
        m_Material.reset();
        std::error_code error;
        std::filesystem::remove(m_Path, error);
    }

    template <typename TField>
    void CheckScalarField()
    {
        auto* row = FindLabelRow(m_Root, "Roughness");
        ASSERT_NE(row, nullptr);
        auto* field = FindFirst<TField>(*row);
        ASSERT_NE(field, nullptr);
        // Preview updates only the runtime material without opening an interactive undo edit;
        // settling before commit records nothing, and commit records one step.
        field->SetValueWithoutNotify(0.6f);
        field->NotifyValueChanging();
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
        m_History.CommitPendingEdit();
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());

        field->SetValueWithoutNotify(0.8f);
        field->NotifyValueChanging();
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
        m_History.CommitPendingEdit();
        field->NotifyValueChanged();
        m_History.CommitPendingEdit();
        EXPECT_FLOAT_EQ(std::get<float>(m_Material->GetDocument().properties.at("roughness")), 0.8f);
        ASSERT_EQ(m_History.GetUndoCount(), 1u);
        m_History.Undo();
        EXPECT_FLOAT_EQ(std::get<float>(m_Material->GetDocument().properties.at("roughness")), 0.5f);
        m_History.Redo();
        EXPECT_FLOAT_EQ(std::get<float>(m_Material->GetDocument().properties.at("roughness")), 0.8f);
    }

    std::filesystem::path m_Path;
    std::unique_ptr<MaterialAsset> m_Material;
    Editor::UndoRedoService m_History;
    UIElement m_Root;
};

TEST_F(MaterialInspectorHistoryTests, SliderDragSettledBeforeCommitIsOneStep)
{
    CheckScalarField<Slider>();
}

TEST_F(MaterialInspectorHistoryTests, NumericFieldEditSettledBeforeCommitIsOneStep)
{
    CheckScalarField<FloatField>();
}

TEST_F(MaterialInspectorHistoryTests, TextureFieldReacquiresAcrossSuccessiveEditsAndSettles)
{
    auto* grid = FindGrid(m_Root);
    ASSERT_NE(grid, nullptr);
    auto* field = FindFirst<FloatField>(*grid);
    ASSERT_NE(field, nullptr);
    for (float value : {2.0f, 3.0f})
    {
        field->SetValueWithoutNotify(value);
        field->NotifyValueChanging();
        m_History.CommitPendingEdit();
        field->NotifyValueChanged();
        m_History.CommitPendingEdit();
        EXPECT_FLOAT_EQ(m_Material->GetDocument().textureTransforms.at("albedoMap")[0], value);
    }
    ASSERT_EQ(m_History.GetUndoCount(), 2u);
    m_History.Undo();
    EXPECT_FLOAT_EQ(m_Material->GetDocument().textureTransforms.at("albedoMap")[0], 2.0f);
    m_History.Undo();
    EXPECT_EQ(m_Material->GetDocument().textureTransforms.count("albedoMap"), 0u);
    m_History.Redo();
    EXPECT_FLOAT_EQ(m_Material->GetDocument().textureTransforms.at("albedoMap")[0], 2.0f);
}

TEST_F(MaterialInspectorHistoryTests, TextureHeaderDragIsOneStepAndItsResetIsOneStep)
{
    auto* grid = FindGrid(m_Root);
    ASSERT_NE(grid, nullptr);
    auto* headerRow = FindLabelRow(*grid, "Tiling");
    ASSERT_NE(headerRow, nullptr);
    auto* header = FindFirst<Label>(*headerRow);
    ASSERT_NE(header, nullptr);

    // One released drag on the header writes both axes and is one step.
    SendLabelMouse(*header, kEventMouseDown, 0.0f);
    SendLabelMouse(*header, kEventMouseMove, 200.0f);
    SendLabelMouse(*header, kEventMouseUp, 200.0f);
    m_History.CommitPendingEdit();
    const float tiling = m_Material->GetDocument().textureTransforms.at("albedoMap")[0];
    ASSERT_NE(tiling, 1.0f);
    EXPECT_FLOAT_EQ(m_Material->GetDocument().textureTransforms.at("albedoMap")[5], tiling);
    ASSERT_EQ(m_History.GetUndoCount(), 1u);

    // A press inside the double-click time of the last one resets both axes as one step. The
    // document keeps no entry for the identity transform.
    SendLabelMouse(*header, kEventMouseDown, 200.0f);
    m_History.CommitPendingEdit();
    EXPECT_EQ(m_Material->GetDocument().textureTransforms.count("albedoMap"), 0u);
    ASSERT_EQ(m_History.GetUndoCount(), 2u);
    m_History.Undo();
    EXPECT_FLOAT_EQ(m_Material->GetDocument().textureTransforms.at("albedoMap")[0], tiling);
    EXPECT_FLOAT_EQ(m_Material->GetDocument().textureTransforms.at("albedoMap")[5], tiling);
}

TEST_F(MaterialInspectorHistoryTests, TextureHeaderDragSettledWhileHeldIsOneStep)
{
    auto* grid = FindGrid(m_Root);
    ASSERT_NE(grid, nullptr);
    auto* headerRow = FindLabelRow(*grid, "Tiling");
    ASSERT_NE(headerRow, nullptr);
    auto* header = FindFirst<Label>(*headerRow);
    ASSERT_NE(header, nullptr);
    auto* field = FindFirst<FloatField>(*grid);
    ASSERT_NE(field, nullptr);

    SendLabelMouse(*header, kEventMouseDown, 0.0f);
    SendLabelMouse(*header, kEventMouseMove, 200.0f);
    const float tiling = field->GetValue();
    ASSERT_NE(tiling, 1.0f);
    m_History.CommitPendingEdit();
    SendLabelMouse(*header, kEventMouseUp, 200.0f);
    m_History.CommitPendingEdit();
    EXPECT_FLOAT_EQ(m_Material->GetDocument().textureTransforms.at("albedoMap")[0], tiling);
    EXPECT_FLOAT_EQ(m_Material->GetDocument().textureTransforms.at("albedoMap")[5], tiling);
    // A preview writes only the runtime transform, so a settle while the button is held records
    // nothing; the release writes both axes and records one step.
    ASSERT_EQ(m_History.GetUndoCount(), 1u);
    m_History.Undo();
    EXPECT_EQ(m_Material->GetDocument().textureTransforms.count("albedoMap"), 0u);
    m_History.Redo();
    EXPECT_FLOAT_EQ(m_Material->GetDocument().textureTransforms.at("albedoMap")[0], tiling);
    EXPECT_FLOAT_EQ(m_Material->GetDocument().textureTransforms.at("albedoMap")[5], tiling);
}
