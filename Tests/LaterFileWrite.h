#pragma once

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <system_error>

namespace GameEngine::TestUtils
{

// Lives while a test writes `file` as another program does a moment later, and gives the file a later write time than
// it had. The clock of a disk goes in steps (4 ms on Linux), and two texts of one step and one size look the same.
class LaterFileWrite
{
  public:
    explicit LaterFileWrite(const std::filesystem::path& file) : m_File(file)
    {
        std::error_code noFile;
        m_TimeBefore = std::filesystem::last_write_time(m_File, noFile);
        m_WasThere = !noFile;
    }

    ~LaterFileWrite()
    {
        std::error_code error;
        if (!m_WasThere || std::filesystem::last_write_time(m_File, error) > m_TimeBefore)
            return;
        if (!error)
            std::filesystem::last_write_time(m_File, m_TimeBefore + std::chrono::milliseconds(10), error);
        EXPECT_FALSE(error) << m_File << ": " << error.message();
    }

    LaterFileWrite(const LaterFileWrite&) = delete;
    LaterFileWrite& operator=(const LaterFileWrite&) = delete;

  private:
    std::filesystem::path m_File;
    std::filesystem::file_time_type m_TimeBefore{};
    bool m_WasThere = false;
};

} // namespace GameEngine::TestUtils
