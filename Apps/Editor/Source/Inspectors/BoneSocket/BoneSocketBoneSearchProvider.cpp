#include "Inspectors/BoneSocket/BoneSocketBoneSearchProvider.h"

#include "Types/StringUtils.h"

#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{

namespace
{

// Slot rows take ids from 1; bone rows take ids above every slot id.
constexpr SearchItemId kFirstBoneRowId = 1u << 16;

bool Holds(const std::string& text, const std::string& lowerQuery)
{
    return lowerQuery.empty() || ToLowerAscii(text).find(lowerQuery) != std::string::npos;
}

} // namespace

BoneSocketBoneSearchProvider::BoneSocketBoneSearchProvider(BoneSocketBoneChoices choices)
    : m_Choices(std::move(choices))
{
}

std::string BoneSocketBoneSearchProvider::SlotLabel(Animation::HumanBone slot)
{
    return IdentifierToWords(Animation::HumanBoneToString(slot));
}

// A row whose key is not the bone's name in the file names the file's name, so two bones of one name read apart. A
// helper bone says that it moves no part of the body.
std::string BoneSocketBoneSearchProvider::BoneDetail(const BoneSocketBoneChoices::Choice& bone)
{
    if (!bone.KeyIsDerived)
        return bone.Deforms ? "Bone" : "Helper bone: moves no part of the body";
    const std::string kind = bone.Deforms ? "Bone" : "Helper bone";
    if (bone.FileName.empty())
        return kind + " with no name in the file";
    return kind + " named '" + bone.FileName + "' in the file";
}

SearchItemId BoneSocketBoneSearchProvider::RowId(const BoneSocketBoneChoices& choices,
                                                 const BoneSocketBoneChoices::Choice& choice)
{
    if (choice.Slot != Animation::HumanBone::None)
        return static_cast<SearchItemId>(choice.Slot);
    for (size_t i = 0; i < choices.Bones.size(); ++i)
    {
        if (choices.Bones[i].BoneName == choice.BoneName)
            return kFirstBoneRowId + i;
    }
    return 0;
}

void BoneSocketBoneSearchProvider::BeginSearch(const std::string& query, ResultSink sink)
{
    const std::string lowerQuery = ToLowerAscii(query);
    std::vector<SearchResultItem> rows;
    for (const BoneSocketBoneChoices::Choice& slot : m_Choices.Slots)
    {
        const std::string label = SlotLabel(slot.Slot);
        if (!Holds(label, lowerQuery) && !Holds(slot.BoneName, lowerQuery))
            continue;
        SearchResultItem row;
        row.Id = RowId(m_Choices, slot);
        row.Label = label;
        row.Detail = "Humanoid slot, bone '" + slot.BoneName + "'";
        row.UserData = slot;
        rows.push_back(std::move(row));
    }
    // The bones that move the body come before the rig's helper bones, each group in skeleton order.
    for (const bool deforming : {true, false})
    {
        for (size_t boneIndex = 0; boneIndex < m_Choices.Bones.size(); ++boneIndex)
        {
            const BoneSocketBoneChoices::Choice& bone = m_Choices.Bones[boneIndex];
            if (bone.Deforms != deforming || (!Holds(bone.BoneName, lowerQuery) && !Holds(bone.FileName, lowerQuery)))
                continue;
            SearchResultItem row;
            row.Id = kFirstBoneRowId + boneIndex;
            row.Label = bone.BoneName;
            row.Detail = BoneDetail(bone);
            row.UserData = bone;
            rows.push_back(std::move(row));
        }
    }
    sink(std::move(rows), true);
}

} // namespace GameEngine::Editor
