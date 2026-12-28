// Test seam of WriteSceneFile. It stays off the public scene headers.

#pragma once

#include <filesystem>

namespace GameEngine::Scene
{

struct SceneWriteOptions;

using SavedSceneFileCheck = void (*)(const std::filesystem::path& file, const SceneWriteOptions& options);

/// Calls `check` with each file that WriteSceneFile puts in place, on the thread of the save. Null calls nothing.
/// Returns the check before it.
SavedSceneFileCheck SetSavedSceneFileCheckForTesting(SavedSceneFileCheck check);

/// Turns the check off while it exists. The check allocates on the thread of the save, so a test that denies an
/// allocation of a save holds one.
class ScopedSavedSceneFileCheckOff
{
  public:
    ScopedSavedSceneFileCheckOff() : m_Check(SetSavedSceneFileCheckForTesting(nullptr)) {}
    ~ScopedSavedSceneFileCheckOff() { SetSavedSceneFileCheckForTesting(m_Check); }

    ScopedSavedSceneFileCheckOff(const ScopedSavedSceneFileCheckOff&) = delete;
    ScopedSavedSceneFileCheckOff& operator=(const ScopedSavedSceneFileCheckOff&) = delete;

  private:
    SavedSceneFileCheck m_Check;
};

} // namespace GameEngine::Scene
