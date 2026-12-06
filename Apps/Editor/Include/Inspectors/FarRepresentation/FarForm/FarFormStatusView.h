#pragma once

#include "AssetCore/GUID.h"
#include "Assets/FarRepresentationCache.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationBaker.h"
#include "Types/Types.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/UIElement.h"

#include <span>
#include <string>

namespace GameEngine
{
class Label;

namespace Editor
{

struct FarFormPreview;
struct FarFormSummary;

/// The impostor selected in a model's list: a notice with the cause of its failure, and its atlas preview with
/// its caption. Its parts come from FarFormStatusView.uxml in the constructor.
class FarFormStatusView final : public UIElement
{
  public:
    /// One submesh of an impostor: its name and the name of the material it is drawn with.
    struct MaterialRow
    {
        std::string Submesh;
        std::string Material;
    };

    FarFormStatusView();

    /// Shows a notice of `kind` with `text` and returns it, so a caller can give it its fix as a button; null when
    /// the layout did not load.
    EditorUI::InspectorNotice* SetNotice(const std::string& text, EditorUI::InspectorNotice::Kind kind);

    /// Shows the atlas box with `caption` under it, and in the box the UI texture named `preview`
    /// (FarFormSummary::Preview). An empty name keeps the box and its caption while the preview is made; an empty
    /// caption hides both.
    void SetPreview(const std::string& preview, const std::string& caption);

    /// The word a row's state pill shows for `farForm`: its bake state, or "No match" for a baked impostor that
    /// matches the LODs it replaces at no size.
    static std::string StateText(const FarFormSummary& farForm);

    /// The pill variant for `farForm`: done when baked, busy while it bakes or is checked, attention when it
    /// matches at no size, failed when it failed.
    static std::string StateVariant(const FarFormSummary& farForm);

    /// The preview's caption: the atlas's views, the file's size, and how the view size follows `farSwitch`, or,
    /// above the largest view size, that the impostor is drawn larger than its views.
    static std::string PreviewCaption(const FarFormSwitch& farSwitch, uint64 fileBytes);

    /// The sentence that gives the views and the size of the file that `preview` was made from, for the caption of an
    /// atlas made from an earlier file of the impostor.
    static std::string FileCaption(const FarFormPreview& preview);

    /// The size below which the match check lets a baked impostor replace the model, under the impostor match that
    /// the renderer applies: "Used below 98 px", "Used below 69 px (98 px when it matches the LODs it replaces)" or
    /// "Not used: no close match to the LODs it replaces at any size"; empty until the check has a result.
    static std::string SwitchText(const FarFormSummary& farForm);

    /// What the size of SwitchText means, what makes it smaller, and the MatchNotice; while the impostor bakes or
    /// is checked, that the size is known when the check ends; empty for a failed impostor.
    static std::string SwitchTooltip(const FarFormSummary& farForm);

    /// The text of a match notice and its kind: Information when the check limits the size, Warning when it finds
    /// no size.
    struct MatchNoticeText
    {
        std::string Text;
        EditorUI::InspectorNotice::Kind Kind = EditorUI::InspectorNotice::Kind::Information;
    };

    /// Why the match check limits a baked impostor to a smaller size, or why it matches at no size with the fix;
    /// empty when it matches at its switch size or the check has no result yet.
    static MatchNoticeText MatchNotice(const FarFormSummary& farForm);

    /// The name a user knows `material` by: the registered material's name, else its file's name; "Missing
    /// material" when neither exists.
    static std::string MaterialName(const GUID& material);

    /// One row per submesh of `combination`: the submesh's name and its material's, or "Not drawn".
    static Vector<MaterialRow> RowsOf(const GUID& model, const FarCombination& combination);

    /// The text of a failed impostor's notice: `failure`, then that the impostor counts toward the model's limit of
    /// impostors.
    static std::string FailedNotice(const std::string& failure);

    /// The sentence for the limit's line that counts the impostors of `farForms` that failed and still count toward
    /// the limit; empty when none failed.
    static std::string FailedCountSentence(std::span<const FarFormSummary> farForms);

  private:
    // Owned children from the layout; null only when the layout did not load, which is logged.
    UIElement* m_NoticeSlot = nullptr;
    UIElement* m_PreviewBox = nullptr;
    UIElement* m_Preview = nullptr;
    Label* m_PreviewCaption = nullptr;
};

} // namespace Editor
} // namespace GameEngine
