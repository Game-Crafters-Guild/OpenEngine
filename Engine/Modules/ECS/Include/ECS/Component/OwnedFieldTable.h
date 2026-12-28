#pragma once

#include "ECS/Component/ComponentMigration.h"
#include "ECS/Reflection.h"

#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{

/// A copy of the field table of a component that stays valid after the module that registered it is unloaded. It owns
/// the names and the enumerators, and it holds the tables of the structs that the array fields name. Tooltips and
/// labels are left out. A move keeps every view valid.
class OwnedFieldTable
{
  public:
    explicit OwnedFieldTable(ComponentTypeId typeId);
    /// A copy of `fields` and of `structs`, the tables that the array fields among them name.
    OwnedFieldTable(std::span<const FieldInfo> fields, std::span<const StructTable> structs);
    OwnedFieldTable(OwnedFieldTable&&) = default;
    OwnedFieldTable& operator=(OwnedFieldTable&&) = default;
    OwnedFieldTable(const OwnedFieldTable&) = delete; // the views of a copy would point into its source
    OwnedFieldTable& operator=(const OwnedFieldTable&) = delete;

    std::vector<FieldInfo> Fields;
    std::vector<StructTable> Structs;

  private:
    std::vector<FieldInfo> CopyFields(std::span<const FieldInfo> source);
    void AddStructsOf(std::span<const FieldInfo> source);
    std::string_view Keep(std::string_view text) { return m_Text.emplace_back(text); }

    // Deques: an append moves no element.
    std::deque<std::string> m_Text;
    std::deque<std::vector<EnumNameValue>> m_Enumerators;
};

} // namespace GameEngine::ECS
