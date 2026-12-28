#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "AssetCore/AssetTypes.h"
#include "AssetCore/Asset.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetSearchProvider.h"
#include "UI/ReferenceFieldBase.h"

namespace GameEngine
{

class AssetRegistry;
class IThumbnailProvider;
struct AssetIndexRecord;

/// Inspector-friendly field for selecting an asset by GUID.
///
/// Displays the current asset by its glyph or thumbnail and its name; the GUID shows
/// only in the name's tooltip, and a GUID that names no asset reads "Missing asset".
/// Supports:
///   - The picker button: a SearchDialog filtered by accepted types
///   - A click on the field: reveals the asset (SetOnReveal), or opens the picker
///   - Drag-drop of AssetPathsDragPayload
///   - Clear button to remove the reference
///
/// Usage:
///   auto field = std::make_unique<AssetField>();
///   field->SetAcceptedTypes({AssetType::Model});
///   field->SetAssetRegistry(&registry);
///   field->SetValue(currentGuid);
///   field->SetOnValueChanged([](const GUID& g) { ... });
///   parent->AddChild(std::move(field));
class AssetField : public ReferenceFieldBase
{
public:
    using ValueChangedCallback = std::function<void(const GUID& newValue)>;
    using RevealCallback = std::function<void(const std::filesystem::path& assetPath)>;

    /// The words that tell a user what this field takes. An empty member keeps the default.
    struct CandidateText
    {
        /// The picker's search placeholder ("Search heightmaps").
        std::string Placeholder;
        /// The picker's status line when it lists no asset: what is missing and how to add one.
        std::string NoCandidates;
        /// The reason a refused drop gives: what the field takes.
        std::string Refusal;
        /// The name of the assets a list preference lists first ("heightmaps" reads
        /// "Show heightmaps only").
        std::string ListedName;
        /// The name of every asset the field takes, when a list preference holds some back
        /// ("all images" reads "Show all images (34)" and "Search all images").
        std::string AllName;
    };

    AssetField();

    /// Restrict which asset types this field accepts (e.g. {AssetType::Model}).
    void SetAcceptedTypes(std::vector<AssetType> types);

    /// Further restrict accepted/searchable assets by metadata.
    void SetMetadataFilter(std::function<bool(const AssetIndexRecord&)> filter);

    /// Sets the words of the picker and of a refused drop.
    void SetCandidateText(CandidateText text);

    /// Which accepted assets the picker lists first and the facts each row shows. An asset it holds
    /// back is still accepted by a drop and shown by the picker's "Show <AllName>" action. The
    /// listings that need a file read run on `jobs` (AssetSearchProvider::SetListPreference).
    void SetListPreference(AssetSearchProvider::ListPreference preference, JobSystem::WorkStealingThreadPool& jobs);

    /// Provide access to the asset registry for metadata lookup and search.
    void SetAssetRegistry(AssetRegistry* registry);

    /// Optional thumbnail provider for image previews in the search dropdown.
    void SetThumbnailProvider(IThumbnailProvider* provider) { m_Thumbnails = provider; }

    /// Set the current value. Updates the display (icon + name), also for the same GUID
    /// when the registry now resolves it differently (renamed, deleted or restored).
    void SetValue(const GUID& guid);
    const GUID& GetValue() const { return m_Value; }

    /// Shows that the owner's reference names \p path and that no asset is there. The value stays null, and
    /// the clear button removes the reference. SetValue ends this state.
    void SetMissingPath(std::string path);

    /// Clear the current value to null GUID.
    void Clear();

    /// Callback invoked when the value changes (selection, drop, or clear).
    void SetOnValueChanged(ValueChangedCallback cb) { m_OnValueChanged = std::move(cb); }

    /// A click on the field calls \p cb with the asset's path, so the owner can select
    /// the asset in the Assets browser, and the name reads as a link. Without it, or
    /// while the field holds no resolvable asset, a click opens the picker.
    void SetOnReveal(RevealCallback cb);

    // -- IDropTarget: payload-specific parts (generic hit-test/preview in base) --
    bool AcceptsPayload(UI::Interaction::PayloadTypeId typeId) const override;
    UI::Interaction::DropFeedback CanDrop(const UI::Interaction::DropRequest& request) const override;
    void PerformDrop(const UI::Interaction::DropRequest& request) override;

protected:
    std::unique_ptr<ISearchProvider> CreateProvider() override;
    void OnResultSelected(const SearchResultItem& item) override;
    void PositionDialog(SearchDialog& dialog) override;
    SearchItemId CurrentResultId() const override;
    void OnClearRequested() override { Clear(); }
    bool CanReveal() const override;
    void Reveal() override;

private:
    void UpdateDisplay();
    // True when the registry resolves the current value to another asset or name, or to none.
    bool ResolutionChanged() const;
    void SetIconClass(std::string iconClass);
    void ApplyModelThumbnail(uint32_t requestGeneration, const std::string& thumbnailPath);
    void ClearModelPreviewStrip();
    void ApplyValue(const GUID& guid);
    bool IsAcceptedExtension(const std::string& ext) const;
    // The refusal text when the field has one, else `fallback`.
    std::string RefusalReason(std::string fallback) const;

    GUID m_Value;
    std::vector<AssetType> m_AcceptedTypes;
    std::function<bool(const AssetIndexRecord&)> m_MetadataFilter;
    CandidateText m_CandidateText;
    AssetSearchProvider::ListPreference m_ListPreference;
    JobSystem::WorkStealingThreadPool* m_ListJobs = nullptr;
    AssetRegistry* m_Registry = nullptr;
    IThumbnailProvider* m_Thumbnails = nullptr;
    ValueChangedCallback m_OnValueChanged;
    RevealCallback m_OnReveal;
    // The registry path of the current value; empty when the value resolves to no asset.
    std::filesystem::path m_ResolvedPath;
    // The registry name of the current value; empty when the value resolves to no asset.
    std::string m_ResolvedName;
    // The path of SetMissingPath; empty in every other state.
    std::string m_MissingPath;

    // Asset-specific chrome (raw pointers; owned by the UIElement children vector).
    UIElement* m_Icon = nullptr;
    UIElement* m_Preview = nullptr;

    // Current icon CSS class applied to m_Icon (empty when hidden).
    std::string m_CurrentIconClass;

    uint32_t m_ModelPreviewRequestGen = 0;
};

} // namespace GameEngine
