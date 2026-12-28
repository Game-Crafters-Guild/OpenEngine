#include "TerrainECS/AskedHeightPages.h"

#include "PageStreaming/PageResidency.h"

#include <algorithm>
#include <span>

namespace GameEngine::TerrainECS
{

void AskedHeightPages::Ask(const PageStreaming::CachedPage& page, bool waits)
{
    AskedPage* oldest = nullptr; // of the pages that have nothing to wait for
    for (AskedPage& asked : std::span(m_Pages).first(m_Count))
    {
        if (asked.Page == page)
        {
            asked.SecondsSinceAsked = 0.0f;
            return;
        }
        if (!asked.Waits && (oldest == nullptr || asked.SecondsSinceAsked > oldest->SecondsSinceAsked))
            oldest = &asked;
    }
    if (m_Count < kMaxPages)
        m_Pages[m_Count++] = AskedPage{page, 0.0f, waits};
    else if (waits && oldest != nullptr)
        *oldest = AskedPage{page, 0.0f, waits};
}

void AskedHeightPages::Append(uint32 stream, std::vector<PageStreaming::PageAddress>& out) const
{
    for (const AskedPage& asked : std::span(m_Pages).first(m_Count))
        if (asked.Page.Stream == stream)
            out.push_back(asked.Page.Address);
}

void AskedHeightPages::Forget(uint32 stream)
{
    const auto kept = std::remove_if(m_Pages.begin(), m_Pages.begin() + m_Count,
                                     [stream](const AskedPage& asked) { return asked.Page.Stream == stream; });
    m_Count = static_cast<uint32>(kept - m_Pages.begin());
}

void AskedHeightPages::Update(float32 deltaSeconds, const PageStreaming::PageResidencyManager& residency)
{
    uint32 kept = 0;
    for (uint32 index = 0; index < m_Count; ++index)
    {
        AskedPage asked = m_Pages[index];
        asked.SecondsSinceAsked += deltaSeconds;
        if (asked.SecondsSinceAsked > kKeepSeconds)
            continue;
        asked.Waits = residency.LoadProgress(asked.Page.Stream, asked.Page.Address).HoldsReader();
        m_Pages[kept++] = asked;
    }
    m_Count = kept;
}

} // namespace GameEngine::TerrainECS
