#include "CompileServerTestHost.h"
#include "HotReloadTestWorkspace.h"
#include "Jobs/HotReloadTasks.h"
#include "Jobs/HotReloadTestHooks.h"
#include "Jobs/CompileServerUtil.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"
#include <filesystem>
#include <fstream>

#include <gtest/gtest.h>

using namespace GameEngine;

TEST(HotReloadPipelineCompileServerIntegration, TheDefaultCompilerBuildsThroughTheCompileServer) {
#ifndef _WIN32
    GTEST_SKIP() << "Compile server integration test is Windows-only in this environment";
#endif

#ifdef _WIN32
    // Arrange workspace with a simple C# file
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_Pipeline_CS_Integration"));
    {
        std::ofstream source(workspace.Path() / "Foo.cs");
        source << "public static class Foo { public static int Smoke(){ return 1; } }";
    }

    const auto assemblyPath = WorkspaceAssemblyPath(workspace.Path());

    // Start the server on the pipe that the compiler computes for the workspace
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(ComputeCompileServerPipeName(workspace.Path())))
        << "The compile server host did not start; the log names the folder that was searched. The "
           "StageHotReloadPipelineCompileServerHost target stages the host beside this suite.";

    // Ensure CompileServer is enabled (it is the default unless explicitly disabled)
    const Testing::ScopedEnvVar compileServerEnabled("GE_DISABLE_COMPILE_SERVER", "0");
    ResetLastDefaultCompilerSelection();

    // Build pipeline (default compiler should pick CompileServer)
    auto pool = std::make_shared<JobSystem::WorkStealingThreadPool>(4);
    JobSystem::JobChannel compiles(*pool, JobSystem::JobChannelDesc{.Name = "Script compiles", .MaxRunning = 1});
    HotReloadPipeline pipeline(*pool, compiles);

    auto result = pipeline.ExecuteAsync(assemblyPath.string());
    auto status = result.wait_for(std::chrono::seconds(30));
    ASSERT_EQ(status, std::future_status::ready) << "Pipeline did not complete in time";

    const auto stats = result.get();
    EXPECT_TRUE(WasLastDefaultCompilerServer()) << "Expected CompileServerCompiler to be selected";
    EXPECT_TRUE(stats.success) << "The pipeline must compile through the server: " << stats.errorMessage;
    EXPECT_TRUE(std::filesystem::exists(assemblyPath)) << "A successful compile writes the assembly to " << assemblyPath;
#endif
}
