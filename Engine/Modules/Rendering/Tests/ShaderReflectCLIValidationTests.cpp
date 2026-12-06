#include <gtest/gtest.h>
#include <filesystem>
#include <string>
#include "Engine/Build/CancellableShellProcess.h"
#include "Rendering/Common/Utils.h"
#include "StagedTestPaths.h"
#include "TestUtils.h"
#include "Types/PathUtils.h"

using namespace GameEngine::Rendering;

TEST(ShaderReflectCLIValidation, FailsOnDescriptorConflict) {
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

    // Use conflict shaders (set0,binding0 UBO vs sampler)
    const fs::path vs = fs::absolute(Utils::ResolveShaderPath("conflict_vs.vert.spv"));
    const fs::path fs_ = fs::absolute(Utils::ResolveShaderPath("conflict_fs.frag.spv"));
    ASSERT_TRUE(fs::exists(vs)) << GameEngine::PathToUtf8(vs);
    ASSERT_TRUE(fs::exists(fs_)) << GameEngine::PathToUtf8(fs_);

    // A nonzero exit code alone does not prove that the tool ran: a failed start
    // is also nonzero. The tool's diagnostic in the captured output is the proof.
    const GameEngine::ShellProcessResult run = GameEngine::RunProcessCaptured(
        GameEngine::PathToUtf8(exePath),
        {"--vs", GameEngine::PathToUtf8(vs), "--fs", GameEngine::PathToUtf8(fs_), "--out", "conflict.shaderdesc"});
    EXPECT_NE(run.exitCode, 0) << "CLI should fail validation on conflicts; output:\n" << run.output;
    EXPECT_NE(run.output.find("DescriptorConflict"), std::string::npos)
        << "expected the tool's conflict diagnostic (proves it actually ran); got:\n" << run.output;
#endif
}
