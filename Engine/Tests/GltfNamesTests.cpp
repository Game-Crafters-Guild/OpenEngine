#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "EngineLogCapture.h"
#include "ModelAssetFbxTestAccess.h"
#include "ModelAssetLoadGltf.h"
#include "Types/PathUtils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace
{

using Animation::AnimationClip;

// The names as UTF-8 text: "Café \"grün\"", a laughing face (a surrogate pair in the file) and U+FFFD.
constexpr std::string_view kCafeGruen = "Caf\xC3\xA9 \"gr\xC3\xBCn\"";
constexpr std::string_view kSmile = "Smile \xF0\x9F\x98\x80";
constexpr std::string_view kCafe = "Caf\xC3\xA9";
constexpr std::string_view kReplaced = "\xEF\xBF\xBD";

// A triangle on node 0 of two named nodes. The JSON escapes the names as an exporter does; the material's name holds a
// code page 1252 byte (0xE9), and the mesh's name a lone surrogate half.
constexpr std::string_view kNamedModel = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0, 1]}],
  "nodes": [{"mesh": 0, "name": "Caf\u00e9 \"gr\u00fcn\""}, {"name": "Smile \ud83d\ude00"}],
  "meshes": [{"name": "Half \ud83d", "primitives": [{"attributes": {"POSITION": 0}, "material": 0}]}],
  "materials": [{"name": "Caf)" "\xE9" R"("}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// A model whose second node is "Café", escaped in the JSON.
constexpr std::string_view kModelWithEscapedBone = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0, 1]}],
  "nodes": [{"mesh": 0, "name": "Root"}, {"name": "Caf\u00e9"}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// A clip of another file that moves its only node, "Café" written as UTF-8 bytes.
constexpr std::string_view kClipOfUtf8Bone = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}],
  "nodes": [{"name": "Caf)" "\xC3\xA9" R"("}],
  "animations": [{
    "name": "Slide",
    "samplers": [{"input": 0, "output": 1, "interpolation": "LINEAR"}],
    "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]
  }],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 4, "type": "SCALAR", "min": [0], "max": [3]},
    {"bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC3"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 16},
                  {"buffer": 0, "byteOffset": 16, "byteLength": 48}],
  "buffers": [{"byteLength": 76, "uri": "data:application/octet-stream;base64,AAAAAAAAgD8AAABAAABAQAAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAEAAAAAAAAAAAAAAQEAAAAAAAAAAAAAAEEEAABBBAAAQQQ=="}]
})";

Vector<uint8> Bytes(std::string_view json)
{
    return Vector<uint8>(json.begin(), json.end());
}

const Animation::SkeletonData* SkeletonOf(const ModelAsset& asset)
{
    return Engine::Renderer::SkeletonStore::Instance().Get(asset.GetSkeletonId());
}

bool HasBone(const Animation::SkeletonData& skeleton, std::string_view name)
{
    return std::ranges::find(skeleton.BoneNames, name) != skeleton.BoneNames.end();
}

// Each name reads as its author wrote it; what the file does not give as UTF-8 reads as U+FFFD, and one warning names
// those objects.
TEST(GltfNames, NamesReadAsTheirAuthorWroteThem)
{
    ModelAsset asset(GUID::Generate(), "names.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfNamesTests sink is live");
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kNamedModel), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);

    const Animation::SkeletonData* skeleton = SkeletonOf(asset);
    ASSERT_NE(skeleton, nullptr);
    EXPECT_TRUE(HasBone(*skeleton, kCafeGruen)) << "the escapes of a name are decoded";
    EXPECT_TRUE(HasBone(*skeleton, kSmile)) << "a surrogate pair is one character";
    ASSERT_EQ(asset.GetMeshCount(), 1u);
    EXPECT_EQ(std::string_view(asset.GetMesh(0).Name.c_str()), std::string("Half ") + std::string(kReplaced));
    ASSERT_EQ(asset.GetMaterials().size(), 1u);
    EXPECT_EQ(std::string_view(asset.GetMaterials()[0].Name.c_str()), std::string("Caf") + std::string(kReplaced));

    EXPECT_EQ(TestLog::CountLinesContaining(lines, "are not UTF-8"), 1u) << "one warning for the file";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "mesh 0"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "material 0"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "node 0"), 0u) << "a decoded name is no fault of the file";
}

// A material whose name holds a byte that is not UTF-8 is written as a material file and read again.
TEST(GltfNames, AMaterialWithAByteThatIsNotUtf8IsWrittenAndReadAgain)
{
    ModelAsset asset(GUID::Generate(), "names.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kNamedModel), FbxLoaderOptions{}));
    ASSERT_EQ(asset.GetMaterials().size(), 1u);
    const MaterialDocument document =
        Engine::Renderer::ModelMaterialBridge::Convert(asset.GetGUID(), 0, asset.GetMaterials()[0]).document;
    std::string text;
    ASSERT_NO_THROW(text = SerializeMaterialDocument(document).dump(2));
    const nlohmann::json read = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
    ASSERT_TRUE(read.is_object()) << "the written file does not parse";
    EXPECT_EQ(read.value("materialName", std::string()), std::string("Caf") + std::string(kReplaced));
}

// A clip of another file whose exporter wrote "Café" as UTF-8 moves the bone of a model that escaped it.
TEST(GltfNames, AClipOfAnotherFileFindsTheBoneWithTheAccentedName)
{
    ModelAsset model(GUID::Generate(), "cafe.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(model, Bytes(kModelWithEscapedBone), FbxLoaderOptions{}));
    const Animation::SkeletonData* skeleton = SkeletonOf(model);
    ASSERT_NE(skeleton, nullptr);
    const auto bone = std::ranges::find(skeleton->BoneNames, kCafe);
    ASSERT_NE(bone, skeleton->BoneNames.end()) << "the model has no bone \"Café\"";

    AnimationClip clip(GUID::Generate(), "slide.gltf");
    ASSERT_TRUE(clip.LoadFromData(Bytes(kClipOfUtf8Bone)));
    ASSERT_EQ(clip.GetChannels().size(), 1u);
    EXPECT_EQ(skeleton->BoneOfChannel(clip.GetChannels()[0]),
              static_cast<uint32>(std::distance(skeleton->BoneNames.begin(), bone)));
}


// A triangle whose images name files by URIs with percent escapes and a JSON escape.
constexpr std::string_view kImageUriModel = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "images": [{"uri": "My%20Rock.png"}, {"uri": "Caf%C3%A9.png"}, {"uri": "Gr\u00fcn.png"}, {"uri": "Old%20Name.png"}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// Each image reads the file its URI names decoded. A file named by the undecoded spelling is not read, and the warning
// names the decoded file, so that the user sees what to rename.
TEST(GltfNames, AnImageUriWithEscapesReadsTheFileItsAuthorMeant)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("gltf-image-uris-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const std::vector<std::string> files = {"My Rock.png", "Caf\xC3\xA9.png", "Gr\xC3\xBCn.png", "Old%20Name.png"};
    for (size_t index = 0; index < files.size(); ++index)
        std::ofstream(root / PathFromUtf8(files[index]), std::ios::binary) << "PNG" << index;

    ModelAsset asset(GUID::Generate(), root / "rock.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kImageUriModel), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(asset.GetEmbeddedImages().size(), files.size());
    for (size_t index = 0; index + 1 < files.size(); ++index) {
        const ByteBuffer& data = asset.GetEmbeddedImages()[index].Data;
        EXPECT_EQ(std::string(data.begin(), data.end()), "PNG" + std::to_string(index)) << files[index];
    }
    EXPECT_EQ(asset.GetEmbeddedImages()[3].Data.Size(), 0u) << "the undecoded spelling was read";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Old Name.png"), 1u) << "the warning names the decoded file";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

// A URI is refused by what it decodes to: a root, a URL or a NUL names no file beside the model.
TEST(GltfNames, AnImageUriIsRefusedByWhatItDecodesTo)
{
    const std::filesystem::path model = std::filesystem::path("project") / "rock.gltf";
    EXPECT_EQ(ExternalGltfImageFile(model, "My%20Rock.png"), model.parent_path() / "My Rock.png");
    EXPECT_TRUE(ExternalGltfImageFile(model, "%2Fetc%2Frock.png").empty()) << "a root after the decode";
    EXPECT_TRUE(ExternalGltfImageFile(model, "http%3A%2F%2Fhost%2Frock.png").empty()) << "a URL after the decode";
    EXPECT_TRUE(ExternalGltfImageFile(model, "rock%00.png").empty()) << "a NUL after the decode";
}

// A triangle whose images name files by paths that are not UTF-8: a code page 1252 byte, a lone low surrogate and a
// percent escape of a code page 1252 byte.
constexpr std::string_view kNotUtf8ImageUriModel = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "images": [{"uri": "Caf)" "\xE9" R"(.png"}, {"uri": "Caf\ude00.png"}, {"uri": "Caf%E9.png"}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// A path that is not UTF-8 names no file: the load reads none for it, also not a file whose name holds U+FFFD, and the
// warning for each names the model.
TEST(GltfNames, AnImagePathThatIsNotUtf8IsRefusedWithAWarningThatNamesTheModel)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("gltf-image-not-utf8-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    std::ofstream(root / PathFromUtf8(std::string("Caf") + std::string(kReplaced) + ".png"), std::ios::binary) << "PNG";

    ModelAsset asset(GUID::Generate(), root / "rock.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kNotUtf8ImageUriModel), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(asset.GetEmbeddedImages().size(), 3u);
    for (size_t index = 0; index < 3; ++index)
        EXPECT_EQ(asset.GetEmbeddedImages()[index].Data.Size(), 0u) << "image " << index << " read a file";
    const size_t refusals = TestLog::CountLinesContaining(lines, "path that is not UTF-8");
    EXPECT_EQ(refusals, 3u) << "one warning for each path";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "rock.gltf"), refusals) << "each warning names the model";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

// A triangle whose second buffer names its file by `uri`, which the JSON holds as it is.
std::string ModelWithSecondBufferUri(std::string_view uri)
{
    return std::string(R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"},
              {"byteLength": 36, "uri": ")") + std::string(uri) + R"("}]
})";
}

// A buffer path that is not UTF-8 (a code page 1252 byte, a lone low surrogate, a percent escape of a code page 1252
// byte) names no file: the model does not load, also when a file whose name holds U+FFFD is there, and the refusal
// names the model, the buffer and the fix.
TEST(GltfNames, ABufferPathThatIsNotUtf8RefusesTheModelWithTheBufferAndTheFix)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("gltf-buffer-not-utf8-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const std::string replacedName = std::string("Caf") + std::string(kReplaced) + ".bin";
    std::ofstream(root / PathFromUtf8(replacedName), std::ios::binary) << std::string(36, '\0');

    for (const std::string_view uri : {std::string_view("Caf\xE9.bin"), std::string_view("Caf\\ude00.bin"),
                                       std::string_view("Caf%E9.bin")}) {
        ModelAsset asset(GUID::Generate(), root / "rock.gltf");
        std::vector<std::string> lines;
        {
            TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
            EXPECT_FALSE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(ModelWithSecondBufferUri(uri)),
                                                           FbxLoaderOptions{}))
                << uri << ": the model loads";
            Logger::Log::Flush();
        }
        const std::string refusal = TestLog::FirstLineContaining(lines, "not UTF-8");
        EXPECT_NE(refusal.find("rock.gltf' is not loaded: buffer 1 names its file by a path that is not UTF-8"),
                  std::string::npos)
            << uri << ": " << refusal;
        EXPECT_NE(refusal.find("the engine reads no file by that name. Rename the file"), std::string::npos)
            << uri << ": " << refusal;
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

// Two nodes whose names hold a \u0000 and a lone low surrogate.
constexpr std::string_view kNulAndLowSurrogateModel = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0, 1]}],
  "nodes": [{"mesh": 0, "name": "Nul \u0000 end"}, {"name": "Low \ude00 end"}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// A \u0000 and a lone low surrogate each read as one U+FFFD: the name keeps its end, and the warning names both nodes.
TEST(GltfNames, ANulAndALoneLowSurrogateEachReadAsOneReplacementCharacter)
{
    ModelAsset asset(GUID::Generate(), "nul.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kNulAndLowSurrogateModel), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    const Animation::SkeletonData* skeleton = SkeletonOf(asset);
    ASSERT_NE(skeleton, nullptr);
    EXPECT_TRUE(HasBone(*skeleton, std::string("Nul ") + std::string(kReplaced) + " end"));
    EXPECT_TRUE(HasBone(*skeleton, std::string("Low ") + std::string(kReplaced) + " end"));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "node 0"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "node 1"), 1u);
}

} // namespace
} // namespace GameEngine
