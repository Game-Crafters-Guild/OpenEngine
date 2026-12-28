#pragma once

#if defined(_WIN32)

#include <cstdint>
#include <filesystem>

namespace GameEngine::TestUtils
{

/// What the holder of a file range denies to every other handle.
enum class HeldAccess
{
    Write,
    ReadAndWrite,
};

/// Denies `denied` to the bytes of a file from `offset` on, and a replace of the file, as another program
/// that holds the file does. Windows only: other platforms lock by advice, which a write does not obey.
class ScopedFileRangeHold
{
  public:
    ScopedFileRangeHold(const std::filesystem::path& path, std::uint64_t offset,
                        HeldAccess denied = HeldAccess::Write);
    ~ScopedFileRangeHold();

    ScopedFileRangeHold(const ScopedFileRangeHold&) = delete;
    ScopedFileRangeHold& operator=(const ScopedFileRangeHold&) = delete;

    /// False when the file could not be opened or the range could not be locked.
    bool IsHeld() const { return m_Held; }

  private:
    void* m_Handle = nullptr;
    std::uint64_t m_Offset = 0;
    bool m_Held = false;
};

} // namespace GameEngine::TestUtils

#endif
