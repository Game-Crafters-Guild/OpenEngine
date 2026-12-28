#pragma once

#include <clocale>
#include <string>

namespace GameEngine::TestUtils
{

/// Sets a C locale with a comma as the decimal separator for the lifetime of the scope, and restores the locale before
/// it on destruction. Applied() is false when the machine has no such locale.
class ScopedCommaLocale
{
  public:
    ScopedCommaLocale() : m_Previous(std::setlocale(LC_ALL, nullptr))
    {
        // German, in the spellings of the platforms.
        for (const char* name : {"de-DE", "de_DE.UTF-8", "de_DE", "German_Germany.1252"})
        {
            if (std::setlocale(LC_ALL, name))
            {
                m_Applied = true;
                return;
            }
        }
    }

    ~ScopedCommaLocale() { std::setlocale(LC_ALL, m_Previous.c_str()); }

    ScopedCommaLocale(const ScopedCommaLocale&) = delete;
    ScopedCommaLocale& operator=(const ScopedCommaLocale&) = delete;

    bool Applied() const { return m_Applied; }

  private:
    std::string m_Previous;
    bool m_Applied = false;
};

} // namespace GameEngine::TestUtils
