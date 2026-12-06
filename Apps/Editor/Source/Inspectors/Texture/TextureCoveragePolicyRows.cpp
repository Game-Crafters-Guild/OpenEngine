#include "Inspectors/Texture/TextureCoveragePolicyRows.h"

#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

// The consequence every unsatisfiable case shares. The cook refuses an invalid policy rather
// than shipping uncorrected mips, and the refusal reaches the whole asset, so this is the
// sentence an author needs before they leave the panel.
constexpr const char* kUnsatisfiedConsequence = " Until that is changed this texture will not load.";
constexpr const char* kTurnOffAlternative = " Or turn Preserve Alpha Coverage off.";
// One caption per state: what holds now, in at most three lines of the Inspector.
constexpr const char* kDefaultOnCaption =
    "On by default for Mask cut-outs: distant cut-outs keep the coverage they have up close. Coverage Cutoff "
    "follows the lowest Alpha Cutoff of the Mask materials that use this texture; a value typed here stays.";
constexpr const char* kPersonOnCaption = "On, set here: Coverage Cutoff keeps this value and no longer follows "
                                         "the materials.";
constexpr const char* kPersonOffCaption = "Off, set here: distant leaves, fences and hair thin out.";
constexpr const char* kCoverageCutoffEditName = "Change Coverage Cutoff";

// Which compression choices can carry alpha through to the mip chain. Auto is admitted here
// and refused per-usage below, because Auto resolves a mask to a single-channel format.
bool CompressionKeepsAlpha(TextureCookCompression compression)
{
    return compression == TextureCookCompression::Auto ||
           compression == TextureCookCompression::None ||
           compression == TextureCookCompression::BC7;
}

} // namespace

bool TextureCoverageRefusesCompression(TextureCookCompression compression)
{
    return !CompressionKeepsAlpha(compression);
}

bool TextureCoverageRefusesUsage(TextureCookUsage usage)
{
    return usage == TextureCookUsage::Normal;
}

namespace
{

// Why the other import settings cannot carry the policy, and the change that lets them; an empty
// Reason when they can, an empty Fix when only turning the policy off helps.
struct CoverageBlock
{
    std::string Reason;
    std::string Fix;
};

CoverageBlock FindCoverageBlock(const TextureCoveragePolicyInputs& inputs)
{
    if (inputs.SourceIsHighDynamicRange)
        return {"this source is high dynamic range", {}};
    if (TextureCoverageRefusesUsage(inputs.Usage))
        return {"Usage is Normal", "Set Usage to Color, Packed or Auto"};
    if (TextureCoverageRefusesCompression(inputs.Compression))
        return {"this compression drops alpha", "Set Compression to Auto, BC7 or Uncompressed"};
    if (inputs.Compression == TextureCookCompression::Auto && inputs.Usage == TextureCookUsage::Mask)
        return {"Auto compression makes a Mask usage single-channel", "Set Compression to BC7 or Uncompressed"};
    return {};
}

// The caption while the default is held off: what the user sees, and the change that turns it on.
std::string DefaultHeldOffCaption(const CoverageBlock& block)
{
    std::vector<std::string> sentences{"Off: " + block.Reason + ", so distant cut-outs thin out."};
    if (!block.Fix.empty())
        sentences.push_back(block.Fix + " to turn it on.");
    return Join(sentences, " ");
}

// The warning for a person's on that the settings cannot carry: what to change, then the result.
std::string RefusalNotice(const CoverageBlock& block)
{
    std::vector<std::string> sentences{"Preserve Alpha Coverage is on, and " + block.Reason + "."};
    if (!block.Fix.empty())
        sentences.push_back(block.Fix + ".");
    return Join(sentences, " ") + kTurnOffAlternative + kUnsatisfiedConsequence;
}

} // namespace

TextureCoveragePolicyState ReadTextureCoveragePolicy(const TextureCoveragePolicyInputs& inputs)
{
    TextureCoveragePolicyState state;

    TextureCookSettings settings;
    settings.Compression = inputs.Compression;
    settings.Usage = inputs.Usage;

    std::string parseError;
    if (!ParseTextureAlphaCoverageMeta(inputs.Enabled, inputs.Cutoff, settings, parseError))
    {
        // Stored text the panel cannot read is exactly what the cook will refuse, so name the
        // value rather than showing the rows as if the policy were simply off.
        state.Enabled = true;
        state.Satisfied = false;
        state.Notice = "Preserve Alpha Coverage is stored as a value this texture cannot use: " +
                       parseError + "." + kUnsatisfiedConsequence;
        return state;
    }

    state.Enabled = settings.PreserveAlphaCoverage;
    state.Cutoff = settings.AlphaCoverageCutoff;
    state.IsDefault = inputs.Enabled == kTextureAlphaCoverageDefault;
    state.PersonsChoice = !inputs.Enabled.empty() && !state.IsDefault;

    // The cutoff row shows the stored number even while the policy is off, so an author can set
    // it before switching the policy on.
    if (!state.Enabled)
    {
        TextureCookSettings displayed;
        std::string ignoredError;
        if (ParseTextureAlphaCoverageMeta("1", inputs.Cutoff, displayed, ignoredError))
            state.Cutoff = displayed.AlphaCoverageCutoff;
        if (state.PersonsChoice)
            state.Notice = kPersonOffCaption;
        return state;
    }

    const CoverageBlock block = FindCoverageBlock(inputs);
    if (state.IsDefault)
    {
        // The default never refuses a texture: settings it cannot use hold it off.
        if (block.Reason.empty())
            state.Notice = kDefaultOnCaption;
        else
        {
            state.Enabled = false;
            state.DefaultHeldOff = true;
            state.Notice = DefaultHeldOffCaption(block);
        }
        return state;
    }
    if (block.Reason.empty())
        state.Notice = kPersonOnCaption;
    else
    {
        state.Satisfied = false;
        state.Notice = RefusalNotice(block);
    }
    return state;
}

TextureCoveragePolicyRows AddTextureCoveragePolicyRows(
    UIElement* parent,
    bool settingsWritable,
    std::function<TextureCoveragePolicyInputs()> readInputs,
    std::function<void(bool)> onEnabledChanged,
    std::function<void(float)> onCutoffChanged)
{
    TextureCoveragePolicyRows rows;
    if (!parent || !readInputs)
        return rows;

    // The rows' own callbacks refresh the block after they write, and the refresh needs the
    // rows, so the hook is shared and filled in once they exist.
    auto refresh = std::make_shared<std::function<void()>>();
    rows.OnPolicyChanged = std::make_shared<std::function<void()>>();

    rows.Enable = InspectorDrag::AddToggleRow(parent, "Preserve Alpha Coverage", false,
        [onEnabledChanged, refresh, onPolicyChanged = rows.OnPolicyChanged](bool on) {
            if (onEnabledChanged)
                onEnabledChanged(on);
            if (*refresh)
                (*refresh)();
            if (*onPolicyChanged)
                (*onPolicyChanged)();
        },
        "Keeps more of the density of cut-out details such as leaves, fences and hair at a distance. "
        "A Mask material that uses this texture's alpha as a cut-out turns it on by default, at its "
        "Alpha Cutoff; a Mask material with a lower Alpha Cutoff lowers it, and a higher one does not "
        "raise it. Turning it on or off here makes it your choice, which the materials do not change.");

    // The policy owns whether the cutoff means anything: the cook ignores a stored cutoff while
    // the policy is off, so a write there would spend a recook on nothing.
    rows.Cutoff = InspectorDrag::AddFloatRowWithDrag(parent, "Coverage Cutoff", 0.5f,
        [](float) {},
        [readInputs, onCutoffChanged, refresh](float value) {
            if (!onCutoffChanged || !ReadTextureCoveragePolicy(readInputs()).Enabled)
                return;
            onCutoffChanged(value);
            if (*refresh)
                (*refresh)();
        },
        0.5f, "The alpha at which the material cuts this texture: alpha at or above it stays. Under the "
        "default it follows the lowest Alpha Cutoff of the Mask materials that use this texture; a value "
        "set here stays.",
        0.0f, 1.0f);

    // Under the two rows it explains. Built directly rather than through AddTextBlock because it
    // is updated in place, so the block needs the element back.
    auto noticeOwned = std::make_unique<Label>();
    noticeOwned->AddClass("texture-coverage-notice");
    rows.Notice = noticeOwned.get();
    parent->AddChild(std::move(noticeOwned));

    Label* noticeLabel = rows.Notice;
    Toggle* enableToggle = rows.Enable;
    FloatField* cutoffField = rows.Cutoff;
    *refresh = [noticeLabel, enableToggle, cutoffField, readInputs, settingsWritable]() {
        const TextureCoveragePolicyState state = ReadTextureCoveragePolicy(readInputs());
        noticeLabel->SetText(state.Notice);
        // A refusal is a warning; every other state is a caption, because the texture still loads.
        noticeLabel->RemoveClass(state.Satisfied ? "inspector-warning" : "inspector-field-caption");
        noticeLabel->AddClass(state.Satisfied ? "inspector-field-caption" : "inspector-warning");
        if (state.Notice.empty())
            noticeLabel->AddClass("hidden");
        else
            noticeLabel->RemoveClass("hidden");
        // A person's choice carries the Inspector's override marks: the materials do not set it.
        InspectorUI::SetRowOverridden(InspectorUI::RowOfControl(enableToggle), state.PersonsChoice);
        InspectorUI::SetRowOverridden(InspectorUI::RowOfControl(cutoffField), state.PersonsChoice);
        enableToggle->SetValueWithoutNotify(state.Enabled);
        // While settings hold the default off, turning it on would only stop the texture from
        // loading; the caption names the setting to change instead.
        InspectorUI::SetRowOfControlEnabled(enableToggle, settingsWritable && !state.DefaultHeldOff);
        cutoffField->SetValueWithoutNotify(state.Cutoff);
        InspectorUI::SetRowOfControlEnabled(cutoffField, settingsWritable && state.Enabled);
    };
    rows.Refresh = [refresh]() { (*refresh)(); };
    rows.Refresh();
    return rows;
}

void CommitTextureCoverageCutoff(UndoRedoService* undo, const std::string& storedEnabled, float value,
                                 const std::function<void(const char*, std::string)>& commit)
{
    std::string canonical = TextureAlphaCutoffMetaValue(value);
    if (canonical.empty() || !commit)
        return;
    if (undo)
        undo->BeginCompound(kCoverageCutoffEditName);
    if (storedEnabled == kTextureAlphaCoverageDefault)
        commit(kTextureAlphaCoverageMetaKey, "1");
    commit(kTextureAlphaCutoffMetaKey, std::move(canonical));
    if (undo)
        undo->EndCompound();
}

} // namespace GameEngine::Editor
