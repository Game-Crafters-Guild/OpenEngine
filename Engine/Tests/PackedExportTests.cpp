// The export's pack of the staged content (PackStagedContent): each asset of a packed type loads from Content.gepak
// with no loose copy, and beside the packed file stay only the kinds that the place table keeps loose
// (StagedAssetPlacements).

#include <gtest/gtest.h>

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FlareAtlasAsset.h"
#include "Assets/LensFlareDefinitionAsset.h"
#include "Assets/LodAssetSettings.h"
#include "Assets/Parsers/UILayoutAssetParser.h"
#include "Assets/TerrainMaterialLibraryAsset.h"
#include "Assets/TextureAlphaProbe.h"
#include "EngineLogCapture.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/StagedAssetCook.h"
#include "Engine/UI/FontResolver.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/SharedFileRead.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "Scene/SceneIO.h"
#include "ScopedShippedContent.h"
#include "StagedAssetPlacements.h"
#include "TestTempDir.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UITemplateNode.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{
constexpr AssetType kEveryAssetType[] = {
#define GE_PACKED_EXPORT_TEST_TYPE(name, displayName) AssetType::name,
    GE_ASSET_TYPE_LIST(GE_PACKED_EXPORT_TEST_TYPE)
#undef GE_PACKED_EXPORT_TEST_TYPE
};

const StagedAssetPlacement* PlacementOf(AssetType type)
{
    const auto rows = StagedAssetPlacements();
    const auto row = std::ranges::find(rows, type, &StagedAssetPlacement::Type);
    return row == rows.end() ? nullptr : &*row;
}

bool IsPacked(AssetType type)
{
    const StagedAssetPlacement* row = PlacementOf(type);
    return row && row->Place != StagedAssetPlace::Loose;
}

// A glTF triangle whose three positions are in the outside buffer file mesh.bin.
constexpr std::string_view kGltfTriangle = R"({"asset":{"version":"2.0"},
"buffers":[{"uri":"mesh.bin","byteLength":36}],
"bufferViews":[{"buffer":0,"byteLength":36}],
"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],
"meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],
"nodes":[{"mesh":0}],"scenes":[{"nodes":[0]}],"scene":0})";

// An FBX triangle whose material takes its diffuse color from the outside texture brick.png.
constexpr std::string_view kFbxTexturedTriangle = R"(; FBX 7.5.0 project file
FBXHeaderExtension:  {
	FBXHeaderVersion: 1003
	FBXVersion: 7500
}
Objects:  {
	Geometry: 10, "Geometry::Triangle", "Mesh" {
		Vertices: *9 {
			a: 0,0,0,1,0,0,0,1,0
		}
		PolygonVertexIndex: *3 {
			a: 0,1,-3
		}
	}
	Model: 20, "Model::Triangle", "Mesh" {
		Version: 232
	}
	Material: 30, "Material::Brick", "" {
		Version: 102
		ShadingModel: "phong"
	}
	Texture: 40, "Texture::Brick", "" {
		Type: "TextureVideoClip"
		FileName: "brick.png"
		RelativeFilename: "brick.png"
	}
}
Connections:  {
	C: "OO",20,0
	C: "OO",10,20
	C: "OO",30,20
	C: "OP",40,30, "DiffuseColor"
}
)";

std::string TriangleBuffer()
{
    constexpr std::array<float, 9> kPositions = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    std::string bytes(sizeof(kPositions), '\0');
    std::memcpy(bytes.data(), kPositions.data(), sizeof(kPositions));
    return bytes;
}

// A game's layout: a root with two controls.
constexpr std::string_view kLayout = R"(<?xml version="1.0"?>
<UI id="hud" class="game">
    <Label id="title" class="big"/>
    <Button id="ok"/>
</UI>)";

// An 8 by 8 TGA: 24 bits a pixel with no alpha channel, or 32 bits with alpha 255.
std::string SmallTga(bool withAlpha = false)
{
    constexpr char kSide = 8;
    std::string bytes(18, '\0');
    bytes[2] = 2;
    bytes[12] = kSide;
    bytes[14] = kSide;
    bytes[16] = static_cast<char>(withAlpha ? 32 : 24);
    bytes[17] = static_cast<char>(withAlpha ? 0x28 : 0x20);
    for (int texel = 0; texel != kSide * kSide; ++texel)
    {
        bytes += {static_cast<char>(180), static_cast<char>(120), static_cast<char>(80)};
        if (withAlpha)
            bytes += static_cast<char>(255);
    }
    return bytes;
}

// The staged place of the one file of `type` that a test stages under Assets/Each.
fs::path EachPathOf(AssetType type)
{
    const Vector<String> extensions = GetDefaultExtensionsForAssetType(type);
    return fs::path("Assets/Each") / (std::string(AssetTypeToString(type)) + std::string(extensions.front()));
}

// True for a cooked texture payload: a file under the Tex folder of the content root or of a package.
bool IsCookedTexture(const fs::path& file)
{
    auto part = file.begin();
    if (part != file.end() && *part == "Packages" && ++part != file.end())
        ++part;
    return part != file.end() && *part == "Tex";
}

// The files in `archive` of an asset type that no entry of `manifest` names. The adders that pack by kind or place add
// files with no entry, so their files are left out: a cooked texture payload, a file of a shader kind, and a file of no
// asset type (the buffer of a glTF model).
std::vector<std::string> PackedFilesWithNoManifestEntry(const FileSystem::ContentArchive& archive,
                                                        const AssetManifest& manifest)
{
    FlatSet<std::string> named;
    for (const AssetManifestEntry& entry : manifest.entries)
        named.Insert(entry.outputPath.generic_string());
    std::vector<std::string> unnamed;
    for (const std::string& file : archive.Paths())
    {
        const AssetType type = GetAssetTypeFromExtension(GetCompoundExtensionFromPath(file));
        if (type != AssetType::Unknown && type != AssetType::Shader && !IsCookedTexture(file) && !named.Contains(file))
            unnamed.push_back(file);
    }
    std::ranges::sort(unnamed);
    return unnamed;
}

// What one load of an asset gives: its result and the warnings and errors that it logs.
struct LoadRecord
{
    bool Loaded = false;
    std::vector<std::string> Lines;
    bool operator==(const LoadRecord&) const = default;
};

std::ostream& operator<<(std::ostream& out, const LoadRecord& record)
{
    out << (record.Loaded ? "loaded" : "not loaded");
    for (const std::string& line : record.Lines)
        out << " | " << line;
    return out;
}

class PackedExportTest : public testing::Test
{
protected:
    void SetUp() override
    {
        PreviousSettings = GetLODImportSettings();
        LODImportSettings settings;
        settings.AutoGenerateOnImport = false;
        SetLODImportSettings(settings);
    }

    void TearDown() override { SetLODImportSettings(PreviousSettings); }

    // Writes `bytes` at `relative` under the install folder and adds it to the manifest as an asset of `type`.
    const AssetManifestEntry& Stage(const fs::path& relative, AssetType type, std::string_view bytes)
    {
        WriteFile(relative, bytes);
        AssetManifestEntry entry;
        entry.guid = GUID(std::format("6d1f0000-0000-4000-8000-{:012x}", Manifest.entries.size() + 1));
        entry.type = type;
        entry.sourcePath = InstallRoot / relative;
        entry.outputPath = relative;
        Manifest.entries.push_back(std::move(entry));
        return Manifest.entries.back();
    }

    void WriteFile(const fs::path& relative, std::string_view bytes) const
    {
        fs::create_directories((InstallRoot / relative).parent_path());
        std::ofstream(InstallRoot / relative, std::ios::binary) << bytes;
    }

    // One staged file of every asset type, cooked texture payloads of the project and of a package, and a glTF model
    // with its outside buffer file.
    void StageEveryKind()
    {
        for (const AssetType type : kEveryAssetType)
        {
            const Vector<String> extensions = GetDefaultExtensionsForAssetType(type);
            const std::string extension = extensions.empty() ? std::string(".data") : std::string(extensions.front());
            Stage(fs::path("Assets/Every") / (std::string(AssetTypeToString(type)) + extension), type, "staged");
        }
        WriteFile("Tex/payload.ktx2", "payload");
        WriteFile("Packages/tools/Tex/payload.ktx2", "package payload");
        Stage("Assets/Models/triangle.gltf", AssetType::Model, kGltfTriangle);
        Stage("Assets/Models/mesh.bin", AssetType::Unknown, TriangleBuffer());
    }

    // `replacedTextureSources`: staged paths under the install root, as the texture cook gives them.
    bool Pack(const std::vector<std::string>& replacedTextureSources = {})
    {
        std::vector<fs::path> replaced;
        for (const std::string& source : replacedTextureSources)
            replaced.push_back(InstallRoot / source);
        std::string error;
        const bool packed = PackStagedContent(InstallRoot, Manifest, replaced, {}, error);
        EXPECT_TRUE(packed) << error;
        return packed;
    }

    std::optional<FileSystem::ContentArchive> OpenArchive() const
    {
        std::string error;
        auto archive = FileSystem::ContentArchive::Open(ArchiveFile, error);
        EXPECT_TRUE(archive.has_value()) << error;
        return archive;
    }

    // Loads each of `entries` once with a new asset manager whose user data is the folder `phase`. A logged line
    // names that folder as "<user data>", so the records of two phases compare equal when only the folder differs.
    std::map<std::string, LoadRecord> LoadEach(const std::vector<AssetManifestEntry>& entries, std::string_view phase)
    {
        const fs::path userData = TemporaryDirectory.Path() / "UserData" / phase;
        AssetManager assets;
        EXPECT_TRUE(assets.Initialize(InstallRoot / "Assets", nullptr, userData / "AssetDatabase.assetdb",
                                      userData / ".Cache/AssetDatabase"));
        std::map<std::string, LoadRecord> records;
        {
            AssetManager::ScopedThreadAssetManager context(&assets);
            for (const AssetManifestEntry& entry : entries)
            {
                LoadRecord& record = records[entry.outputPath.generic_string()];
                TestLog::ScopedEngineLogCapture capture(&record.Lines, Logger::LogLevel::Warning);
                const SharedPtr<Asset> asset = MakeAsset(assets, entry);
                record.Loaded = asset && asset->Load();
                Logger::Log::Flush();
                for (std::string& line : record.Lines)
                    line = ReplaceAll(std::move(line), userData.generic_string(), "<user data>");
            }
        }
        assets.Shutdown();
        return records;
    }

    // The asset of `entry` as its type's factory makes it; the four types that no core factory makes are made here.
    static SharedPtr<Asset> MakeAsset(AssetManager& assets, const AssetManifestEntry& entry)
    {
        switch (entry.type)
        {
        case AssetType::FlareAtlas: return std::make_shared<FlareAtlasAsset>(entry.guid, entry.sourcePath);
        case AssetType::LensFlareDefinition:
            return std::make_shared<LensFlareDefinitionAsset>(entry.guid, entry.sourcePath);
        case AssetType::TerrainMaterialLibrary:
            return std::make_shared<TerrainMaterialLibraryAsset>(entry.guid, entry.sourcePath);
        case AssetType::ParticleStack: return std::make_shared<Particles::ParticleStackAsset>(entry.guid, entry.sourcePath);
        case AssetType::ParticleSheet: return std::make_shared<Particles::ParticleSheetAsset>(entry.guid, entry.sourcePath);
        default: break;
        }
        AssetMetadata metadata;
        metadata.Guid = entry.guid;
        metadata.Type = entry.type;
        metadata.Path = entry.sourcePath;
        return assets.CreateAsset(metadata);
    }

    // One line for each read of the game's interface files: the faces of Game Sans at 400 and 700, hud.uxml through
    // both by-path parsers and a UI manager, the sniff of panel.xml and table.xml, and the rule count of theme.css.
    // Each call makes new readers, so no read comes from an earlier call's memory.
    std::vector<std::string> ReadInterfaceRoads() const
    {
        std::vector<std::string> reads;
        AssetRegistry registry;
        EXPECT_TRUE(registry.Initialize());
        for (const AssetManifestEntry& entry : Manifest.entries)
            if (entry.type == AssetType::Font)
            {
                AssetMetadata metadata;
                metadata.Guid = entry.guid;
                metadata.Type = AssetType::Font;
                metadata.Path = InstallRoot / entry.outputPath;
                metadata.Name = PathToUtf8(entry.outputPath.stem());
                EXPECT_TRUE(registry.RegisterAssetMetadata(metadata));
            }
        {
            Engine::UI::FontResolver fonts(registry);
            fonts.SetAllowSystemFonts(false);
            for (const int weight : {400, 700})
                fonts.ResolveAsync("Game Sans", weight, Engine::UI::FontStyle::Normal, Engine::UI::FontVariant::Normal,
                                   [&reads, this, weight](Engine::UI::FontBytes face)
                                   {
                                       reads.push_back(std::format("face {}: {} {}", weight, PlaceOf(face.assetGuid),
                                                                   std::string(face.bytes.begin(), face.bytes.end())));
                                   });
        }
        registry.Shutdown();

        const fs::path hud = InstallRoot / "Assets/UI/hud.uxml";
        std::unique_ptr<UITemplateNode> templateRoot;
        const bool templateParsed = UIParsing::XMLParser::ParseLayoutTemplateFromFile(hud, templateRoot) && templateRoot;
        reads.push_back(templateParsed ? std::format("template: {} {}", templateRoot->Id, templateRoot->Children.size())
                                       : "template: failed");
        std::unique_ptr<UIElement> elementRoot;
        const bool elementParsed = UIParsing::XMLParser::ParseLayoutFromFile(hud, elementRoot) && elementRoot;
        reads.push_back(elementParsed ? std::format("element: {} {}", elementRoot->GetId(), elementRoot->GetChildren().size())
                                      : "element: failed");
        UIManager ui(nullptr);
        reads.push_back(ui.LoadLayoutFromFile(hud) && ui.GetRootElement()
                            ? std::format("manager layout: {}", ui.GetRootElement()->GetId())
                            : "manager layout: failed");
        const UILayoutAssetParser sniff;
        reads.push_back(std::format("panel.xml is a layout: {}; table.xml is a layout: {}",
                                    sniff.CanParse(InstallRoot / "Assets/UI/panel.xml"),
                                    sniff.CanParse(InstallRoot / "Assets/Data/table.xml")));
        const fs::path theme = InstallRoot / "Assets/UI/theme.css";
        reads.push_back(ui.AttachStyleFromFile(theme) ? std::format("sheet rules: {}", RuleCountOf(ui, theme))
                                                      : "sheet: failed");
        return reads;
    }

    // The staged place of the manifest entry `guid`, or "no face" for the null id of a failed resolve.
    std::string PlaceOf(const GUID& guid) const
    {
        const auto entry = std::ranges::find(Manifest.entries, guid, &AssetManifestEntry::guid);
        return entry == Manifest.entries.end() ? std::string("no face") : entry->outputPath.generic_string();
    }

    static size_t RuleCountOf(UIManager& ui, const fs::path& sheet)
    {
        const std::string name = PathToUtf8(sheet);
        for (const StylesheetHandle& handle : ui.GetStylesheets())
            if (handle && handle->SourceName == name)
                return handle->Rules.size();
        return 0;
    }

    TestUtils::ScopedTempDir TemporaryDirectory{TestUtils::MakeUniqueTempDirectory("packed_export")};
    const fs::path InstallRoot = TemporaryDirectory.Path() / "Install";
    const fs::path ArchiveFile = InstallRoot / FileSystem::kContentArchiveFileName;
    AssetManifest Manifest;
    LODImportSettings PreviousSettings;
};
} // namespace

// Each packed type loads from the packed file with no loose copy, as it loads loose, and not as a missing file loads.
// Among them: a prefab, a scene whose include has no loose copy, a glTF model whose outside buffer is packed, a
// picture, and an FBX model whose outside texture is packed and is still found.
TEST_F(PackedExportTest, APackedAssetOfEachPackedTypeLoadsWithNoLooseCopy)
{
    const std::map<AssetType, std::string_view> contentOf = {
        {AssetType::Audio, "RIFF"}, {AssetType::Script, "return 1\n"}, {AssetType::CubeLut, "LUT_3D_SIZE 2\n"},
        {AssetType::Scene, "[scene name=\"Main\" version=1]\n[include path=\"Parts.scene\"]\n"},
        {AssetType::Prefab, "[prefab version=1]\n"},
        {AssetType::Material, R"({"schemaVersion":2,"surfaceShader":"Surfaces/standard_pbr.glsl"})"},
        {AssetType::RenderPipeline, R"({"schemaVersion":2,"pipelineName":"Each","passes":[)"
                                    R"({"id":"World","type":"WorldRender","enabled":true}],)"
                                    R"("outputs":{"FinalColor":"View.Resolve"}})"},
        {AssetType::ParticleStack, R"({"version":1,"entryPhase":1,"lifetime":3,"phases":[{"id":1,"label":"Sparks",)"
                                   R"("processors":[{"type":"emitBurst","id":2,"stage":"emission",)"
                                   R"("parameters":{"count":20}},{"type":"drag","id":3,"stage":"update"}]}]})"},
        {AssetType::ParticleSheet, R"({"source":"Imported","contrast":1,"imported":{"lightMapA":"Smoke_pos.png",)"
                                   R"("lightMapB":"Smoke_neg.png","packing":"SignedAxes","columns":1,"rows":1,)"
                                   R"("frameCount":0}})"},
        {AssetType::XML, "<Table><Row id=\"a\"/></Table>"}, {AssetType::UILayout, "<Label id=\"each\"/>"},
        {AssetType::UIStyle, ".hud { width: 2px; }"}};
    for (const AssetType type : kEveryAssetType)
    {
        // A clip is no asset that the asset manager loads: VideoPlayerPackedClipTests plays it from the packed file.
        // A file of no type has no loader: AnExportPacksADataFileAndLeavesLibrariesAndLicensesLoose reads one.
        if (!IsPacked(type) || type == AssetType::Model || type == AssetType::Video || type == AssetType::Texture ||
            type == AssetType::Unknown)
            continue;
        const auto content = contentOf.find(type);
        ASSERT_FALSE(GetDefaultExtensionsForAssetType(type).empty()) << AssetTypeToString(type);
        Stage(EachPathOf(type), type, content == contentOf.end() ? std::string_view("{}") : content->second);
    }
    Stage("Assets/Each/Parts.scene", AssetType::Scene, "[scene name=\"Parts\" version=1]\n");
    Stage("Assets/Models/triangle.gltf", AssetType::Model, kGltfTriangle);
    Stage("Assets/Models/mesh.bin", AssetType::Unknown, TriangleBuffer());
    Stage("Assets/Models/triangle.fbx", AssetType::Model, kFbxTexturedTriangle);
    Stage("Assets/Models/brick.png", AssetType::Texture, "png");
    Stage("Assets/Each/Texture.tga", AssetType::Texture, SmallTga());
    std::vector<AssetManifestEntry> loads;
    std::ranges::copy_if(Manifest.entries, std::back_inserter(loads),
                         [](const AssetManifestEntry& entry) { return IsPacked(entry.type); });

    const std::map<std::string, LoadRecord> loose = LoadEach(loads, "loose");
    ASSERT_TRUE(Pack());
    for (const AssetManifestEntry& entry : loads)
        EXPECT_FALSE(fs::exists(InstallRoot / entry.outputPath)) << entry.outputPath << " has a loose copy";
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Models/mesh.bin"));
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Models/brick.png"));

    std::map<std::string, LoadRecord> packed;
    {
        const FileSystem::ScopedShippedContent content(ArchiveFile, InstallRoot);
        packed = LoadEach(loads, "packed");
        // The include walk of a packed scene reads the included file, which has no loose copy.
        const Scene::SceneReadResult scene = Scene::ReadSceneDocument(InstallRoot / "Assets/Each/Scene.scene");
        EXPECT_TRUE(scene) << (scene.Error ? scene.Error->message : std::string());
    }
    const std::map<std::string, LoadRecord> missing = LoadEach(loads, "missing");

    for (const AssetManifestEntry& entry : loads)
    {
        const std::string key = entry.outputPath.generic_string();
        EXPECT_EQ(packed.at(key), loose.at(key)) << key << " loads otherwise from the packed file";
        // A face has no asset class, so no asset manager loads it, packed or missing: the font index reads it
        // (AGamesFontsLayoutsAndStyleSheetsReadTheSameFromThePackedFile).
        if (entry.type != AssetType::Font)
            EXPECT_NE(packed.at(key), missing.at(key))
                << key << ": its load cannot tell a packed file from a missing file; give it content that loads";
    }
    for (const std::string_view mustLoad :
         {"Assets/Models/triangle.gltf", "Assets/Models/triangle.fbx", "Assets/Each/Texture.tga",
          "Assets/Each/Scene.scene", "Assets/Each/Prefab.prefab", "Assets/Each/Material.mat",
          "Assets/Each/RenderPipeline.rendergraph",
          "Assets/Each/ParticleStack.particlestack", "Assets/Each/ParticleSheet.particlesheet"})
        EXPECT_TRUE(packed.at(std::string(mustLoad)).Loaded) << mustLoad;
    for (const AssetType type : {AssetType::XML, AssetType::UILayout, AssetType::UIStyle})
    {
        const auto load = packed.find(EachPathOf(type).generic_string());
        EXPECT_TRUE(load != packed.end() && load->second.Loaded)
            << AssetTypeToString(type) << (load == packed.end() ? " is not packed" : " does not load packed");
    }
}

// The alpha probes of a picture that the export keeps (no cook replaced it) read it from the packed file with no
// loose copy, and give the answers that they give loose.
TEST_F(PackedExportTest, TheAlphaProbesReadAPackedPictureWithNoLooseCopy)
{
    Stage("Assets/Each/Opaque.tga", AssetType::Texture, SmallTga());
    Stage("Assets/Each/Cutout.tga", AssetType::Texture, SmallTga(true));
    const fs::path opaque = InstallRoot / "Assets/Each/Opaque.tga";
    const fs::path cutout = InstallRoot / "Assets/Each/Cutout.tga";
    ASSERT_EQ(ProbeTextureFileAlpha(opaque), TextureAlphaContent::NoAlphaSource);
    ASSERT_EQ(ProbeTextureFileAlpha(cutout), TextureAlphaContent::MaybeAlpha);
    ASSERT_TRUE(Pack());
    ASSERT_FALSE(fs::exists(opaque));
    ASSERT_FALSE(fs::exists(cutout));
    // The control: with no packed content mounted, a missing picture may have alpha.
    ASSERT_EQ(ProbeTextureFileAlpha(opaque), TextureAlphaContent::MaybeAlpha);

    const FileSystem::ScopedShippedContent content(ArchiveFile, InstallRoot);
    EXPECT_EQ(ProbeTextureFileAlpha(opaque), TextureAlphaContent::NoAlphaSource);
    EXPECT_EQ(ProbeTextureFileAlpha(cutout), TextureAlphaContent::MaybeAlpha);
}

// After the pack, no staged file of a packed type, no cooked texture payload and no buffer of a packed glTF is loose,
// and the packed file holds each of them.
TEST_F(PackedExportTest, AnExportLeavesNoFileOfAPackedTypeLoose)
{
    StageEveryKind();
    ASSERT_TRUE(Pack());
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    std::vector<std::string> packedFiles = {"Tex/payload.ktx2", "Packages/tools/Tex/payload.ktx2",
                                            "Assets/Models/mesh.bin"};
    for (const AssetManifestEntry& entry : Manifest.entries)
        if (IsPacked(entry.type))
            packedFiles.push_back(entry.outputPath.generic_string());
    for (const std::string& file : packedFiles)
    {
        EXPECT_FALSE(fs::exists(InstallRoot / file)) << file << " is loose";
        EXPECT_TRUE(archive->Contains(file)) << file << " is not in the packed file";
    }
    EXPECT_FALSE(fs::exists(InstallRoot / "Tex")) << "the pack left an empty texture folder";

    // A shipped game finds its assets by their manifest entries: every packed file of an asset type has one.
    EXPECT_EQ(PackedFilesWithNoManifestEntry(*archive, Manifest), std::vector<std::string>{});
    // The line's control: a manifest with no entry of one packed type leaves exactly that type's files unnamed. A file
    // of a shader kind is packed by its kind, with an entry or not, and a file of no type is not told from a glTF's
    // buffer, so the line leaves both out.
    for (const AssetType type : kEveryAssetType)
    {
        if (!IsPacked(type) || type == AssetType::Shader || type == AssetType::Unknown)
            continue;
        AssetManifest without = Manifest;
        std::erase_if(without.entries, [type](const AssetManifestEntry& entry) { return entry.type == type; });
        std::vector<std::string> files;
        for (const AssetManifestEntry& entry : Manifest.entries)
            if (entry.type == type)
                files.push_back(entry.outputPath.generic_string());
        std::ranges::sort(files);
        EXPECT_EQ(PackedFilesWithNoManifestEntry(*archive, without), files) << AssetTypeToString(type);
    }
}

// The export packs a game's fonts, style sheets, layouts and XML files. The fonts' license is a notice that no reader
// opens: it is no manifest entry and stays loose.
TEST_F(PackedExportTest, AnExportPacksFontsStyleSheetsAndLayoutsAndLeavesTheFontLicenseLoose)
{
    const std::array<std::pair<std::string_view, AssetType>, 4> interfaceFiles{{
        {"Assets/Fonts/GameSans-Regular.ttf", AssetType::Font},
        {"Assets/UI/hud.css", AssetType::UIStyle},
        {"Assets/UI/hud.uxml", AssetType::UILayout},
        {"Assets/Data/table.xml", AssetType::XML},
    }};
    for (const auto& [file, type] : interfaceFiles)
        Stage(file, type, "staged");
    WriteFile("Assets/Fonts/LICENSE.txt", "license");
    ASSERT_TRUE(Pack());
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    for (const auto& [file, type] : interfaceFiles)
    {
        EXPECT_TRUE(archive->Contains(file)) << file << " is not in the packed file";
        EXPECT_FALSE(fs::exists(InstallRoot / file)) << file << " is loose";
    }
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/Fonts/LICENSE.txt"));
    EXPECT_FALSE(archive->Contains("Assets/Fonts/LICENSE.txt"));
}

// A game's data file, of no asset type, is packed and reads the same from the packed file alone, and the export log
// counts the data files and names the first. A file of no type stays loose by its name when it is a shared library,
// versioned or in any letter case, or a license or a notice by the whole word or under a folder of licenses or
// notices; a file in a bundle (.framework, .bundle, .dSYM, .app, .plugin) stays loose whatever its type. A name that
// only starts with such a word is packed, and so is an asset of a packed type.
TEST_F(PackedExportTest, AnExportPacksADataFileAndLeavesLibrariesAndLicensesLoose)
{
    const std::string data = "{\"waves\": [3, 5, 8]}";
    Stage("Assets/Data/levels.json", AssetType::Unknown, data);
    const std::array<std::string_view, 5> packedDataFiles{"Assets/Data/noticeboard.json", "Assets/Data/licensePlates.json",
                                                          "Assets/Data/data.so.notes.json", "Assets/Data/Tools/helper",
                                                          "Assets/Data/LicensePlates/plate.json"};
    for (const std::string_view file : packedDataFiles)
        Stage(file, AssetType::Unknown, "packed");
    Stage("Assets/Materials/stone.mat", AssetType::Material, "{}");
    Stage("Assets/Prefabs/NoticeBoard.prefab", AssetType::Prefab, "{}");
    Stage("Assets/Prefabs/Notice.prefab", AssetType::Prefab, "{}");
    const std::array<std::string_view, 20> looseFiles{"Assets/Data/Plugins/libgame.so.3",
                                                      "Assets/Data/Plugins/libgame.so",
                                                      "Assets/Data/Plugins/game.dll",
                                                      "Assets/Data/Plugins/Game.DYLIB",
                                                      "Assets/Data/Plugins/Game.framework/Versions/A/Game",
                                                      "Assets/Data/Plugins/Game.bundle/Contents/MacOS/Game",
                                                      "Assets/Fonts/LICENSE.txt",
                                                      "Assets/Fonts/OFL.txt",
                                                      "Assets/Fonts/licences",
                                                      "Assets/Fonts/COPYING-fonts.md",
                                                      "Assets/THIRD_PARTY_NOTICES.md",
                                                      "Assets/Docs/MIT-LICENSE.txt",
                                                      "Assets/Docs/MIT-LICENCE.txt",
                                                      "Assets/Fonts/NOTICE.txt",
                                                      "Assets/Fonts/LICENSE_MIT.txt",
                                                      "Assets/Docs/THIRD_PARTY_NOTICE.txt",
                                                      "Assets/ThirdParty/Licenses/zlib.txt",
                                                      "Assets/Data/Plugins/libgame.dylib.dSYM/Contents/Info.plist",
                                                      "Assets/Data/Plugins/Helper.app/Contents/Info.plist",
                                                      "Assets/Data/Plugins/Effect.plugin/Contents/Info.plist"};
    for (const std::string_view file : looseFiles)
        Stage(file, AssetType::Unknown, "loose");
    Stage("Assets/Data/Plugins/Game.bundle/Contents/Resources/icon.mat", AssetType::Material, "{}");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        ASSERT_TRUE(Pack());
    }
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    EXPECT_TRUE(archive->Contains("Assets/Data/levels.json"));
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Data/levels.json")) << "the data file is loose";
    for (const std::string_view file : packedDataFiles)
        EXPECT_TRUE(archive->Contains(std::string(file))) << file << " is not packed";
    EXPECT_TRUE(archive->Contains("Assets/Materials/stone.mat"));
    EXPECT_TRUE(archive->Contains("Assets/Prefabs/NoticeBoard.prefab"));
    EXPECT_TRUE(archive->Contains("Assets/Prefabs/Notice.prefab")) << "the name rule covers files of no type only";
    for (const std::string_view file : looseFiles)
    {
        EXPECT_TRUE(fs::exists(InstallRoot / file)) << file << " is not left loose";
        EXPECT_FALSE(archive->Contains(std::string(file))) << file << " is packed";
    }
    EXPECT_FALSE(archive->Contains("Assets/Data/Plugins/Game.bundle/Contents/Resources/icon.mat"))
        << "a bundle stays loose whole";
    EXPECT_EQ(std::ranges::count_if(lines,
                                    [](const std::string& line)
                                    {
                                        return line.find("packed 6 file(s) of no asset type") != std::string::npos &&
                                               line.find("such as 'Assets/Data/levels.json'") != std::string::npos;
                                    }),
              1);

    const FileSystem::ScopedShippedContent content(ArchiveFile, InstallRoot);
    ByteBuffer bytes;
    ASSERT_TRUE(ReadFileBytesShared(InstallRoot / "Assets/Data/levels.json", bytes));
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(bytes.Data()), bytes.Size()), data);
}

// An export with no file of no asset type logs no line about data files.
TEST_F(PackedExportTest, AnExportWithNoDataFileLogsNoDataFileLine)
{
    Stage("Assets/Materials/stone.mat", AssetType::Material, "{}");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        ASSERT_TRUE(Pack());
    }
    for (const std::string& line : lines)
        EXPECT_EQ(line.find("of no asset type"), std::string::npos) << line;
}

// A game's fonts, layouts and style sheets read the same from the export's packed file as from the staged files before
// the pack: the font index's faces, a layout by path, the .xml sniff, and a style sheet with its import.
TEST_F(PackedExportTest, AGamesFontsLayoutsAndStyleSheetsReadTheSameFromThePackedFile)
{
    Stage("Assets/Fonts/GameSans-Regular.ttf", AssetType::Font, "regular face");
    Stage("Assets/Fonts/GameSans-Bold.ttf", AssetType::Font, "bold face");
    Stage("Assets/UI/hud.uxml", AssetType::UILayout, kLayout);
    Stage("Assets/UI/panel.xml", AssetType::XML, kLayout);
    Stage("Assets/Data/table.xml", AssetType::XML, "<Table><Row id=\"a\"/></Table>");
    Stage("Assets/UI/theme.css", AssetType::UIStyle, "@import \"base.css\";\n.title { width: 3px; }");
    Stage("Assets/UI/base.css", AssetType::UIStyle, ".hud { width: 2px; }");
    const std::vector<std::string> loose = ReadInterfaceRoads();
    // The loose reads are the files' own answers, so the equality below cannot hold between two failures.
    EXPECT_EQ(loose, (std::vector<std::string>{"face 400: Assets/Fonts/GameSans-Regular.ttf regular face",
                                               "face 700: Assets/Fonts/GameSans-Bold.ttf bold face", "template: hud 2",
                                               "element: hud 2", "manager layout: hud",
                                               "panel.xml is a layout: true; table.xml is a layout: false",
                                               "sheet rules: 2"}));

    ASSERT_TRUE(Pack());
    for (const AssetManifestEntry& entry : Manifest.entries)
        ASSERT_FALSE(fs::exists(InstallRoot / entry.outputPath)) << entry.outputPath << " has a loose copy";
    std::vector<std::string> packed;
    {
        const FileSystem::ScopedShippedContent content(ArchiveFile, InstallRoot);
        packed = ReadInterfaceRoads();
    }
    EXPECT_EQ(packed, loose);
}

// Every asset type has one row of the place table, and each file left beside the packed file is an entry of a type
// whose row keeps it loose.
TEST_F(PackedExportTest, AnExportLeavesBesideThePackedFileOnlyTheListedKinds)
{
    for (const AssetType type : kEveryAssetType)
        EXPECT_EQ(std::ranges::count(StagedAssetPlacements(), type, &StagedAssetPlacement::Type), 1)
            << AssetTypeToString(type) << " has no single row in the place table";

    StageEveryKind();
    ASSERT_TRUE(Pack());
    std::map<fs::path, AssetType> typeOf;
    for (const AssetManifestEntry& entry : Manifest.entries)
        typeOf.emplace(entry.outputPath.lexically_normal(), entry.type);
    for (const auto& file : fs::recursive_directory_iterator(InstallRoot))
    {
        if (!file.is_regular_file() || file.path() == ArchiveFile)
            continue;
        const fs::path relative = file.path().lexically_relative(InstallRoot);
        const auto type = typeOf.find(relative);
        ASSERT_NE(type, typeOf.end()) << relative << " is loose and no line of the place table names it";
        const StagedAssetPlacement* row = PlacementOf(type->second);
        EXPECT_TRUE(row && row->Place == StagedAssetPlace::Loose)
            << relative << " is loose, but its type " << AssetTypeToString(type->second) << " is not kept loose";
    }
    // Each entry of a kind kept loose stays loose and unpacked.
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    for (const AssetManifestEntry& entry : Manifest.entries)
        if (const StagedAssetPlacement* row = PlacementOf(entry.type);
            row && row->Place == StagedAssetPlace::Loose)
        {
            EXPECT_TRUE(fs::exists(InstallRoot / entry.outputPath)) << entry.outputPath << " is not left loose";
            EXPECT_FALSE(archive->Contains(entry.outputPath.generic_string())) << entry.outputPath << " is packed";
        }
}

// A manifest entry of a packed type with no staged file fails the pack and the error names the file. The pack writes
// the packed file and removes the loose files only after it adds every file, so the failure leaves no packed file
// and every staged file that exists stays loose.
TEST_F(PackedExportTest, AnEntryOfAPackedTypeWithNoStagedFileFailsThePackAndNamesTheFile)
{
    ASSERT_TRUE(IsPacked(AssetType::Scene));
    Stage("Assets/Each/Present.scene", AssetType::Scene, "[scene name=\"Present\" version=1]\n");
    WriteFile("Tex/payload.ktx2", "payload");
    Stage("Assets/Each/Missing.scene", AssetType::Scene, "");
    const fs::path missing = InstallRoot / "Assets/Each/Missing.scene";
    ASSERT_TRUE(fs::remove(missing));

    std::string error;
    EXPECT_FALSE(PackStagedContent(InstallRoot, Manifest, {}, {}, error));
    EXPECT_NE(error.find("Could not pack the staged file"), std::string::npos) << error;
    EXPECT_NE(error.find(PathToUtf8(missing)), std::string::npos) << error;
    EXPECT_FALSE(fs::exists(ArchiveFile)) << "the failed pack left a packed file";
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/Each/Present.scene")) << "the failed pack removed a staged file";
    EXPECT_TRUE(fs::exists(InstallRoot / "Tex/payload.ktx2")) << "the failed pack removed a cooked texture payload";
}

// A manifest entry of a type kept loose with no staged file does not fail the pack: the pack reads only the entries
// it packs.
TEST_F(PackedExportTest, AnEntryOfALooseTypeWithNoStagedFileDoesNotFailThePack)
{
    ASSERT_FALSE(IsPacked(AssetType::NativeSource));
    Stage("Assets/Each/Present.scene", AssetType::Scene, "[scene name=\"Present\" version=1]\n");
    Stage("Assets/Each/Missing.cpp", AssetType::NativeSource, "");
    ASSERT_TRUE(fs::remove(InstallRoot / "Assets/Each/Missing.cpp"));

    ASSERT_TRUE(Pack());
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    EXPECT_TRUE(archive->Contains("Assets/Each/Present.scene"));
    EXPECT_FALSE(archive->Contains("Assets/Each/Missing.cpp"));
}

// A clip is packed with its parts stored as is, also when they would shrink: the players read it by range.
TEST_F(PackedExportTest, AClipIsPackedStoredAsIs)
{
    constexpr std::uintmax_t kClipBytes = std::uintmax_t{1} << 20;
    Stage("Assets/Videos/clip.mp4", AssetType::Video, std::string(kClipBytes, 'a'));

    ASSERT_TRUE(Pack());
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    EXPECT_TRUE(archive->Contains("Assets/Videos/clip.mp4"));
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Videos/clip.mp4")) << "the clip is loose";
    EXPECT_GE(fs::file_size(ArchiveFile), kClipBytes) << "the clip's part is compressed";
}

// A terrain's files are packed and none stays loose. The cooked containers and a sculpt are stored as is, because the
// game reads their pages by range; a raw heightmap is stored as the writer decides, because the game reads it whole.
TEST_F(PackedExportTest, ATerrainsFilesArePackedAndThoseReadByRangeAreStoredAsIs)
{
    constexpr std::uintmax_t kPartBytes = std::uintmax_t{1} << 20;
    WriteFile("Assets/Cooked/Terrain/height.geterrain", std::string(kPartBytes, 'h'));
    WriteFile("Assets/Cooked/Terrain/scene-terrain.geterrain", std::string(kPartBytes, 's'));
    Stage("Assets/Planet_Zones/sculpt.gepage", AssetType::TerrainHeightLayer, std::string(kPartBytes, 'p'));
    Stage("Assets/Terrain/land.r16", AssetType::TerrainHeightmap, std::string(kPartBytes, 'r'));

    ASSERT_TRUE(Pack());
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    for (const std::string_view file : {"Assets/Cooked/Terrain/height.geterrain",
                                        "Assets/Cooked/Terrain/scene-terrain.geterrain",
                                        "Assets/Planet_Zones/sculpt.gepage", "Assets/Terrain/land.r16"})
    {
        EXPECT_TRUE(archive->Contains(file)) << file << " is not in the packed file";
        EXPECT_FALSE(fs::exists(InstallRoot / file)) << file << " is loose";
    }
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Cooked")) << "the pack left the empty cooked terrain folder";
    // Three parts stored as is; the raw heightmap's part, one byte repeated, is compressed.
    EXPECT_GE(fs::file_size(ArchiveFile), 3 * kPartBytes);
    EXPECT_LT(fs::file_size(ArchiveFile), 4 * kPartBytes);
}

// A raw heightmap past one read stops the export with what helps for a heightmap, and nothing is packed or removed.
// The heightmap is grown with no bytes written, so the test writes no 2 GiB.
TEST_F(PackedExportTest, ARawHeightmapPastOneReadStopsTheExportWithWhatHelps)
{
    Stage("Assets/Terrain/land.r16", AssetType::TerrainHeightmap, "");
    const std::uintmax_t bytes = FileSystem::ContentArchiveWriter::kMaxWholeReadBytes + 1;
    fs::resize_file(InstallRoot / "Assets/Terrain/land.r16", bytes);
    std::string error;
    EXPECT_FALSE(PackStagedContent(InstallRoot, Manifest, {}, {}, error));
    EXPECT_NE(error.find("The raw heightmap '"), std::string::npos) << error;
    EXPECT_NE(error.find("land.r16' holds " + std::to_string(bytes) + " bytes, more than the 2147483647 bytes"),
              std::string::npos)
        << error;
    EXPECT_NE(error.find("Cook the terrain as a sculpted terrain"), std::string::npos) << error;
    EXPECT_NE(error.find("or use a smaller heightmap"), std::string::npos) << error;
    EXPECT_FALSE(fs::exists(ArchiveFile));
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/Terrain/land.r16"));
}

// A data file of no asset type past one read stops the export with what helps for a data file, and nothing is packed
// or removed. The file is grown with no bytes written.
TEST_F(PackedExportTest, ADataFilePastOneReadStopsTheExportWithWhatHelps)
{
    Stage("Assets/Data/world.bin", AssetType::Unknown, "");
    const std::uintmax_t bytes = FileSystem::ContentArchiveWriter::kMaxWholeReadBytes + 1;
    fs::resize_file(InstallRoot / "Assets/Data/world.bin", bytes);
    std::string error;
    EXPECT_FALSE(PackStagedContent(InstallRoot, Manifest, {}, {}, error));
    EXPECT_NE(error.find("The data file '"), std::string::npos) << error;
    EXPECT_NE(error.find("world.bin' holds " + std::to_string(bytes) + " bytes, more than the 2147483647 bytes"),
              std::string::npos)
        << error;
    EXPECT_NE(error.find("Split it into smaller files"), std::string::npos) << error;
    EXPECT_NE(error.find("keep it out of the export"), std::string::npos) << error;
    EXPECT_FALSE(fs::exists(ArchiveFile));
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/Data/world.bin"));
}

// The engine's shader folder is packed as the export staged it, each file of any kind but the build's stage stamp, and
// is gone after the pack, also with an empty folder in it. Elsewhere each file of a shader kind is packed, the shader
// cache folder once by its own road, and a file of another kind stays loose.
TEST_F(PackedExportTest, AnExportLeavesNoLooseFileUnderTheStagedEngineShaderFolder)
{
    const std::vector<std::string> madeShaderFiles = {
        "Assets/Shaders/probe.spv",         "Assets/Shaders/probe.shaderpkg", "Assets/Shaders/Includes/probe.glsl",
        "Assets/Shaders/Ocean/probe.comp",  "Assets/Shaders/probe.frag",      "Assets/Shaders/probe.vert",
        "Assets/Shaders/Slang/probe.slang", "Assets/Shaders/probe.shader",    "Assets/Shaders/probe.unlisted",
        "Assets/Materials/Surfaces/probe.glsl", ".Cache/Shaders/probe.spv",       "Assets/Materials/Baked/PROBE.SPV",
        "Packages/tools/Prebuilt/probe.shaderpkg"};
    for (const std::string& file : madeShaderFiles)
        WriteFile(file, "shader");
    Stage("Packages/tools/Assets/Shaders/probe.comp", AssetType::Shader, "package shader");
    WriteFile("Assets/Shaders/.stage-shaders.stamp", "");
    fs::create_directories(InstallRoot / "Assets/Shaders/Empty");
    WriteFile("Assets/Fonts/LICENSE.txt", "license");
    WriteFile("Assets/ShadersNotes/readme.txt", "notes"); // a neighbor of the engine's folder, not inside it

    ASSERT_TRUE(Pack());
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Shaders")) << "the engine's shader folder is left on disk";
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Materials/Surfaces"));
    EXPECT_FALSE(fs::exists(InstallRoot / "Packages/tools/Assets/Shaders"));
    EXPECT_FALSE(fs::exists(InstallRoot / ".Cache/Shaders"));
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    for (const std::string& file : madeShaderFiles)
        EXPECT_TRUE(archive->Contains(file)) << file << " is not in the packed file";
    EXPECT_TRUE(archive->Contains("Packages/tools/Assets/Shaders/probe.comp"));
    EXPECT_FALSE(archive->Contains("Assets/Shaders/.stage-shaders.stamp")) << "the stage stamp is packed";
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/Fonts/LICENSE.txt"));
    EXPECT_FALSE(archive->Contains("Assets/Fonts/LICENSE.txt"));
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/ShadersNotes/readme.txt"));
    EXPECT_FALSE(archive->Contains("Assets/ShadersNotes/readme.txt")) << "a neighbor folder is packed as the engine's";
}

// A tree that holds only the stage stamp has nothing to pack: the pack writes no packed file and removes the stamp.
TEST_F(PackedExportTest, AnExportOfOnlyTheStageStampWritesNoPackedFile)
{
    WriteFile("Assets/Shaders/.stage-shaders.stamp", "");
    ASSERT_TRUE(Pack());
    EXPECT_FALSE(fs::exists(ArchiveFile));
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Shaders")) << "the stage stamp is left on disk";
}

// In a packaged game the project's Assets/Shaders is the engine's shader folder. A manifest entry there of a type kept
// loose stays loose by its row, with its folder; the folder's other files are packed and the stage stamp is removed.
TEST_F(PackedExportTest, AnAssetOfALooseTypeUnderTheEngineShaderFolderStaysLoose)
{
    Stage("Assets/Shaders/Noise/noise.r16", AssetType::NativeSource, "noise");
    Stage("Assets/Data/table.spv", AssetType::NativeSource, "data");
    WriteFile("Assets/Shaders/Includes/probe.glsl", "shader");
    WriteFile("Assets/Shaders/.stage-shaders.stamp", "");
    ASSERT_TRUE(Pack());
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    // Elsewhere too, a manifest entry kept loose by its row is not packed by its shader extension.
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/Data/table.spv"));
    EXPECT_FALSE(archive->Contains("Assets/Data/table.spv"));
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/Shaders/Noise/noise.r16")) << "the loose asset is not left loose";
    EXPECT_FALSE(archive->Contains("Assets/Shaders/Noise/noise.r16")) << "the loose asset is packed";
    EXPECT_TRUE(archive->Contains("Assets/Shaders/Includes/probe.glsl"));
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Shaders/Includes")) << "the emptied folder is left on disk";
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Shaders/.stage-shaders.stamp")) << "the stage stamp is left on disk";
}

// A pack whose write fails removes nothing: each staged file stays on disk.
TEST_F(PackedExportTest, APackWhoseWriteFailsRemovesNoStagedFile)
{
    WriteFile("Assets/Shaders/probe.glsl", "shader");
    Stage("Assets/Prefabs/probe.prefab", AssetType::Prefab, "prefab");
    WriteFile(fs::path(FileSystem::kContentArchiveFileName) / "keep.txt", "a folder at the packed file's path");
    std::string error;
    EXPECT_FALSE(PackStagedContent(InstallRoot, Manifest, {}, {}, error));
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/Shaders/probe.glsl")) << error;
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/Prefabs/probe.prefab")) << error;
}

// The pack names a file by the packed file's key rule (ASCII letter case folds): a file that the shader walk reaches
// under its disk spelling and the manifest names in another letter case is packed once, and the export succeeds.
TEST_F(PackedExportTest, AFileNamedInTwoLetterCasesIsPackedOnce)
{
    WriteFile("Assets/Shaders/Lit/lit.glsl", "shader");
    if (!fs::exists(InstallRoot / "Assets/Shaders/Lit/LIT.glsl"))
        GTEST_SKIP() << "the file system tells letter case apart: two spellings are two files";
    Stage("Assets/Shaders/Lit/LIT.glsl", AssetType::Shader, "shader");
    ASSERT_TRUE(Pack());
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    EXPECT_TRUE(archive->Contains("Assets/Shaders/Lit/lit.glsl"));
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/Shaders/Lit")) << "the packed file is left on disk";
}

#ifndef _WIN32
// A staged folder that the pack's walk cannot enter fails the pack, and the message names the folder.
TEST_F(PackedExportTest, AStagedFolderThatThePackCannotReadFailsThePack)
{
    WriteFile("Assets/Shaders/probe.glsl", "shader");
    WriteFile("Assets/Shaders/Locked/probe.glsl", "shader");
    const fs::path locked = InstallRoot / "Assets/Shaders/Locked";
    fs::permissions(locked, fs::perms::none);
    std::string error;
    const bool packed = PackStagedContent(InstallRoot, Manifest, {}, {}, error);
    fs::permissions(locked, fs::perms::owner_all);
    EXPECT_FALSE(packed);
    EXPECT_NE(error.find(locked.string()), std::string::npos) << error; // POSIX: the native text is UTF-8
}
#endif

// A file where the export stages a folder of cooked textures, or the folder of packages, fails the pack, and the
// message names it.
TEST_F(PackedExportTest, AFileWhereTheCookedTexturesHaveAFolderFailsThePack)
{
    for (const fs::path& name : {fs::path("Tex"), fs::path("Packages"), fs::path("Packages/tools/Tex")})
    {
        WriteFile(name, "not a folder");
        std::string error;
        EXPECT_FALSE(PackStagedContent(InstallRoot, Manifest, {}, {}, error)) << name;
        EXPECT_NE(error.find(PathToUtf8((InstallRoot / name).make_preferred())), std::string::npos) << error;
        fs::remove(InstallRoot / name);
    }
}

namespace
{
// The staged place of the sky's moon picture, which a Player opens by name under its install assets root.
const std::string kStagedMoonPicture = std::string("Assets/") + Rendering::kSkyMoonFullTextureRelativePath;
} // namespace

// The moon picture and every file of the impostor folder are packed by their place and leave no loose copy. A file
// beside the moon picture is no file that a Player opens by name: it stays loose.
TEST_F(PackedExportTest, AnExportPacksTheMoonPictureAndTheImpostorFilesByPlace)
{
    const std::vector<std::string> byPlace = {kStagedMoonPicture, "Assets/.far/built.gefarlist",
                                              "Assets/.far/tree-0000000000000001.gefar"};
    for (const std::string& file : byPlace)
        WriteFile(file, file);
    WriteFile("Assets/Textures/Sky/MoonPhases/README.md", "notes");
    ASSERT_TRUE(Pack());
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    for (const std::string& file : byPlace)
    {
        EXPECT_TRUE(archive->Contains(file)) << file << " is not in the packed file";
        EXPECT_FALSE(fs::exists(InstallRoot / file)) << file << " is left on disk";
    }
    EXPECT_FALSE(fs::exists(InstallRoot / "Assets/.far")) << "the emptied impostor folder is left on disk";
    EXPECT_TRUE(fs::exists(InstallRoot / "Assets/Textures/Sky/MoonPhases/README.md"));
    EXPECT_FALSE(archive->Contains("Assets/Textures/Sky/MoonPhases/README.md"));
}

// A texture whose payload replaced its source ships as the payload: the pack leaves its entry out and packs the payload
// and each texture that the cook kept. A texture with no staged file that the cook did not replace fails the pack.
TEST_F(PackedExportTest, ATextureSourceThatItsPayloadReplacedShipsAsThePayloadAndAnyOtherMissingOneFailsThePack)
{
    ASSERT_TRUE(IsPacked(AssetType::Texture));
    Stage("Assets/Each/Replaced.png", AssetType::Texture, "");
    ASSERT_TRUE(fs::remove(InstallRoot / "Assets/Each/Replaced.png"));
    WriteFile("Tex/replaced.ktx2", "payload");
    Stage("Assets/Each/Kept.tga", AssetType::Texture, SmallTga());
    Stage("Assets/Each/Missing.png", AssetType::Texture, "");
    const fs::path missing = InstallRoot / "Assets/Each/Missing.png";
    ASSERT_TRUE(fs::remove(missing));

    std::string error;
    EXPECT_FALSE(PackStagedContent(InstallRoot, Manifest, {InstallRoot / "Assets/Each/Replaced.png"}, {}, error));
    EXPECT_NE(error.find("Could not pack the staged file"), std::string::npos) << error;
    EXPECT_NE(error.find(PathToUtf8(missing)), std::string::npos) << error;
    EXPECT_FALSE(fs::exists(ArchiveFile)) << "the failed pack left a packed file";

    Manifest.entries.pop_back();
    ASSERT_TRUE(Pack({"Assets/Each/Replaced.png"}));
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    EXPECT_FALSE(archive->Contains("Assets/Each/Replaced.png"));
    for (const char* file : {"Tex/replaced.ktx2", "Assets/Each/Kept.tga"})
    {
        EXPECT_TRUE(archive->Contains(file)) << file << " is not in the packed file";
        EXPECT_FALSE(fs::exists(InstallRoot / file)) << file << " is loose";
    }
}

// A package's texture is packed by its place under Packages, and a package texture that its payload replaced ships as
// the payload, as a project texture does.
TEST_F(PackedExportTest, APackageTextureIsPackedAndItsReplacedSourceShipsAsThePayload)
{
    Stage("Packages/tools/Assets/Icons/Replaced.png", AssetType::Texture, "");
    ASSERT_TRUE(fs::remove(InstallRoot / "Packages/tools/Assets/Icons/Replaced.png"));
    WriteFile("Packages/tools/Tex/replaced.ktx2", "payload");
    Stage("Packages/tools/Assets/Icons/Kept.tga", AssetType::Texture, SmallTga());

    ASSERT_TRUE(Pack({"Packages/tools/Assets/Icons/Replaced.png"}));
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    EXPECT_FALSE(archive->Contains("Packages/tools/Assets/Icons/Replaced.png"));
    for (const char* file : {"Packages/tools/Tex/replaced.ktx2", "Packages/tools/Assets/Icons/Kept.tga"})
    {
        EXPECT_TRUE(archive->Contains(file)) << file << " is not in the packed file";
        EXPECT_FALSE(fs::exists(InstallRoot / file)) << file << " is loose";
    }
}

// The export stages the engine's moon picture after the texture cook replaced a project texture at its place. That
// entry ships as its payload, so the picture at the place is packed by its place, not left loose.
TEST_F(PackedExportTest, TheMoonPictureAtTheReplacedSourceOfAProjectTextureIsPackedByItsPlace)
{
    Stage(kStagedMoonPicture, AssetType::Texture, "the engine's moon");
    ASSERT_TRUE(Pack({kStagedMoonPicture}));
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    EXPECT_TRUE(archive->Contains(kStagedMoonPicture));
    EXPECT_FALSE(fs::exists(InstallRoot / kStagedMoonPicture)) << "the moon picture is left loose";
}

// In a packaged game the project's Assets/Textures is the engine's folder too. A manifest entry at the moon picture's
// place is decided by its type's row: an asset of a type kept loose stays loose.
TEST_F(PackedExportTest, AnAssetOfALooseTypeAtTheMoonPicturesPlaceStaysLoose)
{
    Stage(kStagedMoonPicture, AssetType::NativeSource, "the project's moon");
    WriteFile("Assets/.far/built.gefarlist", "list");
    ASSERT_TRUE(Pack());
    const auto archive = OpenArchive();
    ASSERT_TRUE(archive.has_value());
    EXPECT_TRUE(fs::exists(InstallRoot / kStagedMoonPicture)) << "the loose asset is not left loose";
    EXPECT_FALSE(archive->Contains(kStagedMoonPicture)) << "the loose asset is packed";
}

// A folder where the moon picture belongs, or a file where the impostor folder belongs, fails the pack, and the message
// names it.
TEST_F(PackedExportTest, AFolderAtTheMoonPicturesPlaceOrAFileAtTheImpostorFoldersPlaceFailsThePack)
{
    fs::create_directories(InstallRoot / kStagedMoonPicture);
    std::string error;
    EXPECT_FALSE(PackStagedContent(InstallRoot, Manifest, {}, {}, error));
    EXPECT_NE(error.find(PathToUtf8((InstallRoot / kStagedMoonPicture).make_preferred())), std::string::npos) << error;

    fs::remove(InstallRoot / kStagedMoonPicture);
    WriteFile("Assets/.far", "not a folder");
    error.clear();
    EXPECT_FALSE(PackStagedContent(InstallRoot, Manifest, {}, {}, error));
    EXPECT_NE(error.find(PathToUtf8((InstallRoot / "Assets/.far").make_preferred())), std::string::npos) << error;
}
