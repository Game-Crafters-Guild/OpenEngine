#include "Panels/Scribe/ScribeWorkspace.h"

#include "Assets/AssetPathKey.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Logger/Logger.h"
#include "Panels/Scribe/ScribeDocument.h"
#include "Types/PathUtils.h"
#include "UI/UIElement.h"
#include "UnsavedDocuments/ChangedFileQuestion.h"

#include <format>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr const char* kDocumentKind = "AI Program";

std::string DescribeNotSaved(const std::filesystem::path& file, const std::string& error)
{
    return std::format("AI program '{}' was not saved. {}", PathToUtf8(file.filename()), error);
}
} // namespace

void SaveProgramOrAsk(const std::shared_ptr<ScribeDocument>& document, UIElement& anchor,
                      std::function<void(const std::string& error)> onSaved, std::function<void()> onCancel)
{
    std::string error;
    if (document->Save(error) != DocumentSave::ChangedOnDisk)
    {
        onSaved(error);
        return;
    }
    AskAboutChangedFile(anchor, kDocumentKind, document->GetPath(),
                        {.Replace =
                             [document, anchorRef = UIElement::MakeWeakRef(&anchor), onSaved, onCancel]
                         {
                             document->AcceptDiskChange();
                             if (UIElement* window = anchorRef.Get())
                                 SaveProgramOrAsk(document, *window, onSaved, onCancel);
                         },
                         .Reload =
                             [document, onSaved]
                         {
                             std::string error;
                             document->Reload(error);
                             onSaved(error);
                         },
                         .Cancel = onCancel});
}

ScribeWorkspace::ScribeWorkspace(UndoRedoService* undo, const AIECS::AiRegistry* names) : m_Undo(undo), m_Names(names)
{
}

void ScribeWorkspace::TakeNewTexts()
{
    if (m_Document)
        m_Document->TakeNewText();
}

void ScribeWorkspace::Open(const std::filesystem::path& path)
{
    if (m_Document && m_Document->IsDirty())
    {
        m_PendingOpen = path;
        return;
    }
    Load(path);
}

void ScribeWorkspace::ConfirmPendingOpen()
{
    if (m_PendingOpen.empty())
        return;
    const std::filesystem::path path = m_PendingOpen;
    Load(path);
}

void ScribeWorkspace::Load(const std::filesystem::path& path)
{
    m_PendingOpen.clear();
    m_OpenError.clear();
    if (std::shared_ptr<ScribeDocument> document = ScribeDocument::Open(path, m_Undo, m_Names, m_OpenError))
        m_Document = std::move(document);
}

std::vector<std::string> ScribeWorkspace::UnsavedDocumentNames() const
{
    if (!m_Document || !m_Document->IsDirty())
        return {};
    return {PathToUtf8(m_Document->GetPath().filename())};
}

void ScribeWorkspace::SaveUnsavedDocuments(UIElement* questionRoot, DocumentsSaved onDone)
{
    if (!m_Document || !m_Document->IsDirty())
    {
        onDone({});
        return;
    }
    const std::filesystem::path file = m_Document->GetPath();
    const auto report = [file, onDone](const std::string& error)
    { onDone(error.empty() ? std::vector<std::string>{} : std::vector{DescribeNotSaved(file, error)}); };
    if (questionRoot)
    {
        SaveProgramOrAsk(m_Document, *questionRoot, report, {});
        return;
    }
    std::string error;
    if (m_Document->Save(error) == DocumentSave::ChangedOnDisk)
        onDone({SaveBesideTheFile()});
    else
        report(error);
}

std::string ScribeWorkspace::SaveBesideTheFile()
{
    const std::filesystem::path file = m_Document->GetPath();
    const std::filesystem::path newFile = FreeRecoveredPath(file);
    std::string error;
    const bool isWritten = m_Document->SaveACopy(newFile, error);
    // The edits are safe, so a file that does not parse leaves the document as it is.
    if (isWritten && !m_Document->Reload(error))
        Logger::Log::Warning("Scribe: '{}' was not read again: {}", PathToUtf8(file), error);
    return DescribeEditsBesideChangedFile(kDocumentKind, file, newFile, isWritten, error);
}

void ScribeWorkspace::DiscardUnsavedDocuments()
{
    if (m_Document && m_Document->IsDirty())
        m_Document.reset();
    m_PendingOpen.clear();
}

} // namespace GameEngine::Editor
