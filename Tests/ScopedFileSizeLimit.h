#pragma once

#ifndef _WIN32

#include <gtest/gtest.h>

#include <csignal>
#include <sys/resource.h>

namespace GameEngine::TestUtils
{

/// While this lives, no write of the process goes past `bytes` in a file: it fails as on a full disk, and no disk
/// fills. The limit is for every thread. Windows has no such limit.
class ScopedFileSizeLimit
{
  public:
    explicit ScopedFileSizeLimit(rlim_t bytes) : m_Handler(std::signal(SIGXFSZ, SIG_IGN))
    {
        EXPECT_EQ(getrlimit(RLIMIT_FSIZE, &m_Before), 0);
        rlimit limited = m_Before;
        limited.rlim_cur = bytes;
        EXPECT_EQ(setrlimit(RLIMIT_FSIZE, &limited), 0);
    }
    ~ScopedFileSizeLimit()
    {
        setrlimit(RLIMIT_FSIZE, &m_Before);
        std::signal(SIGXFSZ, m_Handler);
    }
    ScopedFileSizeLimit(const ScopedFileSizeLimit&) = delete;
    ScopedFileSizeLimit& operator=(const ScopedFileSizeLimit&) = delete;

  private:
    rlimit m_Before{};
    void (*m_Handler)(int);
};

} // namespace GameEngine::TestUtils

#endif
