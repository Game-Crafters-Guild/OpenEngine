#pragma once

#include <filesystem>
#include <iterator>
#include <system_error>
#include <utility>

namespace GameEngine::FileSystem
{

// The entries of one folder, not those below it, for a range-for. A listing that fails, also in the middle, ends the
// loop with its cause in `error`; a range-for over std::filesystem::directory_iterator throws there. Until the loop
// ends, `error` belongs to the walk.
class FolderEntries
{
  public:
    class Iterator
    {
      public:
        Iterator(std::filesystem::directory_iterator at, std::error_code& error)
            : m_At(std::move(at)), m_Error(&error)
        {
        }
        const std::filesystem::directory_entry& operator*() const { return *m_At; }
        Iterator& operator++()
        {
            m_At.increment(*m_Error);
            return *this;
        }
        bool operator==(std::default_sentinel_t) const
        {
            return *m_Error || m_At == std::filesystem::directory_iterator();
        }

      private:
        std::filesystem::directory_iterator m_At;
        std::error_code* m_Error;
    };

    FolderEntries(const std::filesystem::path& folder, std::error_code& error)
        : m_First(folder, error), m_Error(&error)
    {
    }
    Iterator begin() const { return {m_First, *m_Error}; }
    std::default_sentinel_t end() const { return {}; }

  private:
    std::filesystem::directory_iterator m_First;
    std::error_code* m_Error;
};

} // namespace GameEngine::FileSystem
