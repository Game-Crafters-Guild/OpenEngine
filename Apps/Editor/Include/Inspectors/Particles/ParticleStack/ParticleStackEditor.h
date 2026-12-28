#pragma once

#include "Particles/Assets/ParticleStackAsset.h"
#include "Particles/ParticleStack/ParticleStackDocument.h"
#include "UndoRedo/UndoRedoService.h"
#include "Types/Types.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
class Asset;
class AssetManager;
}

namespace GameEngine::ParticleInspectors
{

/// The stack asset an inspector edits, with its undo. Every edit is a function of the document: a
/// commit applies it, saves the file and records one undo entry; a preview (a drag in progress, a color
/// window) shows it in every emitter that runs the stack, and changes neither the stack nor its file nor
/// the history. The inspector only reads the document; all writes go through here.
///
/// Keeps the asset that `assets` has loaded: a color picker or a list that a row opened outlives the
/// inspector and edits through the editor. Its undo entries outlive it and the asset
/// (Editor::MakeAssetFileTarget).
class ParticleStackEditor
{
  public:
    using Edit = std::function<void(Particles::StackDocument&)>;

    ParticleStackEditor(Particles::ParticleStackAsset& asset, AssetManager* assets, Editor::UndoRedoService* undo,
                        std::function<void()> requestRefresh);
    ~ParticleStackEditor();
    ParticleStackEditor(const ParticleStackEditor&) = delete;
    ParticleStackEditor& operator=(const ParticleStackEditor&) = delete;

    /// The document as last committed, without the preview, or null when the asset holds no valid stack.
    const Particles::StackDocument* Document() const { return m_Valid ? &m_Document : nullptr; }
    /// Why the asset holds no valid stack, or why the last edit was refused.
    const std::vector<Particles::StackDiagnostic>& Diagnostics() const { return m_Diagnostics; }

    /// Applies `edit` with one undo entry named `label`; rebuilds the inspector when the edit changes which
    /// fields are shown or when it is refused. Ends the preview with this label. Another one (an open color
    /// window) goes on over the new stack.
    void Commit(const std::string& label, const Edit& edit, bool rebuild);
    /// Shows the stack with `edit` in the emitters until the next preview, the commit with this `label`, or the
    /// cancel.
    void Preview(const std::string& label, const Edit& edit);
    void CancelPreview();

  private:
    void Reload();
    // Applies `document` to the asset, or keeps the asset and reports why it cannot.
    bool Apply(const Particles::StackDocument& document);
    void RequestRefresh() const;

    Particles::ParticleStackAsset& m_Asset;
    SharedPtr<Asset> m_Kept; // m_Asset, when m_Assets has it
    AssetManager* m_Assets = nullptr;
    Editor::UndoRedoService* m_Undo = nullptr;
    std::function<void()> m_RequestRefresh;
    Particles::StackDocument m_Document;
    std::vector<Particles::StackDiagnostic> m_Diagnostics;
    bool m_Valid = false;
    std::string m_PreviewLabel;
    std::shared_ptr<const Particles::ParticleStackAsset::Preview> m_Preview;
    std::weak_ptr<const void> m_AssetLives;
};

} // namespace GameEngine::ParticleInspectors
