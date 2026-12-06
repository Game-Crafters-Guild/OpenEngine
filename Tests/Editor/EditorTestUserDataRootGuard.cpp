// Gives an EditorTests run an editor user-data root (GE_EDITOR_USER_DATA_ROOT) of its own: a new folder under the
// temp folder for the whole process, whatever root the caller named, so that no test reads or writes the user's
// editor folder. A test that ends with another root fails, and the next test starts under the run's root again.
#include "../TestEnvVar.h"
#include "../TestTempDir.h"
#include "Editor/EditorPaths.h"
#include "Types/PathUtils.h"

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

#include <gtest/gtest.h>

namespace
{
namespace fs = std::filesystem;

constexpr const char* kUserDataRootVariable = "GE_EDITOR_USER_DATA_ROOT";
constexpr const char* kRunRootPrefix = "EditorTests_user_data";

// A new folder name under the temp folder, with no folder: the first write of a test makes it. So a death-test child,
// which starts the suite again and ends without destructors, leaves no empty folder behind.
fs::path MakeRunRootName()
{
    const fs::path root = GameEngine::TestUtils::MakeUniqueTempDirectory(kRunRootPrefix);
    std::error_code error;
    fs::remove(root, error);
    return root;
}

class EditorTestUserDataRootGuard : public ::testing::EmptyTestEventListener
{
  public:
    EditorTestUserDataRootGuard()
        : m_Root(MakeRunRootName())
    {
        PointTheVariableAtTheRoot();
        if (const char* root = std::getenv(kUserDataRootVariable))
            m_RootText = root;
    }

    ~EditorTestUserDataRootGuard() override
    {
        m_Variable.reset();
        std::error_code error;
        fs::remove_all(m_Root, error);
    }

    void OnTestEnd(const ::testing::TestInfo&) override
    {
        const char* root = std::getenv(kUserDataRootVariable);
        if (root && m_RootText == root)
            return;
        ADD_FAILURE() << "The test left " << kUserDataRootVariable << (root ? std::string(" at ") + root : " unset")
                      << ". Without this check, the tests after it read and write "
                      << (root ? "that folder" : "the user's own editor folder")
                      << ". Set the root for a test with ScopedEditorUserDataRoot, which puts back the root it found ("
                      << m_RootText << ").";
        PointTheVariableAtTheRoot();
    }

  private:
    void PointTheVariableAtTheRoot()
    {
        m_Variable.reset();
        m_Variable.emplace(kUserDataRootVariable, GameEngine::PathToUtf8(m_Root));
    }

    fs::path m_Root;
    std::optional<GameEngine::Testing::ScopedEnvVar> m_Variable;
    std::string m_RootText;
};

// GTest owns the guard and deletes it at exit, after the static objects that the tests made, so that their last
// writes also go to the run's root.
bool AppendEditorTestUserDataRootGuard()
{
    ::testing::UnitTest::GetInstance()->listeners().Append(new EditorTestUserDataRootGuard());
    return true;
}

[[maybe_unused]] const bool s_EditorTestUserDataRootGuardAppended = AppendEditorTestUserDataRootGuard();

} // namespace

// A run keeps the editor's preferences in a folder of its own under the temp folder, also when the caller names
// another root or none.
TEST(EditorTestUserDataRootGuard, TheRunKeepsTheEditorsPreferencesInAFolderOfItsOwnUnderTheTempFolder)
{
    const fs::path preferences = GameEngine::Editor::GetEditorGlobalPaths().preferencesFile;
    EXPECT_EQ(preferences.parent_path().parent_path(), fs::canonical(fs::temp_directory_path()));
    EXPECT_TRUE(preferences.parent_path().filename().string().starts_with(kRunRootPrefix));
}
