#include "Scene/AiSceneText.h"

#include "AIECS/Components/AiCells/AiCells.h"
#include "ECS/ECS.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneValue.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <string>
#include <vector>

namespace GameEngine::AIECS
{

std::string FormatAiValue(const Scene::SceneWriteContext& ctx, uint64 value, bool isEntity)
{
    // The scene text holds signed 64-bit numbers: a number saves as the int64 with its bits.
    if (!isEntity)
        return std::to_string(std::bit_cast<int64>(value));
    // The record id of an entity is its handle's Bits().
    const ECS::EntityHandle entity = ECS::EntityHandle::FromBits(value);
    std::string reference = Scene::FormatEntityReferenceForSave(ctx, entity);
    return reference.empty() ? Scene::FormatQuoted({}) : reference;
}

std::string FormatAiValues(const Scene::SceneWriteContext& ctx, std::span<const uint32> values,
                           std::span<const uint16> entityCells)
{
    std::vector<std::string> items;
    items.reserve(values.size());
    for (size_t index = 0; index < values.size(); ++index)
    {
        const bool isEntity = index + 1 < values.size() &&
                              std::find(entityCells.begin(), entityCells.end(), index) != entityCells.end();
        if (!isEntity)
        {
            items.push_back(std::to_string(values[index]));
            continue;
        }
        const std::string reference =
            Scene::FormatEntityReferenceForSave(ctx, ReadEntityCells(values, static_cast<uint16>(index)));
        items.push_back(reference.empty() ? Scene::FormatQuoted({}) : reference);
        ++index;
    }
    return "[" + Join(items, ", ") + "]";
}

bool ReadAiValue(const Scene::SceneReadContext& ctx, const Scene::SceneValue& item, uint64& out)
{
    if (long long intValue = 0; Scene::TryReadIntValue(item, intValue))
    {
        out = std::bit_cast<uint64>(static_cast<int64>(intValue));
        return true;
    }
    if (item.Kind != Scene::SceneValueKind::String)
        return false;
    ECS::EntityHandle entity;
    if (!Scene::TryResolveEntityReference(ctx, Scene::FormatQuoted(item.StringValue), entity))
        return false;
    out = entity.Bits();
    return true;
}

namespace
{

// The rule of a cell list that fills at most `maxCount` cells.
std::string DescribeCellList(size_t maxCount)
{
    return "expected a list that fills at most " + std::to_string(maxCount) +
           " cells: a whole number from 0 to 4294967295 fills one cell, and a quoted entity id fills two";
}

} // namespace

bool ReadAiValues(const Scene::SceneReadContext& ctx, std::string_view text, size_t maxCount, std::vector<uint32>& out,
                  std::string* outError)
{
    Scene::SceneValue list;
    if (!Scene::ParseValue(text, list, outError))
        return false;
    if (list.Kind != Scene::SceneValueKind::Array)
    {
        if (outError)
            *outError = DescribeCellList(maxCount);
        return false;
    }
    out.clear();
    for (size_t index = 0; index < list.Items.size(); ++index)
    {
        const Scene::SceneValue& item = list.Items[index];
        ECS::EntityHandle entity;
        long long intValue = 0;
        const bool isNumber = Scene::TryReadIntValue(item, intValue) && intValue >= 0 &&
                              intValue <= std::numeric_limits<uint32>::max();
        const bool isEntity = item.Kind == Scene::SceneValueKind::String &&
                              Scene::TryResolveEntityReference(ctx, Scene::FormatQuoted(item.StringValue), entity);
        if (!isNumber && !isEntity)
        {
            if (outError)
                *outError = "item " + std::to_string(index) +
                            " is not a whole number from 0 to 4294967295 or a quoted entity id";
            return false;
        }
        if (out.size() + (isEntity ? 2 : 1) > maxCount)
        {
            if (outError)
                *outError = DescribeCellList(maxCount) +
                            ", but the list fills more. A quoted entity id also takes the cell after it";
            return false;
        }
        if (isNumber)
        {
            out.push_back(static_cast<uint32>(intValue));
            continue;
        }
        out.resize(out.size() + 2);
        WriteEntityCells(std::span<uint32>(out).last(2), 0, entity);
    }
    return true;
}

} // namespace GameEngine::AIECS
