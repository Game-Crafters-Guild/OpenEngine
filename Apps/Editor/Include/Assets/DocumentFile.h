#pragma once

#include "AssetCore/GUID.h"
#include "AssetCore/AssetFileContent.h"
#include "Assets/AssetFileLook.h"
#include "Assets/FollowedAssetPath.h"
#include "Types/Types.h"

#include <filesystem>
#include <optional>
#include <span>
#include <string>

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::Editor
{

/// What a save of a document did.
enum class DocumentSave : uint8
{
    Saved,
    /// The file has a text that the document does not know: a pull or another program wrote it. The save wrote nothing.
    /// AskAboutChangedFile asks the user, and DocumentFile::AcceptChange lets the next save replace that text.
    ChangedOnDisk,
    Failed,
};

/// The file of a document that holds its unsaved edits apart from the file, such as a graph: where the file is
/// (FollowedAssetPath), and what it held when the document last read or wrote it. A save asks FindWhatStopsASave first, so
/// it does not replace a text that came from outside the editor. Main thread only.
class DocumentFile
{
  public:
    /// The document has read nothing yet: NoteRead tells what it shows. Without `assets`, no move is seen.
    DocumentFile(const std::filesystem::path& path, AssetManager* assets);

    /// The path of the file, also after a move of the file.
    std::filesystem::path GetPath() const { return m_Path.Get(); }
    /// True when `file` is the file of the document, and not another file that took the name of the deleted one.
    bool IsFor(const std::filesystem::path& file) const { return m_Path.IsFor(file) && !IsTakenByAnotherFile(); }
    bool IsTakenByAnotherFile() const { return m_Path.IsTakenByAnotherFile(); }

    /// The document shows `content` now, which it read from the file. Read the content before the document's own read, so
    /// that a write between the two counts as a change.
    void NoteRead(std::optional<AssetFileContent> content);
    /// The document wrote `content` into the file. When another program had deleted the file, the log says that the save made
    /// it again.
    void NoteWritten(const AssetFileContent& content);

    /// What a save returns in place of a write; empty when it may write. ChangedOnDisk when the file has another text than
    /// the document knows. Failed, with the fix in `outError`, when the file does not read now or another file has its
    /// name. A file that is gone stops no save: it holds nothing that the save would replace.
    std::optional<DocumentSave> FindWhatStopsASave(std::string& outError);
    /// The user chose to replace the text that the last FindWhatStopsASave found. A newer text stops the next save again.
    void AcceptChange() { m_Content = m_Found; }

    /// Begins a look at the file when `changed`, the batch of AssetManager::FilesChanged, names it.
    void NoteFilesChanged(const AssetManager& assets, std::span<const GUID> changed);
    /// True from such a report until FindsNewText has the result.
    bool LooksAtFile() const { return m_Look.IsActive(); }
    /// Once per frame while LooksAtFile. True when the file has a text that the document does not know (AssetFileLook). A
    /// document without unsaved edits then reads it. For one with unsaved edits, leave the look for later.
    bool FindsNewText();

  private:
    FollowedAssetPath m_Path;
    std::optional<AssetFileContent> m_Content; // empty: the file was not there
    std::optional<AssetFileContent> m_Found; // by the last FindWhatStopsASave
    AssetFileLook m_Look;
};

} // namespace GameEngine::Editor
