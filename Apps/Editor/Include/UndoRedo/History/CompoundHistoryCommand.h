#pragma once

#include "UndoRedo/IEditorCommand.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
class CompoundHistoryCommand final : public IEditorCommand
{
public:
    explicit CompoundHistoryCommand(std::string name) : m_Name(std::move(name)) {}
    const char* GetName() const override { return m_Name.c_str(); }
    std::string GetDescription() const override
    {
        std::string result;
        for (const auto& command : m_Commands)
        {
            const std::string description = command->GetDescription();
            if (description.empty())
                continue;
            if (!result.empty())
                result += '\n';
            result += description;
        }
        return result;
    }
    /// The title of the one command it holds that is not a selection step, or of its only command;
    /// otherwise its own name. A selection change recorded beside an edit does not name the step.
    std::string GetTitle() const override
    {
        if (m_Commands.size() == 1)
            return m_Commands.front()->GetTitle();
        const IEditorCommand* edit = nullptr;
        for (const auto& command : m_Commands)
        {
            if (IsSelectionStepTypeName(command->GetTypeName()))
                continue;
            if (edit)
                return m_Name;
            edit = command.get();
        }
        return edit ? edit->GetTitle() : m_Name;
    }
    /// Returns kSelectionStepTypeName when non-empty and every held command is a selection step.
    const char* GetTypeName() const override
    {
        if (m_Commands.empty())
            return "Compound";
        for (const auto& command : m_Commands)
        {
            if (!IsSelectionStepTypeName(command->GetTypeName()))
                return "Compound";
        }
        return kSelectionStepTypeName;
    }
    void Do() override { Redo(); }
    void Undo() override { if (TryUndo() == ReplayResult::Written) NotifyReplay(); }
    void Redo() override { if (TryRedo() == ReplayResult::Written) NotifyReplay(); }
    void NotifyReplay() override
    {
        for (auto& command : m_Commands)
            command->NotifyReplay();
    }

    /// Passed over only when every command it holds is passed over.
    ReplayResult TryUndo() override
    {
        bool written = m_Commands.empty();
        for (std::size_t i = m_Commands.size(); i > 0; --i)
        {
            const ReplayResult result = m_Commands[i - 1]->TryUndo();
            if (result != ReplayResult::Refused)
            {
                written = written || result == ReplayResult::Written;
                continue;
            }
            for (std::size_t restore = i; restore < m_Commands.size(); ++restore)
                m_Commands[restore]->TryRedo();
            return ReplayResult::Refused;
        }
        return written ? ReplayResult::Written : ReplayResult::PassedOver;
    }
    ReplayResult TryRedo() override
    {
        bool written = m_Commands.empty();
        for (std::size_t i = 0; i < m_Commands.size(); ++i)
        {
            const ReplayResult result = m_Commands[i]->TryRedo();
            if (result != ReplayResult::Refused)
            {
                written = written || result == ReplayResult::Written;
                continue;
            }
            while (i > 0)
                m_Commands[--i]->TryUndo();
            return ReplayResult::Refused;
        }
        return written ? ReplayResult::Written : ReplayResult::PassedOver;
    }
    /// The reason of the first command that has one, also when others were written.
    std::string GetSkipReason() const override
    {
        for (const auto& command : m_Commands)
            if (std::string reason = command->GetSkipReason(); !reason.empty())
                return reason;
        return {};
    }
    void Add(std::unique_ptr<IEditorCommand> command)
    {
        if (command)
            m_Commands.push_back(std::move(command));
    }
    /// The next Add then needs no memory.
    void MakeRoom()
    {
        m_Commands.emplace_back(); // by the growth rule of the vector, which keeps the room
        m_Commands.pop_back();
    }
    /// The command itself when `compound` holds one command only. It needs no memory.
    static std::unique_ptr<IEditorCommand> Unwrap(std::unique_ptr<CompoundHistoryCommand> compound)
    {
        if (compound->m_Commands.size() == 1)
            return std::move(compound->m_Commands.front());
        return compound;
    }
    bool Empty() const { return m_Commands.empty(); }
    bool Holds(const IEditorCommand& command) const override
    {
        return this == &command ||
               std::ranges::any_of(m_Commands, [&command](const auto& held) { return held->Holds(command); });
    }
    bool IsNoOp() const override
    {
        return std::ranges::all_of(m_Commands, [](const auto& command) { return command->IsNoOp(); });
    }
    std::size_t EstimateMemoryBytes() const override
    {
        std::size_t totalBytes = 0;
        for (const auto& command : m_Commands)
            totalBytes += command->EstimateMemoryBytes();
        return totalBytes;
    }
    bool HoldsFileContent() const override
    {
        return std::ranges::any_of(m_Commands, [](const auto& command) { return command->HoldsFileContent(); });
    }

private:
    std::string m_Name;
    std::vector<std::unique_ptr<IEditorCommand>> m_Commands;
};
} // namespace GameEngine::Editor
