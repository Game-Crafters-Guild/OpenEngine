#pragma once

#include "AssetCore/Asset.h"
#include "Particles/CompiledParticleStack.h"
#include "Particles/ParticleStack/ParticleStackDocument.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::Particles
{

/// A particle processor stack (.particlestack): the JSON authoring form in a project and the cooked
/// binary form in a packaged game. Emitters reference it by GUID and run its one compiled stack.
///
/// A reload or an edit that does not produce a valid stack keeps the last valid one, so running
/// emitters keep their effect while an author repairs the file; Diagnostics says what is wrong.
///
/// A preview lies beside the content and never in it: the emitters run it, and Document and Save do not
/// know it. A load, a reload with new content and a refused reload end it. SetDocument, an edit of the same
/// person, keeps it: it lies over the new content then. So does the reload that follows the save of that edit.
class ParticleStackAsset final : public Asset
{
  public:
    ParticleStackAsset(const GUID& guid, const std::filesystem::path& path);

    bool Load() override;
    bool LoadFromData(std::span<const uint8> data) override;
    void Unload() override;

    /// The stack as last loaded or set, or null before a valid one was.
    const StackDocument* Document() const { return m_Compiled ? m_Compiled->Document.get() : nullptr; }
    /// What the emitters run: the preview, or the stack when there is none.
    std::shared_ptr<const CompiledParticleStack> Compiled() const { return m_Preview ? m_Preview->Stack : m_Compiled; }
    /// An edit that the emitters show and the stack does not have.
    struct Preview
    {
        std::function<void(StackDocument&)> Edit;
        std::shared_ptr<const CompiledParticleStack> Stack;
    };
    /// Shows the stack with `edit` in the emitters, in place of an earlier preview. Null when `edit` makes an invalid
    /// stack: the emitters then go on as they are.
    std::shared_ptr<const Preview> ShowPreview(std::function<void(StackDocument&)> edit);
    /// Ends `preview`. Another preview that came after it stays.
    void EndPreview(const std::shared_ptr<const Preview>& preview);
    /// Why the last load, reload or SetDocument was refused; empty after one that succeeded.
    const std::vector<StackDiagnostic>& Diagnostics() const { return m_Diagnostics; }
    bool KeptAfterRefusal() const override { return m_KeptAfterRefusal; }

    /// Replaces the stack in memory, as an edit does before it is saved. Refuses an invalid document and keeps the
    /// current stack.
    bool SetDocument(StackDocument document);
    /// Writes the current stack's authoring form to the asset's path (ReplaceAssetFile).
    [[nodiscard]] SaveResult Save() const;

    /// Rewrites the authoring form in `file` as the cooked form a packaged game loads.
    static bool CookFile(const std::filesystem::path& file, std::string& error);

  protected:
    bool ReloadFromData(std::span<const uint8> data) override;

  private:
    bool Adopt(std::span<const uint8> bytes);
    bool Adopt(std::shared_ptr<const StackDocument> document);
    // Lays the edit of `preview` over the content. False when that makes no valid stack.
    bool LayOverContent(Preview& preview) const;
    // Goes on with `preview`, which may be null, over the content of now.
    void KeepPreview(std::shared_ptr<Preview> preview);

    std::shared_ptr<const CompiledParticleStack> m_Compiled;
    std::shared_ptr<Preview> m_Preview;
    std::vector<StackDiagnostic> m_Diagnostics;
    bool m_KeptAfterRefusal = false;
};

} // namespace GameEngine::Particles
