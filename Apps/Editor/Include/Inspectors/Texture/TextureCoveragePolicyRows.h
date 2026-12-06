#pragma once

#include "Assets/TextureCook.h"

#include <functional>
#include <memory>
#include <string>

namespace GameEngine
{
class FloatField;
class Label;
class Toggle;
class UIElement;
} // namespace GameEngine

namespace GameEngine::Editor
{
class UndoRedoService;
} // namespace GameEngine::Editor

namespace GameEngine::Editor
{

// The Texture Inspector's alpha-coverage rows: Preserve Alpha Coverage, Coverage Cutoff and the
// caption under them that says what holds, re-derived after every write from the panel. Whether
// the policy can be honored depends on the Compression and Usage rows above them, and a person's
// on that they cannot carry refuses the texture's next load. Kept in their own translation unit
// so the wording, the states and the cutoff's undo step are reachable from a test.

// What the alpha-coverage rows render from. The panel reads these from asset metadata; a
// test supplies them directly.
struct TextureCoveragePolicyInputs
{
    std::string Enabled;  // assets.texture.alphaCoverage, as stored or recorded for the session
    std::string Cutoff;   // assets.texture.alphaCutoff, as stored or recorded for the session
    TextureCookCompression Compression = TextureCookCompression::Auto;
    TextureCookUsage Usage = TextureCookUsage::Auto;
    bool SourceIsHighDynamicRange = false;
};

// Whether the policy is on, who set it, whether the rest of the import settings can carry it, the
// cutoff to show, and the caption that says what holds.
struct TextureCoveragePolicyState
{
    bool Enabled = false;
    bool IsDefault = false;      // the Mask default stored the policy, not a person
    bool PersonsChoice = false;  // a person stored on or off
    bool DefaultHeldOff = false; // the default, held off by settings that cannot carry it
    bool Satisfied = true;
    float Cutoff = 0.5f;
    std::string Notice; // what holds in this state, or why a person's on cannot be honored
};

// Reads the policy out of the stored metadata and names what is wrong when it cannot be
// honoured: what to change, then what happens until it is changed.
TextureCoveragePolicyState ReadTextureCoveragePolicy(const TextureCoveragePolicyInputs& inputs);

// True when this compression choice can never carry an enabled policy, so the inspector marks
// the entry instead of letting the author pick it blind. Auto counts: it resolves to a
// single-channel format for mask usage.
bool TextureCoverageRefusesCompression(TextureCookCompression compression);

// True when this usage choice can never carry an enabled policy.
bool TextureCoverageRefusesUsage(TextureCookUsage usage);

// The alpha-coverage rows and the hook that re-reads the inputs and updates them in place.
struct TextureCoveragePolicyRows
{
    Label* Notice = nullptr;
    Toggle* Enable = nullptr;
    FloatField* Cutoff = nullptr;
    // Re-reads the inputs and updates the notice text and visibility, the toggle, and whether
    // the cutoff row is live. Every row that can invalidate the policy calls this after its
    // write, so the panel never shows a stale verdict.
    std::function<void()> Refresh;
    // Assigned by the owner after the block is built, and called after the enable toggle has
    // written and the block has refreshed: panel state outside the block that turns on the
    // policy being on or off, such as marking the entries the policy cannot use.
    std::shared_ptr<std::function<void()>> OnPolicyChanged;
};

// Adds the enable toggle, the reference cutoff and, under them, the notice to `parent`.
// `settingsWritable` is whether the asset's source accepts metadata writes at
// all: it combines with the policy's own gate on the cutoff row, so a refresh
// cannot hand a live cutoff field back on an asset nothing here can save.
TextureCoveragePolicyRows AddTextureCoveragePolicyRows(
    UIElement* parent,
    bool settingsWritable,
    std::function<TextureCoveragePolicyInputs()> readInputs,
    std::function<void(bool)> onEnabledChanged,
    std::function<void(float)> onCutoffChanged);

// Commits one Coverage Cutoff edit as one undo step. A cutoff set while the default is on also
// stores Preserve Alpha Coverage as on, because the Mask default lowers the cutoff at the next
// bind. `commit` writes one metadata key; `undo` is null outside the editor's command flow.
void CommitTextureCoverageCutoff(UndoRedoService* undo, const std::string& storedEnabled, float value,
                                 const std::function<void(const char*, std::string)>& commit);

} // namespace GameEngine::Editor
