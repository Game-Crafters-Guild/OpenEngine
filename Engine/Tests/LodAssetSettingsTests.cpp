#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/LodAssetSettings.h"
#include "Assets/MeshLODGenerator.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <clocale>
#include <filesystem>
#include <fstream>
#include <string>

using namespace GameEngine;

namespace {

// RAII: force a comma-decimal C locale for the scope, restore on exit. Returns
// whether the locale was actually available on this machine.
class ScopedCommaLocale {
public:
    ScopedCommaLocale() {
        m_Previous = std::setlocale(LC_ALL, nullptr);
        if (m_Previous) m_Saved = m_Previous;
        // German uses a comma decimal separator; try a few spellings.
        for (const char* name : {"de-DE", "de_DE.UTF-8", "de_DE", "German_Germany.1252"}) {
            if (std::setlocale(LC_ALL, name)) { m_Applied = true; break; }
        }
    }
    ~ScopedCommaLocale() {
        if (!m_Saved.empty()) std::setlocale(LC_ALL, m_Saved.c_str());
    }
    bool Applied() const { return m_Applied; }
private:
    const char* m_Previous = nullptr;
    std::string m_Saved;
    bool m_Applied = false;
};

} // namespace

TEST(LodAssetSettings, CsvRoundTripsDefaults) {
    const float ratios[4] = {1.0f, 0.5f, 0.25f, 0.1f};
    const std::string csv = LodAssetSettings::EncodeFloatCsv(ratios, 4u);

    float out[4] = {9, 9, 9, 9};
    LodAssetSettings::DecodeFloatCsv(csv, out, 4u);
    EXPECT_FLOAT_EQ(out[0], 1.0f);
    EXPECT_FLOAT_EQ(out[1], 0.5f);
    EXPECT_FLOAT_EQ(out[2], 0.25f);
    EXPECT_FLOAT_EQ(out[3], 0.1f);
}

TEST(LodAssetSettings, CsvMalformedTokensKeepDefaults) {
    float out[4] = {1.0f, 0.5f, 0.25f, 0.1f}; // caller pre-seeds defaults
    LodAssetSettings::DecodeFloatCsv("abc, ,0.9", out, 4u);
    EXPECT_FLOAT_EQ(out[0], 1.0f);  // "abc" -> default
    EXPECT_FLOAT_EQ(out[1], 0.5f);  // empty -> default
    EXPECT_FLOAT_EQ(out[2], 0.9f);  // parsed
    EXPECT_FLOAT_EQ(out[3], 0.1f);  // missing -> default
}

// Each comma starts the next slot, also after an empty field, and fields past maxCount are not read.
TEST(LodAssetSettings, CsvFieldsFillSlotsInOrderUpToMaxCount) {
    float out[5] = {9, 9, 9, 9, 9};
    LodAssetSettings::DecodeFloatCsv("0.5,,0.75,0.9,7", out, 4u);
    EXPECT_FLOAT_EQ(out[0], 0.5f);
    EXPECT_FLOAT_EQ(out[1], 9.0f);
    EXPECT_FLOAT_EQ(out[2], 0.75f);
    EXPECT_FLOAT_EQ(out[3], 0.9f);
    EXPECT_FLOAT_EQ(out[4], 9.0f);

    float two[3] = {9, 9, 9};
    LodAssetSettings::DecodeFloatCsv("1,2,3", two, 2u);
    EXPECT_FLOAT_EQ(two[0], 1.0f);
    EXPECT_FLOAT_EQ(two[1], 2.0f);
    EXPECT_FLOAT_EQ(two[2], 9.0f);
}

// A field reads the same with \r, \n, \v or \f at an end; a field of only white space keeps the default.
TEST(LodAssetSettings, CsvFieldsIgnoreWhiteSpaceAtTheirEnds) {
    float out[4] = {9, 9, 9, 9};
    LodAssetSettings::DecodeFloatCsv("0.5\r,\v0.25\f,\n,\t \r", out, 4u);
    EXPECT_FLOAT_EQ(out[0], 0.5f);
    EXPECT_FLOAT_EQ(out[1], 0.25f);
    EXPECT_FLOAT_EQ(out[2], 9.0f);
    EXPECT_FLOAT_EQ(out[3], 9.0f);
}

// The decode reads each field in the classic locale, so dot decimals between commas
// survive a comma-decimal locale (where std::stof would misparse).
TEST(LodAssetSettings, CsvParsesUnderCommaDecimalLocale) {
    ScopedCommaLocale locale;
    if (!locale.Applied()) GTEST_SKIP() << "comma-decimal locale not installed";

    float out[4] = {0, 0, 0, 0};
    LodAssetSettings::DecodeFloatCsv("1,0.5,0.25,0.1", out, 4u);
    EXPECT_FLOAT_EQ(out[0], 1.0f);
    EXPECT_FLOAT_EQ(out[1], 0.5f);
    EXPECT_FLOAT_EQ(out[2], 0.25f);
    EXPECT_FLOAT_EQ(out[3], 0.1f);

    // Encode is locale-safe too: no comma appears inside a value.
    const std::string csv = LodAssetSettings::EncodeFloatCsv(out, 4u);
    EXPECT_EQ(std::count(csv.begin(), csv.end(), ','), 3);
}

TEST(LodAssetSettings, ResolveUsesGlobalTierWhenUseGlobal) {
    LODImportSettings global;
    global.AutoGenerateOnImport = true;
    global.Config.LodCount = 3;

    LodAssetSettings perAsset;              // UseGlobal defaults true
    perAsset.Generate = false;              // ignored when UseGlobal
    perAsset.GenerateSkinned = true;        // ignored when UseGlobal

    const ResolvedLodSettings r = ResolveLodSettings(perAsset, global);
    EXPECT_TRUE(r.Generate);                // from global
    EXPECT_FALSE(r.GenerateSkinned);        // global tier never generates skinned
    EXPECT_EQ(r.Config.LodCount, 3u);       // from global
}

TEST(LodAssetSettings, ResolveUsesPerAssetWhenOverriding) {
    LODImportSettings global;
    global.AutoGenerateOnImport = false;

    LodAssetSettings perAsset;
    perAsset.UseGlobal = false;
    perAsset.Generate = true;
    perAsset.GenerateSkinned = true;
    perAsset.LodCount = 2;
    perAsset.TargetRatios[1] = 0.4f;

    const ResolvedLodSettings r = ResolveLodSettings(perAsset, global);
    EXPECT_TRUE(r.Generate);
    EXPECT_TRUE(r.GenerateSkinned);
    EXPECT_EQ(r.Config.LodCount, 2u);
    EXPECT_FLOAT_EQ(r.Config.TargetRatios[1], 0.4f);
}

TEST(LodAssetSettings, ToConfigClampsLodCount) {
    LodAssetSettings s;
    s.LodCount = 99;                        // out of range
    EXPECT_EQ(s.ToConfig().LodCount, MeshLODConfig::kMaxLODs);
    s.LodCount = 0;
    EXPECT_EQ(s.ToConfig().LodCount, 1u);
}

// A model whose kv holds no Impostor key reads the switch Off; Save then Load gives each value back.
TEST(LodAssetSettings, TheImpostorSwitchReadsOffWhenAbsentAndRoundTrips) {
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("lod-impostor-switch")};
    std::filesystem::create_directories(folder.Path() / "Assets");
    const std::filesystem::path model = folder.Path() / "Assets" / "tree.obj";
    std::ofstream(model) << "o tree\n";
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue(pool);
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(&readQueue));
    AssetSourceDesc source;
    source.Alias = "project";
    source.Root = folder.Path() / "Assets";
    source.AuthoritativeDbFile = folder.Path() / "AssetDatabase.assetdb";
    source.CacheRoot = folder.Path() / "Derived" / "AssetDatabase";
    source.RequiresScan = true;
    ASSERT_TRUE(assets.RegisterSource(source));
    assets.WaitForStartupScan(source.Alias);
    ASSERT_FALSE(assets.ResolveAssetGuid(model, source.Alias).IsNull());
    AssetRegistry& registry = assets.GetRegistry();

    EXPECT_FALSE(LodAssetSettings::Load(registry, model).Impostor);
    LodAssetSettings settings = LodAssetSettings::Load(registry, model);
    settings.Impostor = true;
    ASSERT_TRUE(settings.Save(registry, model));
    EXPECT_TRUE(LodAssetSettings::Load(registry, model).Impostor);
    settings.Impostor = false;
    ASSERT_TRUE(settings.Save(registry, model));
    EXPECT_FALSE(LodAssetSettings::Load(registry, model).Impostor);
}
