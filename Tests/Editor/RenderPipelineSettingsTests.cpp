// The active render pipeline setting of a project: the path the Editor writes is the path it reads back.

#include <gtest/gtest.h>

#include "Editor/Settings/Render/RenderPipelineSettings.h"
#include "Editor/Settings/SettingsStore.h"
#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <string>

namespace GameEngine::Editor
{
namespace
{

class RenderPipelineSettingsTests : public EditorTesting::SharedEditorEngineTest
{
  protected:
    TestUtils::ScopedTempDir ProjectRoot{TestUtils::MakeUniqueTempDirectory("RenderPipelineSettingsTests")};
};

} // namespace

// A pipeline in a folder of four Hebrew letters, named with a CJK letter and four Hebrew letters, which no single-byte
// Windows code page holds together: the setting holds the path as UTF-8, and the project reads the same path back.
// Through the code page, the write throws or the read gives other characters.
TEST_F(RenderPipelineSettingsTests, AnActivePipelineNamedOutsideTheCodePageIsReadBackAsWritten)
{
    const std::string relative = "RenderPipelines/\xD7\x90\xD7\x91\xD7\x92\xD7\x93/"
                                 "\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D.rendergraph";
    SettingsStore store = OpenProjectSettings(ProjectRoot.Path());
    (void)store.Load();
    ASSERT_TRUE(PersistActiveRenderPipelinePathToProjectSettings(store, PathFromUtf8(relative), "test"));

    SettingsStore reread = OpenProjectSettings(ProjectRoot.Path());
    ASSERT_TRUE(reread.Load());
    EXPECT_EQ(reread.Json()["rendering"]["activeRenderPipeline"], relative);
    EXPECT_EQ(PathToUtf8(LoadActiveRenderPipelinePathFromProjectSettings(ProjectRoot.Path())), relative);
}

} // namespace GameEngine::Editor
