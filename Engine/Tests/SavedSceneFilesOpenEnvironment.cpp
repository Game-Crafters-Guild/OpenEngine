// Puts each scene and prefab file that a test of this program saves through the checks of the loader: the parser, the
// includes and ValidateDocument. A save that would replace a good file with one that does not open fails its test, and
// so does a save of a line that no load reads.

#include "Scene/KeptSceneLines.h"
#include "Scene/SavedSceneFileTesting.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

using namespace GameEngine;

namespace
{

void ExpectThatEachLineIsRead(const Scene::SceneDoc::UnreadLines& unreadLines, const std::string& text)
{
    for (const auto& [number, line] : unreadLines)
        ADD_FAILURE() << "No load reads line " << number << " of the saved file, '" << line << "'\n" << text;
}

void ExpectThatTheFileOpens(const std::filesystem::path& file, const Scene::SceneWriteOptions& options)
{
    std::string text;
    ASSERT_TRUE(Scene::ReadTextFile(file, text));
    Scene::SceneReadOptions readOptions;
    readOptions.AssetResolver = options.assetResolver;
    readOptions.AssetRootOverride = options.assetRootOverride;
    Scene::SceneDoc document;
    std::string error;
    std::filesystem::path errorFile;
    int line = 0;
    // The [include] lines of a backup are those of its scene.
    const std::filesystem::path& includer =
        options.backupOf.empty() || !options.keptLines ? file : options.keptLines->File;
    const bool isParsed = Scene::ParseDocument(includer, text, document, &error, &line);
    for (const Scene::SceneDoc::Entity& entity : document.entities)
        ExpectThatEachLineIsRead(entity.unreadLines, text);
    for (const Scene::SceneDoc::PrefabInstanceSection& instance : document.prefabInstances)
        ExpectThatEachLineIsRead(instance.unreadLines, text);
    EXPECT_TRUE(isParsed &&
                Scene::ExpandDocumentIncludes(file, readOptions, document, &error, &errorFile, &line) &&
                Scene::ValidateDocument(document, &error, &line))
        << "The saved file does not open, line " << line << ": " << error << "\n" << text;
}

class SavedSceneFilesOpen : public testing::Environment
{
public:
    void SetUp() override { Scene::SetSavedSceneFileCheckForTesting(&ExpectThatTheFileOpens); }
    void TearDown() override { Scene::SetSavedSceneFileCheckForTesting(nullptr); }
};

const testing::Environment* const s_SavedSceneFilesOpen =
    testing::AddGlobalTestEnvironment(new SavedSceneFilesOpen);

} // namespace
