#pragma once

#include "PageStreaming/PageCache.h"
#include "Types/Types.h"

#include <array>
#include <vector>

namespace GameEngine::PageStreaming
{
class PageResidencyManager;
} // namespace GameEngine::PageStreaming

namespace GameEngine::TerrainECS
{

/// The height pages that scripts asked for (GroundScriptApi.h). Each page stays on the CPU for kKeepSeconds of frame
/// time after its last question, so a script that asks once a second does not load its page again. One entry per
/// page, whatever the number of questions. Fixed storage: a question allocates nothing. Main thread.
class AskedHeightPages
{
public:
    static constexpr uint32 kMaxPages = 128; ///< 8.7 MB of heights at 68 KB a page
    static constexpr float32 kKeepSeconds = 5.0f;

    /// Keeps `page` from now on; `waits` says that its load has not ended. When the table is full, a page that waits
    /// takes the place of the page asked for the longest ago among those that do not, so the pages of any number of
    /// places load in turn. A page that does not wait takes a free place only.
    void Ask(const PageStreaming::CachedPage& page, bool waits);

    /// Appends the kept pages of stream `stream` to `out`.
    void Append(uint32 stream, std::vector<PageStreaming::PageAddress>& out) const;

    /// Forgets the pages of stream `stream`: it ended, or its new source can have no such pages.
    void Forget(uint32 stream);

    /// After the frame's loads landed in `residency`: `deltaSeconds` pass, and the pages past kKeepSeconds go.
    void Update(float32 deltaSeconds, const PageStreaming::PageResidencyManager& residency);

private:
    struct AskedPage
    {
        PageStreaming::CachedPage Page;
        float32 SecondsSinceAsked = 0.0f;
        bool Waits = false; ///< its load has not ended (PageLoadProgress::HoldsReader)
    };

    std::array<AskedPage, kMaxPages> m_Pages;
    uint32 m_Count = 0;
};

} // namespace GameEngine::TerrainECS
