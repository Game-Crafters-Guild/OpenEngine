// The view blocks hold no full-world field: the view parameters and the camera block give the view, its inverse,
// the eye and the view-projection relative to the render origin only. 300 km out a full-world fp32 value steps by
// 31.25 mm. Reads the repository source (GE_RENDERER_REPO_ROOT), because a shader-only edit does not restage a copy.

#include <gtest/gtest.h>

#include "Types/FlatSet.h"

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace
{

// The removed fields of the view parameters, and the removed fields of the camera block.
const std::regex kFullWorldViewField(R"(\bge_(view|cameraPosWS|viewProj|prevViewProj|invView)\b)");
const std::regex kFullWorldCameraField(R"(\b(uV|uVP|uCameraPos)\b)");
// A camera block declaration: its body and the instance name after it.
const std::regex kCameraBlock(R"(uniform\s+CameraUBO\s*\{([^}]*)\}\s*(\w+)\s*;)");

// The folders that hold shader source, and the C++ folders that write shader text.
constexpr const char* kShaderRoots[] = {"Engine", "Apps", "Packages", "Tests"};
constexpr const char* kShaderTextWriters[] = {"Engine/Modules/Rendering/Source/ShaderGraph",
                                              "Engine/Modules/Rendering/Source/Materials/Shader"};

// Device-diagnostic fixtures with a camera block of their own, outside the render path. ubo_sample.frag: bound only by
// its own tests, with a struct of their own. ubo_nudge.vert: compiled by the build and loaded by no test or pass.
constexpr std::string_view kStandaloneCameraBlocks[] = {"ubo_nudge.vert", "ubo_sample.frag"};

std::filesystem::path RepositoryRoot()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    return std::filesystem::path(GE_RENDERER_REPO_ROOT);
#endif
}

std::string ReadFile(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

bool HasExtension(const std::filesystem::path& path, std::initializer_list<std::string_view> extensions)
{
    const std::string extension = path.extension().string();
    for (std::string_view candidate : extensions)
        if (extension == candidate)
            return true;
    return false;
}

bool IsShaderSource(const std::filesystem::path& path)
{
    return HasExtension(path, {".glsl", ".vert", ".frag", ".comp", ".mesh", ".task", ".slang"});
}

bool IsCppSource(const std::filesystem::path& path)
{
    return HasExtension(path, {".cpp", ".h"});
}

bool IsStandaloneCameraBlock(const std::filesystem::path& path)
{
    for (std::string_view name : kStandaloneCameraBlocks)
        if (path.filename().string() == name)
            return true;
    return false;
}

// Every file under the repository folder `root` that `accept` takes.
std::vector<std::filesystem::path> FilesUnder(const char* root, bool (*accept)(const std::filesystem::path&))
{
    std::vector<std::filesystem::path> files;
    const std::filesystem::path folder = RepositoryRoot() / root;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(folder))
        if (entry.is_regular_file() && accept(entry.path()))
            files.push_back(entry.path());
    return files;
}

std::vector<std::filesystem::path> ShaderSources()
{
    std::vector<std::filesystem::path> files;
    for (const char* root : kShaderRoots)
    {
        const std::vector<std::filesystem::path> found = FilesUnder(root, IsShaderSource);
        files.insert(files.end(), found.begin(), found.end());
    }
    return files;
}

// The instance names that the render path's camera blocks take (Cam, cam, ...).
GameEngine::FlatSet<std::string> CameraBlockInstanceNames(const std::vector<std::filesystem::path>& shaders)
{
    GameEngine::FlatSet<std::string> names;
    for (const std::filesystem::path& file : shaders)
    {
        if (IsStandaloneCameraBlock(file))
            continue;
        const std::string source = ReadFile(file);
        for (std::sregex_iterator it(source.begin(), source.end(), kCameraBlock), end; it != end; ++it)
            names.Insert((*it)[2].str());
    }
    return names;
}

// A read of a removed camera block field through any of the camera block's instance names.
std::regex CameraFieldRead(const GameEngine::FlatSet<std::string>& instanceNames)
{
    std::string alternatives;
    for (const std::string& name : instanceNames)
        alternatives += (alternatives.empty() ? "" : "|") + name;
    return std::regex(R"(\b()" + alternatives + R"()\s*\.\s*(uV|uVP|uCameraPos)\b)");
}

} // namespace

TEST(FullWorldViewFieldContract, NoShaderSourceNamesARemovedViewField)
{
    const std::vector<std::filesystem::path> shaders = ShaderSources();
    ASSERT_GT(shaders.size(), 100u) << "the shader roots were not found under " << RepositoryRoot().string();
    const GameEngine::FlatSet<std::string> instanceNames = CameraBlockInstanceNames(shaders);
    ASSERT_FALSE(instanceNames.Empty()) << "no camera block declaration was found";
    const std::regex cameraFieldRead = CameraFieldRead(instanceNames);
    for (const std::filesystem::path& file : shaders)
    {
        const std::string source = ReadFile(file);
        EXPECT_FALSE(std::regex_search(source, kFullWorldViewField))
            << file.string() << " names a removed view field";
        if (!IsStandaloneCameraBlock(file))
        {
            EXPECT_FALSE(std::regex_search(source, cameraFieldRead))
                << file.string() << " reads a removed camera block field";
        }
    }
}

TEST(FullWorldViewFieldContract, NoCameraBlockDeclaresAFullWorldField)
{
    const std::string fields =
        ReadFile(RepositoryRoot() / "Engine/Modules/Rendering/Shaders/Includes/camera_ubo_fields.glsl");
    ASSERT_FALSE(fields.empty()) << "cannot read camera_ubo_fields.glsl";
    EXPECT_FALSE(std::regex_search(fields, kFullWorldCameraField)) << "camera_ubo_fields.glsl";

    size_t declarations = 0;
    for (const std::filesystem::path& file : ShaderSources())
    {
        if (IsStandaloneCameraBlock(file))
            continue;
        const std::string source = ReadFile(file);
        for (std::sregex_iterator it(source.begin(), source.end(), kCameraBlock), end; it != end; ++it)
        {
            ++declarations;
            const std::string body = (*it)[1].str();
            EXPECT_FALSE(std::regex_search(body, kFullWorldCameraField))
                << file.string() << " declares a removed camera block field";
        }
    }
    EXPECT_GT(declarations, 0u) << "no camera block declaration was found";
}

TEST(FullWorldViewFieldContract, NoGeneratedShaderTextNamesARemovedViewField)
{
    const std::regex cameraFieldRead = CameraFieldRead(CameraBlockInstanceNames(ShaderSources()));
    size_t scanned = 0;
    for (const char* root : kShaderTextWriters)
    {
        for (const std::filesystem::path& file : FilesUnder(root, IsCppSource))
        {
            const std::string source = ReadFile(file);
            ++scanned;
            EXPECT_FALSE(std::regex_search(source, kFullWorldViewField))
                << file.string() << " names a removed view field";
            EXPECT_FALSE(std::regex_search(source, cameraFieldRead))
                << file.string() << " writes a read of a removed camera block field";
        }
    }
    EXPECT_GT(scanned, 0u) << "the shader text writers were not found under " << RepositoryRoot().string();
}
