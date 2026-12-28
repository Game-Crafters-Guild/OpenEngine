#include <gtest/gtest.h>

#include "../Source/Assets/CssImportsInternal.h"
#include "Assets/AssetManager.h"
#include "ScopedShippedContent.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::UI;
namespace fs = std::filesystem;

namespace
{

// A menu sheet of the game's folder imports its sibling; a HUD sheet imports a sheet by its asset path.
constexpr std::string_view kSiblingImporter = "@import \"sibling.css\";\n.menu { width: 1px; }";
constexpr std::string_view kAssetPathImporter = "@import \"Styles/shared.css\";\n.hud { width: 2px; }";

// The imports of a game's sheets resolve and read first loose, then only from a packed file mounted alone at the
// game's folder, as a shipped run mounts it. The asset manager starts again for the packed arm, so its resolve memo
// is new.
class StyleSheetsFromPackedContentTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        Write("Assets/UI/Menu/sibling.css", ".sibling { width: 3px; }");
        Write("Assets/Styles/shared.css", ".shared { width: 4px; }");
    }

    void TearDown() override
    {
        m_Assets.Shutdown();
        m_Packed.reset();
    }

    // The importer's place: its text is passed in, so it is no file.
    fs::path Importer() const { return m_Game / "Assets/UI/Menu/menu.css"; }

    struct Expansion
    {
        std::string Text;
        std::vector<std::string> Files; // relative to the game's folder
    };

    Expansion Expand(std::string_view css, const AssetManager* assets) const
    {
        Expansion result;
        std::vector<fs::path> files;
        ExpandCssImports(Importer(), css, assets, result.Text, files);
        for (const fs::path& file : files)
            result.Files.push_back(PathToUtf8(file.lexically_relative(m_Game)));
        return result;
    }

    void StartAssets(const char* registryFile)
    {
        ASSERT_TRUE(m_Assets.Initialize(m_Game / "Assets", nullptr, m_Root.Path() / registryFile, m_Root.Path() / "Cache"));
    }

    // Every sheet moves into the packed file; the folders stay, and no sheet is left on disk.
    void MoveSheetsIntoThePackedFile()
    {
        m_Assets.Shutdown();
        for (const auto& [entry, bytes] : m_Written)
            ASSERT_TRUE(fs::remove(m_Game / entry)) << entry;
        m_Packed.emplace(m_Root.Path() / "Content.gepak", m_Game, m_Written);
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(m_Root.Path()))
            ASSERT_NE(entry.path().extension(), ".css") << "a sheet is still on disk: " << PathToUtf8(entry.path());
    }

  private:
    void Write(const std::string& entry, std::string_view text)
    {
        const fs::path path = m_Game / entry;
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
        m_Written.emplace_back(entry, std::vector<std::uint8_t>(text.begin(), text.end()));
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_sheets_packed")};
    const fs::path m_Game = m_Root.Path() / "Game";
    FileSystem::ScopedShippedContent::Files m_Written;

  protected:
    AssetManager m_Assets;
    std::optional<FileSystem::ScopedShippedContent> m_Packed;
};

TEST_F(StyleSheetsFromPackedContentTests, ASiblingImportResolvesFromThePackedFile)
{
    const Expansion loose = Expand(kSiblingImporter, nullptr);
    EXPECT_NE(loose.Text.find(".sibling"), std::string::npos) << loose.Text;
    EXPECT_EQ(loose.Files, (std::vector<std::string>{"Assets/UI/Menu/sibling.css"}));

    MoveSheetsIntoThePackedFile();
    const Expansion packed = Expand(kSiblingImporter, nullptr);
    EXPECT_EQ(packed.Text, loose.Text);
    EXPECT_EQ(packed.Files, loose.Files);
}

TEST_F(StyleSheetsFromPackedContentTests, AnImportByAssetPathResolvesFromThePackedFile)
{
    StartAssets("loose.assetdb");
    const Expansion loose = Expand(kAssetPathImporter, &m_Assets);
    EXPECT_NE(loose.Text.find(".shared"), std::string::npos) << loose.Text;
    EXPECT_EQ(loose.Files, (std::vector<std::string>{"Assets/Styles/shared.css"}));

    MoveSheetsIntoThePackedFile();
    StartAssets("packed.assetdb");
    const Expansion packed = Expand(kAssetPathImporter, &m_Assets);
    EXPECT_EQ(packed.Text, loose.Text);
    EXPECT_EQ(packed.Files, loose.Files);
}

} // namespace
