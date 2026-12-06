#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include "Engine/Build/CancellableShellProcess.h"
#include "StagedTestPaths.h"
#include "TestUtils.h"
#include "Types/PathUtils.h"

using nlohmann::json;
using namespace GameEngine::Rendering;

TEST(ShaderReflectCLI, EmitsPushConstantIdsInShaderDesc) {
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#else
    namespace fs = std::filesystem;

    // Locate the ShaderReflect CLI relative to THIS test binary, never the cwd:
    // tests stage to bin/<config>/Tests/, tools to the canonical
    // bin/<config>/Tools/ (see cmake/OutputLayout.cmake).
    const fs::path exePath =
        GameEngine::TestPaths::ExecutableDirectory().parent_path() / "Tools" / GE_SHADER_REFLECT_FILENAME;
    ASSERT_TRUE(fs::exists(exePath)) << "ShaderReflect not staged relative to test binary: " << GameEngine::PathToUtf8(exePath);

    // Input SPIR-V (compute shader with push constants). The blob is produced by
    // the CompileShaders dependency into the build output shader dir; a miss here
    // is a build regression, not an environment condition.
    fs::path csPath;
    ASSERT_TRUE(GameEngine::Rendering::Tests::ResolveShaderPath("pc_compute.comp.spv", csPath))
        << "pc_compute.comp.spv not found in CompileShaders output";
    const std::string csAbs = GameEngine::PathToUtf8(fs::absolute(csPath));

    // Run CLI to emit .shaderdesc JSON. A file of an earlier run must not pass as the output of this run.
    const char* outPath = "pc_compute_cli.shaderdesc";
    fs::remove(outPath);
    const GameEngine::ShellProcessResult run =
        GameEngine::RunProcessCaptured(GameEngine::PathToUtf8(exePath), {"--cs", csAbs, "--out", outPath});
    ASSERT_EQ(run.exitCode, 0) << run.output;

    // Parse and validate. The reflection JSON carries pushConstants at top level.
    std::ifstream f(outPath); ASSERT_TRUE(f.good()); json j; f >> j;
    ASSERT_TRUE(j.contains("pushConstants"));
    auto a = j["pushConstants"];
    ASSERT_FALSE(a.empty()) << "pc_compute declares a push-constant block; reflection emitted none";
    // Expect ids present and contiguous starting at 0
    std::vector<uint32_t> ids;
    for (auto& pc : a) {
        ASSERT_TRUE(pc.contains("id"));
        ids.push_back(pc.value("id", 9999u));
    }
    std::sort(ids.begin(), ids.end());
    for (size_t i = 0; i < ids.size(); ++i) {
        EXPECT_EQ(ids[i], static_cast<uint32_t>(i));
    }
#endif
}

