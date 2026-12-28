#pragma once

#include "ScopedAccessDenied.h"

#include <filesystem>

// While it lives, the system does not tell the user who runs the test if `file` exists: std::filesystem::exists gives
// an error. Windows reads the facts of a file from the file or from the list of its folder, so both are denied there.
class ScopedFileFactsDenied
{
  public:
    explicit ScopedFileFactsDenied(const std::filesystem::path& file);

    // False when an entry could not be set.
    bool IsDenied() const;

  private:
#if defined(_WIN32)
    ScopedAccessDenied m_File;
#endif
    ScopedAccessDenied m_Folder;
};
