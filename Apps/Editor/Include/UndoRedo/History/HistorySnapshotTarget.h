#pragma once

#include "UndoRedo/History/EditChangeKind.h"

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
    using NotifyFn = void (*)(const State& state, ChangeKind kind);
    template <typename State>
    using DescribeFn = std::string (*)(const State& state, const Snapshot& before, const Snapshot& after);
    template <typename State>
    using ValidateFn = bool (*)(const State& state);
    template <typename State>
    using TitleFn = std::string (*)(const State& state, const Snapshot& before, const Snapshot& after);
    template <typename State>
    using EqualFn = bool (*)(const State& state, const Snapshot& before, const Snapshot& after);

    /// An empty target: it captures nothing, so BeginInteractiveEdit returns an inactive edit.
    HistorySnapshotTarget() = default;

    /// Shares a copy of `state`; `capture` and `apply` return false when they cannot (a failed `apply` writes
    /// nothing). Optional: `notify` announces changes, `describe` formats values, `validate` returns false when a
    /// preview must not write, `title` writes the row's title, and `equal` compares snapshots (raw bytes if null).
    template <typename State>
    HistorySnapshotTarget(State state, std::type_identity_t<CaptureFn<State>> capture,
                          std::type_identity_t<ApplyFn<State>> apply,
                          std::type_identity_t<NotifyFn<State>> notify = nullptr,
                          std::type_identity_t<DescribeFn<State>> describe = nullptr,
                          std::type_identity_t<ValidateFn<State>> validate = nullptr,
                          std::type_identity_t<TitleFn<State>> title = nullptr,
                          std::type_identity_t<EqualFn<State>> equal = nullptr)
    {
        const auto shared = std::make_shared<const State>(std::move(state));
        if (capture)
            m_Capture = [shared, capture](Snapshot& outSnapshot) { return capture(*shared, outSnapshot); };
        if (apply)
            m_Apply = [shared, apply](const Snapshot& snapshot) { return apply(*shared, snapshot); };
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
    }

    bool Capture(Snapshot& outSnapshot) const { return m_Capture && m_Capture(outSnapshot); }
    bool Apply(const Snapshot& snapshot) const { return m_Apply && m_Apply(snapshot); }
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

private:
    std::function<bool(Snapshot&)> m_Capture;
    std::function<bool(const Snapshot&)> m_Apply;
    std::function<void(ChangeKind)> m_Notify;
    std::function<std::string(const Snapshot&, const Snapshot&)> m_Describe;
    std::function<bool()> m_Validate;
    std::function<std::string(const Snapshot&, const Snapshot&)> m_Title;
    std::function<bool(const Snapshot&, const Snapshot&)> m_Equal;
};
} // namespace GameEngine::Editor
