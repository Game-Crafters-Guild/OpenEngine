// The asset menu item Create > Particle Sheet from Textures: when it shows, the sheet it writes from the
// names and the alpha of the picked textures, and a pick whose roles the names do not tell.

#include "Inspectors/Particles/ParticleSheet/ParticleSheetRegistration.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Editor/Registries/EditorMenuRegistry.h"
#include "FileSystem/SharedFileRead.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h"
#include "Scripting/ScriptsConfig.h"
#include "Types/PathUtils.h"
#include "UndoRedo/UndoRedoService.h"

#include "TestTempDir.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using Editor::EditorMenuRegistry;

namespace
{
constexpr const char* kItemPath = "Create/Particle Sheet from Textures";

// The PNG header of a texture: RGBA when `alpha`, else RGB with no tRNS chunk before its first IDAT.
void WritePngHeader(const std::filesystem::path& path, bool alpha)
{
    constexpr std::array<uint8_t, 8> kSignature = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    const std::array<uint8_t, 25> header = {0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 4, 0, 0, 0, 4, 8,
                                            static_cast<uint8_t>(alpha ? 6 : 2), 0, 0, 0, 0, 0, 0, 0};
    constexpr std::array<uint8_t, 12> kData = {0, 0, 0, 0, 'I', 'D', 'A', 'T', 0, 0, 0, 0};
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(kSignature.data()), kSignature.size());
    out.write(reinterpret_cast<const char*>(header.data()), header.size());
    out.write(reinterpret_cast<const char*>(kData.data()), kData.size());
}

class ParticleSheetCreationTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ScriptsConfig scripts{};
            scripts.disableClr = true;
            scripts.enableHotReload = false;
            scripts.enableAsyncHotReload = false;
            scripts.enableAutoProjectGeneration = false;
            engine.SetScriptsConfig(scripts);
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        // The registry is the process's; the undo service it keeps outlives every test.
        static Editor::UndoRedoService undo;
        s_Undo = &undo;
        ParticleInspectors::RegisterParticleSheetCreation();
    }

    void SetUp() override
    {
        m_TempDir = std::make_unique<TestUtils::ScopedTempDir>(
            TestUtils::MakeUniqueTempDirectory("ge_particle_sheet_creation"));
    }

    void TearDown() override
    {
        AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        std::error_code ignored;
        for (const auto& entry : std::filesystem::directory_iterator(m_TempDir->Path(), ignored))
            if (const GUID guid = registry.GetAssetGUID(entry.path()); !guid.IsNull())
                registry.UnregisterAsset(guid);
        m_TempDir.reset();
    }

    std::filesystem::path Texture(const char* name, bool alpha) const
    {
        const std::filesystem::path path = m_TempDir->Path() / PathFromUtf8(name);
        WritePngHeader(path, alpha);
        return path;
    }

    static uint32_t ItemFor(std::span<const std::filesystem::path> files)
    {
        for (const Editor::EditorAssetMenuItemSnapshot& item : EditorMenuRegistry::Get().AssetMenuSnapshot(files))
            if (item.Path == kItemPath)
                return item.CommandId;
        return 0;
    }

    // Runs the item on `files` with the test's undo service; the file it created, or empty with `failed` set to the
    // item that the failure report names.
    std::filesystem::path Run(std::span<const std::filesystem::path> files, std::string& failed) const
    {
        const uint32_t command = ItemFor(files);
        EXPECT_NE(command, 0u) << "the item does not show for these files";
        std::filesystem::path created;
        failed.clear();
        EXPECT_TRUE(EditorMenuRegistry::Get().TryInvokeAssetItem(
            command, files, s_Undo, [&created](const std::filesystem::path& file) { created = file; },
            [&failed](std::string_view item, const std::filesystem::path&) { failed = item; }));
        return created;
    }

    static Particles::ParticleSheetDocument Read(const std::filesystem::path& path)
    {
        String text;
        EXPECT_TRUE(ReadFileTextShared(path, text));
        Particles::ParticleSheetDocument document;
        std::string error;
        EXPECT_TRUE(Particles::ParseParticleSheet(text, document, error)) << error;
        return document;
    }

    static std::string GuidOf(const std::filesystem::path& path)
    {
        return EngineCore::GetInstance().GetAssetManager().GetRegistry().GetAssetGUID(path).ToString();
    }

    static inline Editor::UndoRedoService* s_Undo = nullptr;
    std::unique_ptr<TestUtils::ScopedTempDir> m_TempDir;
};
} // namespace

// The item shows on two or three textures only.
TEST_F(ParticleSheetCreationTest, TheItemShowsForTwoOrThreeTexturesOnly)
{
    const std::filesystem::path a = Texture("Smoke_RTBA.png", true);
    const std::filesystem::path b = Texture("Smoke_LBFE.png", true);
    const std::filesystem::path c = Texture("Smoke_Color.png", true);
    const std::filesystem::path d = Texture("Smoke_Extra.png", true);
    const std::filesystem::path material = m_TempDir->Path() / "Smoke.material";
    EXPECT_EQ(ItemFor(std::array{a}), 0u);
    EXPECT_NE(ItemFor(std::array{a, b}), 0u);
    EXPECT_NE(ItemFor(std::array{a, b, c}), 0u);
    EXPECT_EQ(ItemFor(std::array{a, b, c, d}), 0u);
    EXPECT_EQ(ItemFor(std::array{a, material}), 0u);
}

// Three textures: the names tell the two light maps and their packing, and the third is the color sheet. The sheet
// takes the shared stem as its name and is one undo step; an undo removes it.
TEST_F(ParticleSheetCreationTest, NamedTexturesGiveTheRolesAndThePacking)
{
    const std::filesystem::path color = Texture("Smoke_Color.png", true);
    const std::filesystem::path lightA = Texture("Smoke_RTBA.png", true);
    const std::filesystem::path lightB = Texture("Smoke_LBFE.png", true);
    const size_t steps = s_Undo->GetUndoCount();
    std::string failed;
    const std::filesystem::path created = Run(std::array{lightB, color, lightA}, failed);
    EXPECT_TRUE(failed.empty()) << failed;
    ASSERT_EQ(created, m_TempDir->Path() / "Smoke.particlesheet");
    EXPECT_EQ(s_Undo->GetUndoCount(), steps + 1);

    const Particles::ParticleSheetDocument document = Read(created);
    EXPECT_EQ(document.Imported.Color, GuidOf(color));
    EXPECT_EQ(document.Imported.LightMapA, GuidOf(lightA));
    EXPECT_EQ(document.Imported.LightMapB, GuidOf(lightB));
    EXPECT_EQ(document.Imported.Packing, Particles::ParticleSheetPacking::RightTopBackRgba);

    s_Undo->Undo();
    EXPECT_FALSE(std::filesystem::exists(created)) << "an undo of the create left the file";
}

// Two textures whose names tell nothing: the one with alpha is light map A, which keeps opacity in its alpha.
TEST_F(ParticleSheetCreationTest, UnnamedTexturesTakeThePackingFromTheirAlpha)
{
    const std::filesystem::path flat = Texture("Puff1.png", false);
    const std::filesystem::path withAlpha = Texture("Puff2.png", true);
    std::string failed;
    const std::filesystem::path created = Run(std::array{flat, withAlpha}, failed);
    EXPECT_TRUE(failed.empty()) << failed;
    ASSERT_EQ(created, m_TempDir->Path() / "Puff.particlesheet");
    const Particles::ParticleSheetDocument document = Read(created);
    EXPECT_TRUE(document.Imported.Color.empty());
    EXPECT_EQ(document.Imported.LightMapA, GuidOf(withAlpha));
    EXPECT_EQ(document.Imported.LightMapB, GuidOf(flat));
    EXPECT_EQ(document.Imported.Packing, Particles::ParticleSheetPacking::RightTopBackRgba);
}

// Textures whose shared stem ends inside a UTF-8 character give a sheet name that stops before that character.
TEST_F(ParticleSheetCreationTest, ASheetNameIsNeverCutInsideACharacter)
{
    const std::filesystem::path lightA = Texture("Rauch_\xC3\xA4_pos.png", false);
    const std::filesystem::path lightB = Texture("Rauch_\xC3\xB6_neg.png", false);
    std::string failed;
    const std::filesystem::path created = Run(std::array{lightA, lightB}, failed);
    EXPECT_TRUE(failed.empty()) << failed;
    EXPECT_EQ(created, m_TempDir->Path() / "Rauch.particlesheet");
}

// Three textures whose names do not tell the light maps: nothing is written, and the create reports its failure.
TEST_F(ParticleSheetCreationTest, TexturesWhoseRolesTheNamesDoNotTellCreateNothing)
{
    const std::array files = {Texture("A.png", true), Texture("B.png", true), Texture("C.png", true)};
    std::string failed;
    const std::filesystem::path created = Run(files, failed);
    EXPECT_EQ(failed, kItemPath) << "the failure report names the item";
    EXPECT_TRUE(created.empty());
    for (const auto& entry : std::filesystem::directory_iterator(m_TempDir->Path()))
        EXPECT_NE(entry.path().extension(), ".particlesheet") << entry.path();
}
