// An asset whose file ends in a compound extension (`Marsh.daycycle.json`) shows its name without the
// whole extension in the asset picker's rows and in an asset field, and the field's tooltip names the file
// once. A dot of the name's own stays (`Hero.v2.profile.json` reads "Hero.v2").

#include <gtest/gtest.h>

#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetSearchProvider.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "UI/AssetField.h"
#include "UI/Controls/Label.h"

#include "../TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;

namespace
{

void WriteFile(const std::filesystem::path& path, const std::string& content)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << path.string();
    out << content;
}

class AssetCompoundExtensionName : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("ge_asset_compound_name");
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
        m_Project = m_Root / "Project" / "Assets";
        WriteFile(m_Project / "DayCycles" / "Marsh.daycycle.json", "{}");
        WriteFile(m_Project / "Rigs" / "Hero.v2.profile.json", "{}");
        WriteFile(m_Project / "Rigs" / "Biped.humanoidrig.json", "{}");
        WriteFile(m_Project / "Textures" / "Rock.v2.png", "DUMMY");
        WriteFile(m_Project / "Retarget" / "Ferret.retargetmap.json", "{}");
        WriteFile(m_Project / "Retarget" / "Hero.retargetmap.json", "{}");

        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        ASSERT_TRUE(m_Registry.Initialize(m_Project, m_Pool.get()));
        (void)m_Registry.ScanDirectoryAsync(m_Project, true).get();
    }

    void TearDown() override
    {
        m_Registry.Shutdown();
        m_Pool.reset();
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    // The registry's record of `relativePath`, with the type its picker asks for, or the assertions
    // below pass for the wrong reason.
    AssetMetadata Registered(const std::filesystem::path& relativePath, AssetType type)
    {
        AssetMetadata meta{};
        EXPECT_TRUE(m_Registry.TryGetAssetMetadata(m_Project / relativePath, meta)) << relativePath.string();
        EXPECT_EQ(meta.Type, type) << relativePath.string();
        return meta;
    }

    // The labels the picker for `type` lists for `query`, in the order it lists them.
    std::vector<std::string> Listed(AssetType type, const std::string& query = "")
    {
        AssetSearchProvider provider(&m_Registry);
        provider.SetTypeFilter({type});
        std::vector<std::string> labels;
        provider.BeginSearch(query, [&labels](std::vector<SearchResultItem> batch, bool) {
            for (const SearchResultItem& item : batch)
                labels.push_back(item.Label);
        });
        return labels;
    }

    std::filesystem::path m_Root;
    std::filesystem::path m_Project;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    AssetRegistry m_Registry;
};

Label* NameLabel(AssetField& field)
{
    for (const auto& child : field.GetChildren())
    {
        if (child && child->HasClass("asset-field-name"))
            return dynamic_cast<Label*>(child.get());
    }
    return nullptr;
}

} // namespace

TEST_F(AssetCompoundExtensionName, ThePickerRowsShowTheNameWithoutTheCompoundExtension)
{
    (void)Registered("DayCycles/Marsh.daycycle.json", AssetType::DayCycleProfile);
    (void)Registered("Rigs/Hero.v2.profile.json", AssetType::SkeletonProfile);
    (void)Registered("Rigs/Biped.humanoidrig.json", AssetType::HumanoidRig);
    (void)Registered("Textures/Rock.v2.png", AssetType::Texture);

    EXPECT_EQ(Listed(AssetType::DayCycleProfile), std::vector<std::string>{"Marsh"});
    EXPECT_EQ(Listed(AssetType::SkeletonProfile), std::vector<std::string>{"Hero.v2"});
    EXPECT_EQ(Listed(AssetType::HumanoidRig), std::vector<std::string>{"Biped"});
    EXPECT_EQ(Listed(AssetType::Texture), std::vector<std::string>{"Rock.v2"});
}

TEST_F(AssetCompoundExtensionName, TheFieldShowsTheNameAndItsTooltipNamesTheFileOnce)
{
    const AssetMetadata marsh = Registered("DayCycles/Marsh.daycycle.json", AssetType::DayCycleProfile);
    const AssetMetadata hero = Registered("Rigs/Hero.v2.profile.json", AssetType::SkeletonProfile);

    AssetField field;
    field.SetAssetRegistry(&m_Registry);
    Label* name = NameLabel(field);
    ASSERT_NE(name, nullptr);

    field.SetValue(marsh.Guid);
    EXPECT_EQ(name->GetText(), "Marsh");
    EXPECT_EQ(name->GetTooltip(), "Marsh.daycycle.json\nGUID " + marsh.Guid.ToString());

    field.SetValue(hero.Guid);
    EXPECT_EQ(name->GetText(), "Hero.v2");
    EXPECT_EQ(name->GetTooltip(), "Hero.v2.profile.json\nGUID " + hero.Guid.ToString());
}

// The picker ranks by the name it shows: "ret" starts no name, so it ranks a name that holds it
// ("Ferret") over a name that does not ("Hero", whose path holds it).
TEST_F(AssetCompoundExtensionName, ThePickerRanksByTheShownName)
{
    (void)Registered("Retarget/Ferret.retargetmap.json", AssetType::RetargetMap);
    (void)Registered("Retarget/Hero.retargetmap.json", AssetType::RetargetMap);

    EXPECT_EQ(Listed(AssetType::RetargetMap, "ret"), (std::vector<std::string>{"Ferret", "Hero"}));
}
