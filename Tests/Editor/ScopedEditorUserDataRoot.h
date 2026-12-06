#pragma once

#include "../TestEnvVar.h"
#include "Types/PathUtils.h"

#include <filesystem>

// Points GE_EDITOR_USER_DATA_ROOT (editor preferences and caches) at `root` for its lifetime. On destruction it puts
// back the root it found, also when an ASSERT leaves the test early.
class ScopedEditorUserDataRoot
{
  public:
    explicit ScopedEditorUserDataRoot(const std::filesystem::path& root)
        : m_Variable("GE_EDITOR_USER_DATA_ROOT", GameEngine::PathToUtf8(root))
    {
    }

  private:
    GameEngine::Testing::ScopedEnvVar m_Variable;
};
