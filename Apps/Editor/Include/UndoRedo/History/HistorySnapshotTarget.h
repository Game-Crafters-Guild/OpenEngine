#pragma once

#include "UndoRedo/History/EditChangeKind.h"
#include "UndoRedo/IEditorCommand.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
/// What an undo step captures and applies. A step outlives the UI that recorded it, so the target
/// keeps a copy of `State` and plain functions of it, which cannot capture. Put in `State` only
/// what outlives the recorder: entity handles, ids, values, or a weak handle checked at each use.
class HistorySnapshotTarget
{
public:
    using Snapshot = std::vector<std::uint8_t>;
    using ChangeKind = EditChangeKind;

    template <typename State>
    using CaptureFn = bool (*)(const State& state, Snapshot& outSnapshot);
    template <typename State>
    using ApplyFn = bool (*)(const State& state, const Snapshot& snapshot);
    template <typename State>
    using ReplaceFn = ReplayResult (*)(const State& state, const void* step, Snapshot& left, const Snapshot& entered,
                                       std::string& skipReason);
    template <typename State>
    using NotifyFn = void (*)(const State& state, ChangeKind kind);
    template <typename State>
    using DescribeFn = std::string (*)(const State& state, const Snapshot& before, const Snapshot& after);
    template <typename State>
    using ValidateFn = bool (*)(const State& state);
    template <typename State>
    using TitleFn = std::string (*)(const State& state, const Snapshot& before, const Snapshot& after);
    template <typename State>
    using EqualFn = bool (*)(const State& state, const Snapshot& before, const Snapshot& after);
    template <typename State>
    using RefreshFn = void (*)(const State& state, Snapshot& left, Snapshot& entered);
    template <typename State>
    using SettleFn = bool (*)(const State& state);

    /// An empty target: it captures nothing, so BeginInteractiveEdit returns an inactive edit.
    HistorySnapshotTarget() = default;

    /// Shares a copy of `state`; `capture` and `apply` return false when they cannot (a failed `apply` writes
    /// nothing). Optional: `notify` announces changes, `describe` formats values, `validate` returns false when a
    /// preview must not write, `title` writes the row's title, `equal` compares snapshots (raw bytes if null),
    /// `refresh` runs before a replay writes: it takes the values that changed without a step into the step (Refresh),
    /// and `settle` runs at the end of an edit: it drops what the edit replaced (Settle).
    template <typename State>
    HistorySnapshotTarget(State state, std::type_identity_t<CaptureFn<State>> capture,
                          std::type_identity_t<ApplyFn<State>> apply,
                          std::type_identity_t<NotifyFn<State>> notify = nullptr,
                          std::type_identity_t<DescribeFn<State>> describe = nullptr,
                          std::type_identity_t<ValidateFn<State>> validate = nullptr,
                          std::type_identity_t<TitleFn<State>> title = nullptr,
                          std::type_identity_t<EqualFn<State>> equal = nullptr,
                          std::type_identity_t<RefreshFn<State>> refresh = nullptr,
                          std::type_identity_t<SettleFn<State>> settle = nullptr)
    {
        const auto shared = std::make_shared<const State>(std::move(state));
        if (capture)
            m_Capture = [shared, capture](Snapshot& outSnapshot) { return capture(*shared, outSnapshot); };
        if (apply)
            m_Replace = [shared, apply, capture](const void*, Snapshot&, const Snapshot& entered, std::string&)
            {
                if (apply(*shared, entered))
                    return ReplayResult::Written;
                // A target that cannot be read is gone. One that is there and takes no write refuses.
                Snapshot probe;
                return capture && capture(*shared, probe) ? ReplayResult::Refused : ReplayResult::PassedOver;
            };
        if (notify)
            m_Notify = [shared, notify](ChangeKind kind) { notify(*shared, kind); };
        if (describe)
            m_Describe = [shared, describe](const Snapshot& before, const Snapshot& after)
            { return describe(*shared, before, after); };
        if (validate)
            m_Validate = [shared, validate]() { return validate(*shared); };
        if (title)
            m_Title = [shared, title](const Snapshot& before, const Snapshot& after)
            { return title(*shared, before, after); };
        if (equal)
            m_Equal = [shared, equal](const Snapshot& before, const Snapshot& after)
            { return equal(*shared, before, after); };
        if (refresh)
            m_Refresh = [shared, refresh](Snapshot& left, Snapshot& entered) { refresh(*shared, left, entered); };
        if (settle)
            m_Settle = [shared, settle]() { return settle(*shared); };
    }

    /// For state that another program can change, such as a file: `replace` puts `entered` in the place of `left`, and
    /// keeps in `left` what it took away, for the way back. `step` names the step: it asks HistoryReplayScope::Ask before
    /// it takes a change away. `step` is null for the cancel of an edit, which saved nothing, so `replace` writes nothing
    /// then. PassedOver can have a `skipReason` (IEditorCommand::GetSkipReason). An open edit of this target records a step
    /// only with InteractiveEdit::CommitSave.
    template <typename State>
    HistorySnapshotTarget(State state, std::type_identity_t<CaptureFn<State>> capture,
                          std::type_identity_t<ReplaceFn<State>> replace,
                          std::type_identity_t<NotifyFn<State>> notify = nullptr,
                          std::type_identity_t<DescribeFn<State>> describe = nullptr,
                          std::type_identity_t<ValidateFn<State>> validate = nullptr,
                          std::type_identity_t<TitleFn<State>> title = nullptr)
        : HistorySnapshotTarget(state, capture, ApplyFn<State>{}, notify, describe, validate, title)
    {
        m_Replace = [state = std::move(state), replace](const void* step, Snapshot& left, const Snapshot& entered,
                                                        std::string& skipReason)
        { return replace(state, step, left, entered, skipReason); };
        m_CanChangeOutsideTheEditor = true;
    }

    bool Capture(Snapshot& outSnapshot) const { return m_Capture && m_Capture(outSnapshot); }
    /// Writes `snapshot` over a target that no step has changed since its capture, as the cancel of an edit does.
    bool Apply(const Snapshot& snapshot) const
    {
        Snapshot left;
        std::string skipReason;
        return Replace(nullptr, left, snapshot, skipReason) == ReplayResult::Written;
    }
    /// Writes `entered` over a target that `step` left at `left`.
    ReplayResult Replace(const void* step, Snapshot& left, const Snapshot& entered, std::string& skipReason) const
    {
        return m_Replace ? m_Replace(step, left, entered, skipReason) : ReplayResult::PassedOver;
    }
    void Notify(ChangeKind kind) const
    {
        if (m_Notify)
            m_Notify(kind);
    }
    std::string Describe(const Snapshot& before, const Snapshot& after) const
    {
        return m_Describe ? m_Describe(before, after) : std::string{};
    }
    bool IsValid() const { return !m_Validate || m_Validate(); }
    /// Another program can change the state, so a change of it is not always one of the user in the editor.
    bool CanChangeOutsideTheEditor() const { return m_CanChangeOutsideTheEditor; }
    /// Empty when the target has no title function.
    std::string Title(const Snapshot& before, const Snapshot& after) const
    {
        return m_Title ? m_Title(before, after) : std::string{};
    }
    /// True when two snapshots carry the same state. Compares raw bytes when the target supplies no equality check.
    bool Equal(const Snapshot& before, const Snapshot& after) const
    {
        return m_Equal ? m_Equal(before, after) : before == after;
    }
    /// Takes the values that changed without a step into the two snapshots of a step. Call it before a replay writes
    /// `entered`, while the target still is at `left`.
    void Refresh(Snapshot& left, Snapshot& entered) const
    {
        if (m_Refresh)
            m_Refresh(left, entered);
    }
    /// Drops what an edit replaced, before the edit captures its result. True when the Inspector must build the rows of
    /// the target again.
    bool Settle() const { return m_Settle && m_Settle(); }

private:
    std::function<bool(Snapshot&)> m_Capture;
    std::function<ReplayResult(const void*, Snapshot&, const Snapshot&, std::string&)> m_Replace;
    std::function<void(ChangeKind)> m_Notify;
    std::function<std::string(const Snapshot&, const Snapshot&)> m_Describe;
    std::function<bool()> m_Validate;
    std::function<std::string(const Snapshot&, const Snapshot&)> m_Title;
    std::function<bool(const Snapshot&, const Snapshot&)> m_Equal;
    std::function<void(Snapshot&, Snapshot&)> m_Refresh;
    std::function<bool()> m_Settle;
    bool m_CanChangeOutsideTheEditor = false;
};
} // namespace GameEngine::Editor
