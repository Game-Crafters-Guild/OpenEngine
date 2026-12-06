#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <string>
#include "Engine/Build/CancellableShellProcess.h"
#include "StagedTestPaths.h"
#include "TestUtils.h"
#include "Types/PathUtils.h"

using nlohmann::json;
using namespace GameEngine::Rendering;

TEST(ShaderReflectCLI, EmitsSpecConstantsInShaderDesc) {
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

    // Input SPIR-V (compute). The blob is produced by the CompileShaders
    // dependency into the build output shader dir; a miss here is a build
    // regression, not an environment condition.
    fs::path csPath;
    ASSERT_TRUE(GameEngine::Rendering::Tests::ResolveShaderPath("spec_constants.comp.spv", csPath))
        << "spec_constants.comp.spv not found in CompileShaders output";
    const std::string csAbs = GameEngine::PathToUtf8(fs::absolute(csPath));

    // Run CLI to emit .shaderdesc JSON. A file of an earlier run must not pass as the output of this run.
    const char* outPath = "spec_constants_cli.shaderdesc";
    fs::remove(outPath);
    const GameEngine::ShellProcessResult run =
        GameEngine::RunProcessCaptured(GameEngine::PathToUtf8(exePath), {"--cs", csAbs, "--out", outPath});
    ASSERT_EQ(run.exitCode, 0) << run.output;

    // Parse and validate. The reflection JSON carries specConstants at top level.
    std::ifstream f(outPath); ASSERT_TRUE(f.good()); json j; f >> j;
    ASSERT_TRUE(j.contains("specConstants"));
    auto a = j["specConstants"];
    bool id0=false, id1=false; for (auto& sc : a) { uint32_t id = sc.value("id", 9999u); if (id==0) id0=true; if (id==1) id1=true; }
    EXPECT_TRUE(id0); EXPECT_TRUE(id1);
#endif
}

