#pragma once

#include "UndoRedo/IEditorCommand.h"

#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace GameEngine::Editor
{
/// The create of a text file as one undo step: Undo deletes the file, and Redo writes it again. The creator writes
/// the file through Write first and records the command only when the write worked. A Redo that cannot write the
/// file is refused, so the history keeps the create undone.
class CreateTextFileCommand final : public IEditorCommand
{
  public:
    CreateTextFileCommand(std::string displayName, std::filesystem::path path, std::string contents)
        : m_Name(std::move(displayName)), m_Path(std::move(path)), m_Contents(std::move(contents))
    {
    }

    const char* GetName() const override { return m_Name.c_str(); }

    void Do() override { WriteOrLog(); }
    void Undo() override { RemoveFile(); }
    void Redo() override { WriteOrLog(); }
    ReplayResult TryRedo() override { return WriteOrLog() ? ReplayResult::Written : ReplayResult::Refused; }

    /// Writes the contents to the path and makes its folders. False when the file could not be written whole; no
    /// part of the file stays then, and `reason` holds the system's reason.
    bool Write(std::string& reason) const
    {
        if (m_Path.empty())
        {
            reason = "the file has no path";
            return false;
        }

        std::error_code ec;
        std::filesystem::create_directories(m_Path.parent_path(), ec);

        // The stream gives no error code; the C runtime sets errno when the open or the write fails.
        errno = 0;
        std::ofstream out(m_Path, std::ios::binary | std::ios::trunc);
        if (!out.is_open())
        {
            reason = FileSystem::StreamFailureReason("the file could not be opened for writing");
            return false;
        }
        out << m_Contents;
        out.close();
        if (out.fail())
        {
            reason = FileSystem::StreamFailureReason("the file could not be written whole");
            RemoveFile();
            return false;
        }
        return true;
    }

  private:
    bool WriteOrLog() const
    {
        std::string reason;
        if (Write(reason))
            return true;
        Logger::Log::Error("{}: could not write '{}': {}. Make sure that you can write to the folder and that the "
                           "disk has free space, then try again.",
                           m_Name, m_Path.string(), reason);
        return false;
    }

    void RemoveFile() const
    {
        if (m_Path.empty())
            return;
        std::error_code ec;
        (void)std::filesystem::remove(m_Path, ec);
    }

    std::string m_Name;
    std::filesystem::path m_Path;
    std::string m_Contents;
};

} // namespace GameEngine::Editor
