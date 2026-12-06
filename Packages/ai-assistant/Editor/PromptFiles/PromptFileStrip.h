#pragma once

#include "PromptFiles/PromptFile.h"
#include "Providers/IAgentProvider.h"

#include "Platform/Clipboard.h"
#include "UI/UIElement.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{
struct PromptFileItemLook;
struct PromptFileLoad;
class ScrollView;

/// The files for the next prompt, one item each, above the prompt (`<PromptFileStrip>` in
/// PromptPanel.uxml). Each file is read on a job (PromptFiles::Load), and its item says
/// "Reading..." until the read lands. UI thread only.
class PromptFileStrip final : public UIElement
{
public:
    /// Asks the user for files: the system dialog in the panel, a stand-in in tests.
    using PickFiles = std::function<std::vector<std::filesystem::path>()>;
    /// Reads the image on the clipboard, at most `maxBytes` of it: Platform::ReadClipboardImage in the
    /// panel, a stand-in in tests.
    using ReadClipboardImage = std::function<Platform::ClipboardImage(std::size_t maxBytes)>;
    /// Shows a line on the panel's status line.
    using ShowStatus = std::function<void(const std::string&)>;

    PromptFileStrip();
    /// Deletes the picture files of the pasted images still in the strip.
    ~PromptFileStrip() override;

    /// `scroll` holds the strip (hidden while empty), `jobs` runs the reads, `projectRoot` spells BlockPath,
    /// `pasteFolder` takes the pasted images' pictures; `pick`, `clipboard` and `status` serve Pick, PasteImage
    /// and the refusals. Add, Pick and PasteImage do nothing before Bind.
    void Bind(ScrollView& scroll, JobSystem::WorkStealingThreadPool& jobs, std::filesystem::path projectRoot,
              std::filesystem::path pasteFolder, PickFiles pick, ReadClipboardImage clipboard, ShowStatus status);

    /// Starts to read each path, a file or a folder, unless the path is not valid text (its name or
    /// a folder above it), it is in the strip already, or the strip holds PromptFiles::kMaxFiles.
    /// The refusals of one call show on one line.
    void Add(std::span<const std::filesystem::path> paths);
    /// Adds the files the user picks.
    void Pick();
    /// Adds the image on the clipboard as "Pasted image N.png", converted and checked on a job as a
    /// picked image is (PromptFiles::FromClipboard), or shows why it cannot. False when the clipboard
    /// holds no image, so that the paste does what it does without one.
    bool PasteImage();

    /// The files read so far, in the order they were added.
    std::vector<PromptFile> Files() const;
    /// A file is still being read; a prompt waits for it.
    bool IsLoading() const;
    /// Takes the selected connection's capabilities: a folder item shows the warning mark while the
    /// connection cannot read the project's files, an image it cannot take is not added, and
    /// SendRefusal checks against them.
    void FollowConnection(const ProviderCapabilities& capabilities);
    /// Why the prompt cannot be sent with these files over the followed connection: a file is still
    /// being read, the first PromptFiles::ImageRefusal, or PromptFiles::FoldersSendRefusal. Empty when
    /// it can be sent; the files stay either way.
    std::string SendRefusal() const;
    /// Empties the strip once the prompt that carried its files is sent.
    void Clear();
    /// Shows or hides the frame of the prompt's drop area on the strip (PromptFileDropZone::JoinDropArea).
    void ShowDropFrame(bool shown);

    /// Caps the scroller at whole rows and, after an Add, scrolls it to its end until the layout and
    /// file reads settle or the user scrolls.
    void OnPostLayout() override;

private:
    // One file in the strip: being read while File is empty. A pasted image's Path is the PNG file the
    // strip writes for its thumbnail, which the strip deletes when the entry leaves.
    struct Entry
    {
        std::filesystem::path Path;
        std::string Name;
        std::optional<PromptFile> File;
        bool Pasted = false;
    };

    std::string AddRefusal(const std::filesystem::path& path, const std::optional<std::string>& name) const;
    std::string CountRefusal(const std::string& name) const;
    void StartRead(const std::filesystem::path& path);
    void StartPaste(const std::filesystem::path& path, const std::string& name, Platform::ClipboardImage image);
    // Takes the result of the read or the paste of `path`; a paste's picture file is deleted with its entry.
    void Finish(const std::filesystem::path& path, PromptFileLoad load, bool pasted);
    // The bytes of the files of `kind` read so far, summed in place.
    std::size_t ReadBytes(PromptFileKind kind) const;
    std::size_t CountRead(PromptFileKind kind) const;
    PromptFileItemLook LookOf(const Entry& entry) const;
    void Remove(const std::filesystem::path& path);
    static void DeletePastedFiles(std::span<const Entry> entries);
    void ShowItems();
    void Report(const std::string& refusal);
    void StopFollowingNewest();
    // Caps the scroller at kShownRows whole rows; true when the cap changed.
    bool CapScrollerAtWholeRows();

    ScrollView* m_Scroll = nullptr;
    JobSystem::WorkStealingThreadPool* m_Jobs = nullptr;
    std::filesystem::path m_ProjectRoot;
    std::filesystem::path m_PasteFolder;
    PickFiles m_Pick;
    ReadClipboardImage m_Clipboard;
    ShowStatus m_Status;
    std::vector<Entry> m_Entries;
    // The images pasted into this strip so far: the N of the next one's name is one more.
    uint32_t m_PastedImages = 0;
    // The refusals on the status line since the strip last had no file being read.
    std::string m_Refusals;
    // The followed connection's capabilities (FollowConnection); none until the panel names one.
    ProviderCapabilities m_Connection;
    // An Add put a new item in the strip, and the scroller follows the strip's end (OnPostLayout).
    bool m_ScrollToNewest = false;
    // The scroller's position after the last layout that followed the end; empty before the first one.
    std::optional<float> m_FollowedScrollY;
    // The largest height the strip last gave its scroller (CapScrollerAtWholeRows); empty while the
    // strip has no more rows than the scroller shows.
    std::optional<float> m_ScrollerCap;
};

} // namespace GameEngine
