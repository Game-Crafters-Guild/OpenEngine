#include "Inspectors/FarRepresentation/FarForm/FarFormStatusView.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Engine/Rendering/FarRepresentation/FarMatchCheck.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/RenderServices.h"
#include "FarRepresentation/FarRefusal.h"
#include "FarRepresentation/FarRepresentationBakeService.h"
#include "Types/FormatNumber.h"
#include "Types/StringUtils.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Logger/Logger.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Label.h"
#include "UI/Layout/ElementOverrideHelpers.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <string_view>

namespace GameEngine::Editor
{

namespace
{

constexpr const char* kLayoutAssetPath = "UI/inspectors/FarFormStatusView/FarFormStatusView.uxml";
constexpr const char* kStyleAssetPath = "UI/inspectors/FarFormStatusView/FarFormStatusView.css";
constexpr std::string_view kNoticeSlotId = "far-form-notice-slot";
constexpr std::string_view kPreviewBoxId = "far-form-preview-box";
constexpr std::string_view kPreviewId = "far-form-preview";
constexpr std::string_view kPreviewCaptionId = "far-form-preview-caption";
constexpr std::array<std::string_view, 4> kRequiredIds = {kNoticeSlotId, kPreviewBoxId, kPreviewId, kPreviewCaptionId};
// What a material that does not exist is called.
constexpr const char* kMissingMaterial = "Missing material";
// Hides the preview and its caption until an impostor has one.
constexpr const char* kPreviewEmptyClass = "far-form-preview-empty";

constexpr const char* kPreviewTooltip =
    "The impostor's atlas: the model seen from every direction, one frame per direction, in its color and coverage.";

// The project's impostor match as the renderer applies it; Default while there is no renderer.
Engine::Renderer::FarMatchPreset ActivePreset()
{
    const Engine::Renderer::RenderServices* services = EngineCore::GetInstance().GetRenderServices();
    return services ? services->GetViewLodPolicy().GetFarMatchPreset() : Engine::Renderer::FarMatchPreset::Default;
}

Engine::Renderer::FarMatchThresholds ActiveThresholds()
{
    return Engine::Renderer::FarMatchThresholdsOf(ActivePreset());
}

// The match of a far form's record under the project's impostor match.
Engine::Renderer::FarMatch EvaluateMatch(const FarMatchRecord& match)
{
    return Engine::Renderer::EvaluateFarMatch(match, ActiveThresholds());
}

// Where the eye of a direction of the check's set stands, in words.
std::string SeenFrom(uint32 direction)
{
    // Above 30 degrees of elevation a view looks down on the model, below -30 degrees up at it.
    constexpr float kSteepElevationSine = 0.5f;
    const float height = Engine::Renderer::FarMatchDirections()[direction].y;
    if (height > kSteepElevationSine)
        return "above";
    if (height < -kSteepElevationSine)
        return "below";
    return "the side";
}

// Whether the match check of `farForm` has a result: only a baked impostor holds the record of its check.
bool HasMatchResult(const FarFormSummary& farForm)
{
    return farForm.State == Engine::Renderer::FarBakeState::Baked && farForm.Switch.SizePx > 0.0f;
}

bool MatchesAtNoSize(const FarFormSummary& farForm)
{
    return HasMatchResult(farForm) && EvaluateMatch(farForm.Match).Result == Engine::Renderer::FarMatch::Kind::NoSize;
}

// The gate of the match check that a size fails first.
enum class FailedGate : uint8
{
    Outline,
    Brightness,
    ThinParts,
    Lighting, ///< M4, read at the switch size only
};

// The gate on which the size that `result` names as failed fails: its outline, else its brightness, else its thin
// parts, else (at the switch size) its lighting.
FailedGate FailedGateOf(const FarMatchRecord& match, const Engine::Renderer::FarMatch& result)
{
    const FarMatchSizeRecord& size = match.Sizes[result.FailedSize];
    const Engine::Renderer::FarMatchThresholds thresholds = ActiveThresholds();
    if (size.TolerantOverlap < thresholds.TolerantOverlap)
        return FailedGate::Outline;
    if (std::fabs(size.Luminance) > thresholds.Luminance)
        return FailedGate::Brightness;
    if (size.ThinPartsKept < thresholds.ThinPartsKept)
        return FailedGate::ThinParts;
    return FailedGate::Lighting;
}

// The fix of the gate that failed, as the clause of a sentence. The outline and the thin parts lose parts that the
// views blend away. None for the brightness and the lighting, which the impostor's own draw makes: a looser preset
// helps.
constexpr const char* kThinPartsFix =
    "give thin parts, such as twigs or wires, more width in the LODs that the impostor replaces";

const char* FixOf(FailedGate gate)
{
    switch (gate)
    {
    case FailedGate::Outline:
    case FailedGate::ThinParts: return kThinPartsFix;
    case FailedGate::Brightness:
    case FailedGate::Lighting: return nullptr;
    }
    return nullptr;
}

// The subject and verb that open the sentence of a limited impostor: "the outline of the impostor matches".
const char* LimitedSubject(FailedGate gate)
{
    switch (gate)
    {
    case FailedGate::Outline: return "the outline of the impostor matches";
    case FailedGate::Brightness: return "the brightness of the impostor's own draw matches";
    case FailedGate::ThinParts: return "the thin parts of the impostor match";
    case FailedGate::Lighting: return "the lighting of the impostor matches";
    }
    return "the outline of the impostor matches";
}

// The direction of the check's set from which `failed` fails `gate`.
uint32 FailedDirection(const FarMatchRecord& match, const FarMatchSizeRecord& failed, FailedGate gate)
{
    switch (gate)
    {
    case FailedGate::Outline: return failed.TolerantOverlapDirection;
    case FailedGate::Brightness: return failed.LuminanceDirection;
    case FailedGate::ThinParts: return failed.ThinPartsKeptDirection;
    case FailedGate::Lighting: return match.NormalResponseDirection;
    }
    return failed.TolerantOverlapDirection;
}

// The page that holds the Impostor Match row, as the Settings window names it.
constexpr const char* kImpostorMatchPage = "Project Settings > Level of Detail";

// The nearest preset looser than the one in effect under which `match` matches above `sizePx`, its size under the
// preset in effect; none when no looser preset raises it. A match at no size has a size of 0.
std::optional<Engine::Renderer::FarMatchPreset> LooserPresetThatRaises(const FarMatchRecord& match, float sizePx)
{
    using Engine::Renderer::kFarMatchPresets;
    const auto active = std::find(kFarMatchPresets.begin(), kFarMatchPresets.end(), ActivePreset());
    for (auto preset = std::next(active); preset < kFarMatchPresets.end(); ++preset)
        if (Engine::Renderer::EvaluateFarMatch(match, Engine::Renderer::FarMatchThresholdsOf(*preset)).SizePx > sizePx)
            return *preset;
    return std::nullopt;
}

// The clause of a fix that sets the project's impostor match to `preset`.
std::string PresetFix(Engine::Renderer::FarMatchPreset preset)
{
    return std::format("set Impostor Match to {} in {}", Engine::Renderer::DisplayName(preset), kImpostorMatchPage);
}

// A limit of the check as a percent: "90%", "3%".
std::string LimitPercent(float share)
{
    return FormatFixed(share * 100.0, 3) + "%";
}

// The limit of the preset in effect, with the setting that sets it: "Impostor Match: Strict allows 2%".
std::string ActiveLimit(std::string_view verb, float share)
{
    return std::format("Impostor Match: {} {} {}", Engine::Renderer::DisplayName(ActivePreset()), verb,
                       LimitPercent(share));
}

// The fix of an impostor that matches at no size: the fix of the gate that failed (none for the impostor's own
// draw), the nearest looser Impostor Match under which it matches, or no impostor.
std::string NoMatchFix(const FarFormSummary& farForm, const char* fix)
{
    const std::optional<Engine::Renderer::FarMatchPreset> looser = LooserPresetThatRaises(farForm.Match, 0.0f);
    std::string clauses = fix ? std::string(fix) : std::string();
    if (looser)
        clauses += (clauses.empty() ? "" : ", ") + PresetFix(*looser);
    return std::format("To fix: {}{}turn Impostor off for this model.", clauses, clauses.empty() ? "" : ", or ");
}

// The fix of a limited impostor: the fix of the gate that failed and the nearest looser Impostor Match that raises its
// size, as a sentence; empty when neither applies.
std::string LimitedFix(const FarMatchRecord& match, float sizePx, const char* fix)
{
    const std::optional<Engine::Renderer::FarMatchPreset> raises = LooserPresetThatRaises(match, sizePx);
    if (!fix && !raises)
        return {};
    if (!fix)
        return std::format(" To raise that size: {}.", PresetFix(*raises));
    return std::format(" To raise that size: {}{}.", fix, raises ? ", or " + PresetFix(*raises) : std::string());
}

// The clause that says what `sizePx` measures: the diameter of the model's bounding sphere on screen, in pixels.
std::string SizeOnScreen(float sizePx)
{
    return std::format("while the model's bounding sphere is less than {:.0f}{}px across on screen", sizePx,
                       kNoBreakSpace);
}

// The brightness of a far form that fails on brightness at every size, against its LODs: "at least 5.3%
// brighter", from the size that misses least.
std::string LeastBrightnessMiss(const FarMatchRecord& match, float limit)
{
    float least = std::fabs(match.Sizes.front().Luminance);
    bool brighter = false;
    bool darker = false;
    for (const FarMatchSizeRecord& size : match.Sizes)
    {
        least = std::min(least, std::fabs(size.Luminance));
        brighter = brighter || size.Luminance > 0.0f;
        darker = darker || size.Luminance < 0.0f;
    }
    const char* direction = brighter && darker ? "brighter or darker" : (darker ? "darker" : "brighter");
    return std::format("at least {} {}", FormatPercentApart(least, limit), direction);
}

// The first sentence of a caption: the views of a file and its size.
std::string ViewsSentence(uint32 frameCount, uint32 frameSize, uint64 fileBytes)
{
    return std::format("{} x {} views of {}{}px, {}.", frameCount, frameCount, frameSize, kNoBreakSpace,
                       FormatByteSize(fileBytes));
}

} // namespace

FarFormStatusView::FarFormStatusView()
{
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    std::unique_ptr<UIElement> body = ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!body)
        return;
    auto* caption = dynamic_cast<Label*>(body->FindById(HashStringId(kPreviewCaptionId)));
    if (!caption)
    {
        Logger::Log::Error("FarFormStatusView: {} needs the Label '{}'.", kLayoutAssetPath, kPreviewCaptionId);
        return;
    }
    m_PreviewCaption = caption;
    m_NoticeSlot = body->FindById(HashStringId(kNoticeSlotId));
    m_PreviewBox = body->FindById(HashStringId(kPreviewBoxId));
    m_Preview = body->FindById(HashStringId(kPreviewId));
    m_Preview->SetTooltip(kPreviewTooltip);
    m_PreviewBox->AddClass(kPreviewEmptyClass);
    AddChild(std::move(body));
}

EditorUI::InspectorNotice* FarFormStatusView::SetNotice(const std::string& text, EditorUI::InspectorNotice::Kind kind)
{
    return m_NoticeSlot ? InspectorUI::AddNotice(m_NoticeSlot, text, kind) : nullptr;
}

void FarFormStatusView::SetPreview(const std::string& preview, const std::string& caption)
{
    if (!m_PreviewBox)
        return;
    if (caption.empty())
    {
        m_PreviewBox->AddClass(kPreviewEmptyClass);
        return;
    }
    m_PreviewBox->RemoveClass(kPreviewEmptyClass);
    if (!preview.empty())
        UI::Layout::SetBackgroundResourceName(*m_Preview, preview);
    m_PreviewCaption->SetText(caption);
}

std::string FarFormStatusView::StateText(const FarFormSummary& farForm)
{
    using Engine::Renderer::FarBakeState;
    if (MatchesAtNoSize(farForm))
        return "No match";
    switch (farForm.State)
    {
    case FarBakeState::None:
    case FarBakeState::Queued:
    case FarBakeState::WaitingForVariants:
    case FarBakeState::WaitingForMeshes:
    case FarBakeState::Baking:
    case FarBakeState::Finishing: return "Baking";
    case FarBakeState::WaitingToBeSeenFar: return "Waiting to be seen far";
    case FarBakeState::Checking: return "Checking";
    case FarBakeState::WaitingForTextures: return "Waiting for textures";
    case FarBakeState::Baked: return "Baked";
    case FarBakeState::Failed: return "Failed";
    }
    return "Baking";
}

std::string FarFormStatusView::StateVariant(const FarFormSummary& farForm)
{
    using Engine::Renderer::FarBakeState;
    if (MatchesAtNoSize(farForm))
        return "state-attention";
    switch (farForm.State)
    {
    case FarBakeState::Baked: return "state-done";
    case FarBakeState::Failed: return "state-failed";
    case FarBakeState::WaitingForTextures:
    case FarBakeState::WaitingToBeSeenFar: return "state-waiting";
    default: return "state-busy";
    }
}

std::string FarFormStatusView::PreviewCaption(const FarFormSwitch& farSwitch, uint64 fileBytes)
{
    const std::string views = ViewsSentence(kFarFormFrameCount, farSwitch.FrameSize, fileBytes);
    // Above the largest view size, rounding up stops: the views are smaller than the switch size that the text shows.
    if (std::lround(farSwitch.SizePx) > static_cast<long>(farSwitch.FrameSize))
        return std::format("{} The view size is the largest, {}{}px, so between that and the {:.0f}{}px switch size "
                           "the impostor is drawn larger than its views.",
                           views, farSwitch.FrameSize, kNoBreakSpace, farSwitch.SizePx, kNoBreakSpace);
    return std::format("{} The view size is the {:.0f}{}px that its triangle count asks for, rounded up to a power of "
                       "two from {} to {}{}px.",
                       views, farSwitch.SizePx, kNoBreakSpace, kFarFormSmallestSwitchFrameSize,
                       kFarFormLargestFrameSize, kNoBreakSpace);
}

std::string FarFormStatusView::FileCaption(const FarFormPreview& preview)
{
    return ViewsSentence(preview.FrameCount, preview.FrameSize, preview.FileBytes);
}

std::string FarFormStatusView::SwitchText(const FarFormSummary& farForm)
{
    if (!HasMatchResult(farForm))
        return {};
    const float switchSizePx = farForm.Switch.SizePx;
    const Engine::Renderer::FarMatch result = EvaluateMatch(farForm.Match);
    switch (result.Result)
    {
    case Engine::Renderer::FarMatch::Kind::NoSize:
        return "Not used: no close match to the LODs it replaces at any size";
    case Engine::Renderer::FarMatch::Kind::Limited:
        return std::format("Used below {:.0f}{}px ({:.0f}{}px when it matches the LODs it replaces)", result.SizePx,
                           kNoBreakSpace, switchSizePx, kNoBreakSpace);
    case Engine::Renderer::FarMatch::Kind::AboveLadder:
        return std::format("Used below {:.0f}{}px (the largest size that the match check draws)", result.SizePx,
                           kNoBreakSpace);
    case Engine::Renderer::FarMatch::Kind::Matched: break;
    }
    return std::format("Used below {:.0f}{}px", switchSizePx, kNoBreakSpace);
}

std::string FarFormStatusView::SwitchTooltip(const FarFormSummary& farForm)
{
    if (farForm.State == Engine::Renderer::FarBakeState::Failed || farForm.Switch.SizePx <= 0.0f)
        return {};
    if (!HasMatchResult(farForm))
        return "The size below which the impostor is used is known when the match check ends.";
    const float switchSizePx = farForm.Switch.SizePx;
    const std::string triangles = FormatGroupedInteger(farForm.Switch.Triangles);
    const Engine::Renderer::FarMatch result = EvaluateMatch(farForm.Match);
    const MatchNoticeText notice = MatchNotice(farForm);
    switch (result.Result)
    {
    case Engine::Renderer::FarMatch::Kind::NoSize: return notice.Text;
    case Engine::Renderer::FarMatch::Kind::Limited:
    case Engine::Renderer::FarMatch::Kind::AboveLadder:
        return std::format("By the triangle count of its last LOD ({} now), the impostor would replace the LODs {}; "
                           "fewer triangles lower that size. {}",
                           triangles, SizeOnScreen(switchSizePx), notice.Text);
    case Engine::Renderer::FarMatch::Kind::Matched: break;
    }
    const std::string matched =
        std::format("The impostor replaces the LODs {}. That size comes from the triangle count of the last LOD ({} "
                    "now): fewer triangles lower it. The Triangle Density Limit can lower it further.",
                    SizeOnScreen(switchSizePx), triangles);
    if (!farForm.Match.Sizes.empty())
        return matched;
    return std::format("{} The match check draws no size below {:.0f}{}px, so it does not check this impostor.", matched,
                       farForm.Match.FloorPx, kNoBreakSpace);
}

FarFormStatusView::MatchNoticeText FarFormStatusView::MatchNotice(const FarFormSummary& farForm)
{
    using Kind = EditorUI::InspectorNotice::Kind;
    if (!HasMatchResult(farForm))
        return {};
    const FarMatchRecord& match = farForm.Match;
    const Engine::Renderer::FarMatch result = EvaluateMatch(match);
    if (result.Result == Engine::Renderer::FarMatch::Kind::Matched)
        return {};
    if (result.Result == Engine::Renderer::FarMatch::Kind::AboveLadder)
        return {std::format("The match check draws no size above {:.0f}{}px, so the impostor is used below {:.0f}{}px, "
                            "not below the {:.0f}{}px that the triangle count of its last LOD gives. To fix: give the "
                            "last LOD fewer triangles.",
                            result.SizePx, kNoBreakSpace, result.SizePx, kNoBreakSpace, farForm.Switch.SizePx,
                            kNoBreakSpace),
                Kind::Information};
    const Engine::Renderer::FarMatchThresholds thresholds = ActiveThresholds();
    const FarMatchSizeRecord& failed = match.Sizes[result.FailedSize];
    const FailedGate gate = FailedGateOf(match, result);
    const char* fix = FixOf(gate);
    if (result.Result == Engine::Renderer::FarMatch::Kind::Limited)
        return {std::format("Seen from {}, {} the LODs it replaces only up to {:.0f}{}px, so the impostor is used below "
                            "{:.0f}{}px, not below {:.0f}{}px.{}",
                            SeenFrom(FailedDirection(match, failed, gate)), LimitedSubject(gate), result.SizePx,
                            kNoBreakSpace, result.SizePx, kNoBreakSpace, farForm.Switch.SizePx, kNoBreakSpace,
                            LimitedFix(match, result.SizePx, fix)),
                Kind::Information};
    // A match at no size fails at the smallest size of the ladder, the last of the record.
    const std::string smallest =
        std::format("At {:.0f}{}px, the smallest size that the match check draws,", failed.SizePx, kNoBreakSpace);
    if (gate == FailedGate::Lighting)
        return {std::format("{} the lighting of the impostor differs from the LODs it replaces by {} of full light, "
                            "seen from {}, and {}. The model draws its LODs. {}",
                            smallest, FormatPercentApart(std::fabs(match.NormalResponse), thresholds.NormalResponse),
                            SeenFrom(match.NormalResponseDirection), ActiveLimit("allows", thresholds.NormalResponse),
                            NoMatchFix(farForm, fix)),
                Kind::Warning};
    if (gate == FailedGate::ThinParts)
        return {std::format("{} the impostor keeps {} of the thin parts of the LODs it replaces, seen from {}, and {}. "
                            "The model draws its LODs. {}",
                            smallest, FormatPercentApart(failed.ThinPartsKept, thresholds.ThinPartsKept),
                            SeenFrom(failed.ThinPartsKeptDirection),
                            ActiveLimit("needs at least", thresholds.ThinPartsKept), NoMatchFix(farForm, fix)),
                Kind::Warning};
    if (gate == FailedGate::Outline)
        return {std::format("{} the outlines of the impostor and the LODs it replaces overlap {}, seen from {}, and "
                            "{}. The model draws its LODs. {}",
                            smallest, FormatPercentApart(failed.TolerantOverlap, thresholds.TolerantOverlap),
                            SeenFrom(failed.TolerantOverlapDirection),
                            ActiveLimit("needs at least", thresholds.TolerantOverlap), NoMatchFix(farForm, fix)),
                Kind::Warning};
    const bool everySize = std::all_of(match.Sizes.begin(), match.Sizes.end(), [&thresholds](const FarMatchSizeRecord& size)
                                       { return std::fabs(size.Luminance) > thresholds.Luminance; });
    const std::string miss =
        everySize ? std::format("At every size that the match check draws, the impostor's own draw is {} than the "
                                "LODs it replaces",
                                LeastBrightnessMiss(match, thresholds.Luminance))
                  : std::format("{} the impostor's own draw is {} {} than the LODs it replaces", smallest,
                                FormatPercentApart(std::fabs(failed.Luminance), thresholds.Luminance),
                                failed.Luminance < 0.0f ? "darker" : "brighter");
    return {std::format("{}, and {}. The model draws its LODs. {}", miss, ActiveLimit("allows", thresholds.Luminance),
                        NoMatchFix(farForm, fix)),
            Kind::Warning};
}

std::string FarFormStatusView::MaterialName(const GUID& material)
{
    if (material.IsNull())
        return "Not drawn";
    // The registry folds paths to lower case, so the material's own name comes first.
    Engine::Renderer::RenderServices* services = EngineCore::GetInstance().GetRenderServices();
    const Engine::Renderer::Material* registered = services ? services->Materials().Registry().Find(material) : nullptr;
    if (registered && !registered->GetName().empty())
        return registered->GetName();
    AssetMetadata metadata{};
    if (EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(material, metadata))
    {
        if (!metadata.Name.empty())
            return metadata.Name;
        if (!metadata.Path.empty())
            return metadata.Path.stem().string();
    }
    return kMissingMaterial;
}

Vector<FarFormStatusView::MaterialRow> FarFormStatusView::RowsOf(const GUID& model, const FarCombination& combination)
{
    Vector<MaterialRow> rows;
    rows.reserve(combination.Materials.size());
    for (uint32 submesh = 0; submesh < combination.Materials.size(); ++submesh)
    {
        // A material that does not exist shows its id here, the one place the inspector names it.
        const GUID& material = combination.Materials[submesh];
        std::string name = MaterialName(material);
        if (name == kMissingMaterial)
            name = std::format("{} ({})", kMissingMaterial, material.ToString());
        rows.push_back({FarSubmeshName(model, submesh), std::move(name)});
    }
    return rows;
}

std::string FarFormStatusView::FailedNotice(const std::string& failure)
{
    const Vector<std::string> sentences{
        failure, std::format("The failed impostor counts toward the model's {} until its cause is fixed.",
                             Engine::Renderer::kMaxFarFormsPerModel)};
    return Join(sentences, " ");
}

std::string FarFormStatusView::FailedCountSentence(std::span<const FarFormSummary> farForms)
{
    const auto failed = static_cast<std::size_t>(
        std::count_if(farForms.begin(), farForms.end(), [](const FarFormSummary& farForm)
                      { return farForm.State == Engine::Renderer::FarBakeState::Failed; }));
    if (failed == 0u)
        return {};
    if (failed == 1u)
        return std::format("One of them failed and counts toward the model's {} until its cause is fixed.",
                           Engine::Renderer::kMaxFarFormsPerModel);
    return std::format("{} of them failed and count toward the model's {} until their causes are fixed.", failed,
                       Engine::Renderer::kMaxFarFormsPerModel);
}

} // namespace GameEngine::Editor
