#pragma once

#include "ScopedAccessDenied.h"

#include <filesystem>

// Denies the user who runs the test the creation of files and folders in a folder while it lives.
// The platform headers stay in ScopedNewFilesDenied.cpp: <windows.h> declares a global GUID, which makes the engine's
// GUID ambiguous in a file that says `using namespace GameEngine;`.
class ScopedNewFilesDenied
{
  public:
    explicit ScopedNewFilesDenied(std::filesystem::path folder);

    // False when the entry could not be set.
    bool IsDenied() const { return m_Folder.IsDenied(); }

  private:
    ScopedAccessDenied m_Folder;
};
