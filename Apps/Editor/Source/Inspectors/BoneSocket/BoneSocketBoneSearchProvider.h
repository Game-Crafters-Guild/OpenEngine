#pragma once

#include "Inspectors/BoneSocket/BoneSocketBoneChoices.h"
#include "UI/Controls/SearchDialog.h"

#include <string>

namespace GameEngine::Editor
{

/// The rows of a socket's Bone picker: the humanoid slots that the character's rig maps, then the skeleton's bones,
/// each kept when its label, its bone key or the bone's name in the file holds the query (any case). A row's
/// UserData is its BoneSocketBoneChoices::Choice.
class BoneSocketBoneSearchProvider final : public ISearchProvider
{
  public:
    explicit BoneSocketBoneSearchProvider(BoneSocketBoneChoices choices);

    /// The id of the row of `choice`, for the picker's first highlight.
    static SearchItemId RowId(const BoneSocketBoneChoices& choices, const BoneSocketBoneChoices::Choice& choice);

    /// The label of a slot row ("Right Hand").
    static std::string SlotLabel(Animation::HumanBone slot);

    /// The detail line of a bone row: "Bone", or for a key that is not the bone's name in the file, that name.
    static std::string BoneDetail(const BoneSocketBoneChoices::Choice& bone);

    void BeginSearch(const std::string& query, ResultSink sink) override;
    void CancelSearch() override {}
    std::string GetPlaceholderText() const override { return "Search slots and bones..."; }

  private:
    BoneSocketBoneChoices m_Choices;
};

} // namespace GameEngine::Editor
