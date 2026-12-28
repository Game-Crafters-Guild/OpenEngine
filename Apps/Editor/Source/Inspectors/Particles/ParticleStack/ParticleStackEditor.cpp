#include "Inspectors/Particles/ParticleStack/ParticleStackEditor.h"

#include "AssetCore/AssetSave.h"
#include "Assets/AssetManager.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "UndoRedo/History/HistoryAssetFile.h"

#include <algorithm>
#include <memory>
#include <string_view>
#include <utility>

namespace GameEngine::ParticleInspectors
{
namespace
{
// Saves the stack's file. A save that fails tells the user, once for a run of failed edits.
bool SaveStack(const Particles::ParticleStackAsset& asset)
{
    return Editor::TellSourceAssetSave("Particle Stack", asset.GetPath(), asset.Save(), Editor::SourceAssetSave::Edit);
}
} // namespace

ParticleStackEditor::ParticleStackEditor(Particles::ParticleStackAsset& asset, AssetManager* assets,
                                         Editor::UndoRedoService* undo, std::function<void()> requestRefresh)
    : m_Asset(asset), m_Kept(assets ? assets->GetAsset(asset.GetGUID()) : nullptr), m_Assets(assets), m_Undo(undo),
      m_RequestRefresh(std::move(requestRefresh)), m_AssetLives(asset.Liveness())
{
    Reload();
}

ParticleStackEditor::~ParticleStackEditor()
{
    // The stack can be released before the rows that edit it.
    if (!m_AssetLives.expired())
        m_Asset.EndPreview(m_Preview);
}

void ParticleStackEditor::Reload()
{
    m_Diagnostics = m_Asset.Diagnostics();
    m_Valid = m_Asset.Document() != nullptr;
    if (m_Valid)
        m_Document = *m_Asset.Document();
}

bool ParticleStackEditor::Apply(const Particles::StackDocument& document)
{
    std::vector<Particles::StackDiagnostic> diagnostics;
    if (!Particles::ValidateStack(document, diagnostics) || !m_Asset.SetDocument(document))
    {
        m_Diagnostics = diagnostics.empty() ? m_Asset.Diagnostics() : std::move(diagnostics);
        return false;
    }
    m_Diagnostics.clear();
    m_Document = document;
    return true;
}

void ParticleStackEditor::RequestRefresh() const
{
    if (m_RequestRefresh)
        m_RequestRefresh();
}

void ParticleStackEditor::Commit(const std::string& label, const Edit& edit, bool rebuild)
{
    if (label == m_PreviewLabel)
        CancelPreview();
    // An undo or a reload may have given the asset another stack: start from it.
    Reload();
    if (!m_Valid)
        return;
    const Particles::StackDocument before = m_Document;
    auto document = m_Document;
    edit(document);
    std::vector<Particles::StackDiagnostic> diagnostics;
    if (!Particles::ValidateStack(document, diagnostics))
    {
        m_Diagnostics = std::move(diagnostics);
        RequestRefresh();
        return;
    }
    Editor::UndoRedoService::InteractiveEdit change;
    if (m_Undo)
        change = m_Undo->BeginInteractiveEdit(label, Editor::MakeAssetFileTarget(m_Asset, m_Assets));
    const bool applied = Apply(document);
    const bool saved = applied && change.CommitSave([this, &before]
    {
        if (SaveStack(m_Asset))
            return true;
        // The edit is not on disk: the stack goes back, and then to what the file holds now when that loads.
        (void)m_Asset.SetDocument(before);
        return false;
    });
    if (applied && !saved)
        (void)m_Asset.Reload();
    if (rebuild || !saved)
        RequestRefresh();
}

void ParticleStackEditor::Preview(const std::string& label, const Edit& edit)
{
    CancelPreview();
    // Commit says why an edit of a refused file is not kept, once for the whole drag.
    if (!m_Valid || m_Asset.KeptAfterRefusal())
        return;
    m_PreviewLabel = label;
    m_Preview = m_Asset.ShowPreview(edit);
}

void ParticleStackEditor::CancelPreview()
{
    m_Asset.EndPreview(m_Preview);
    m_Preview.reset();
    m_PreviewLabel.clear();
    Reload();
}

} // namespace GameEngine::ParticleInspectors
