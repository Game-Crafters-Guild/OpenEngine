#include "Inspectors/LiveMaterialInspector.h"

#include "Inspectors/MaterialInspector.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace GameEngine
{

namespace
{

// The listed inspectors. UI thread: an inspector enters and leaves as it is built and destroyed, and
// every caller of RebuildAll (Undo, Redo and a color picker) runs there.
std::vector<LiveMaterialInspector*> s_Live;

struct PendingRebuild
{
    MaterialAsset* Material = nullptr;
    UIElement* Inspector = nullptr;
    UI::UiPostHandle InspectorPost;
    LiveMaterialInspector::Rebuild Inputs;
};

// Runs on the UI thread, only while the inspector exists (the post handle checks that). Clearing the
// inspector destroys its listed element too; the new build lists a new one.
void RebuildInspector(const PendingRebuild& pending)
{
    pending.Inspector->RemoveAllChildren();
    BuildMaterialInspectorUI(pending.Inspector, pending.Material, pending.Inputs.OpenPicker, pending.Inputs.PingAsset,
                             pending.Inputs.Undo, pending.Inputs.InlineEmbed, pending.Inputs.OpenAsset,
                             pending.Inputs.PingAssetPreserveInspector);
}

} // namespace

LiveMaterialInspector::LiveMaterialInspector(MaterialAsset* material, UIElement* inspector, Rebuild rebuild)
    : m_Material(material), m_Inspector(inspector), m_Rebuild(std::move(rebuild))
{
    AddClass("hidden");
    if (m_Inspector)
        m_InspectorPost = m_Inspector->GetPostHandle();
    s_Live.push_back(this);
}

LiveMaterialInspector::~LiveMaterialInspector()
{
    s_Live.erase(std::remove(s_Live.begin(), s_Live.end(), this), s_Live.end());
}

Editor::UndoRedoService* LiveMaterialInspector::UndoOf(const UIElement* inspector)
{
    const auto live = std::ranges::find(s_Live, inspector, &LiveMaterialInspector::m_Inspector);
    return live != s_Live.end() ? (*live)->m_Rebuild.Undo : nullptr;
}

void LiveMaterialInspector::RebuildAll(MaterialAsset* material, const UIElement* only)
{
    if (!material)
        return;
    std::vector<PendingRebuild> pending;
    for (const LiveMaterialInspector* live : s_Live)
        if (live->m_Inspector && (only ? live->m_Inspector == only : live->m_Material == material))
            pending.push_back({material, live->m_Inspector, live->m_InspectorPost, live->m_Rebuild});
    for (PendingRebuild& entry : pending)
    {
        UI::UiPostHandle post = entry.InspectorPost;
        (void)post.Post([entry = std::move(entry)]() { RebuildInspector(entry); });
    }
}

} // namespace GameEngine
