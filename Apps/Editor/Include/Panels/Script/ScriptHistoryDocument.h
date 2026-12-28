#pragma once

#include "AssetCore/AssetFileContent.h"
#include "Assets/FollowedAssetPath.h"
#include "Core/Engine.h"
#include "Events/Event.h"

#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
/// Script text belongs to its document even when no editor view is bound to it.
class ScriptHistoryDocument
{
public:
    static std::shared_ptr<ScriptHistoryDocument> Open(const std::filesystem::path& path, const std::string& diskText)
    {
        static std::vector<std::weak_ptr<ScriptHistoryDocument>> documents;
        std::erase_if(documents, [](const auto& document) { return document.expired(); });
        for (const auto& held : documents)
        {
            if (auto document = held.lock(); document && document->IsFor(path))
            {
                document->ReconcileDiskText(diskText);
                return document;
            }
        }
        auto document = std::make_shared<ScriptHistoryDocument>(path, diskText);
        documents.push_back(document);
        return document;
    }

    ScriptHistoryDocument(std::filesystem::path path, const std::string& diskText)
        : m_Path(std::move(path), EngineCore::GetInstance().TryGetAssetManager()), m_Text(diskText),
          m_SavedText(diskText)
    {
    }

    /// The path of the script, also after a move of its file.
    std::filesystem::path GetPath() const { return m_Path.Get(); }
    const std::string& GetText() const { return m_Text; }
    const std::string& GetSavedText() const { return m_SavedText; }
    bool IsDirty() const { return m_Text != m_SavedText; }
    /// Whether saving local edits requires confirmation of disk changes.
    bool HasDiskConflict() const { return m_HasDiskConflict; }
    void SetText(std::string text)
    {
        m_Text = std::move(text);
        if (!IsDirty())
            m_HasDiskConflict = false;
    }
    void MarkSaved()
    {
        m_Path.TakeFileAtPath();
        m_SavedText = m_Text;
        m_HasDiskConflict = false;
    }
    /// Adopt disk changes while preserving unsaved local text.
    void ReconcileDiskText(const std::string& diskText)
    {
        m_Path.TakeFileAtPath();
        if (diskText == m_SavedText)
            return;
        // Only the line ends changed: git does that, and a save loses nothing.
        const bool isSameText = AssetFileContentOf(diskText) == AssetFileContentOf(m_SavedText);
        if (!IsDirty())
            m_Text = diskText;
        m_SavedText = diskText;
        m_HasDiskConflict = IsDirty() && (m_HasDiskConflict || !isSameText);
        m_Changed.Invoke();
    }
    /// Acknowledge disk changes only if they match the last observed contents.
    bool AcceptDiskChanges(const std::string& expectedDiskText)
    {
        if (m_SavedText != expectedDiskText)
            return false;
        m_HasDiskConflict = false;
        m_Changed.Invoke();
        return true;
    }
    Event<>& Changed() { return m_Changed; }

private:
    // A link gives one script two paths, so the file system answers when the names differ.
    bool IsFor(const std::filesystem::path& script) const
    {
        std::error_code error;
        return m_Path.IsFor(script) || std::filesystem::equivalent(GetPath(), script, error);
    }

    FollowedAssetPath m_Path;
    std::string m_Text;
    std::string m_SavedText;
    bool m_HasDiskConflict = false;
    Event<> m_Changed;
};
} // namespace GameEngine::Editor
