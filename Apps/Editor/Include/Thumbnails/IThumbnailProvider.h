#pragma once

#include "AssetCore/GUID.h"
#include "Thumbnails/FolderBakeReport.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace GameEngine {

enum class AssetType; // defined in AssetCore/AssetTypes.h
class AssetThumbnailHandler;

class IThumbnailProvider {
public:
    virtual ~IThumbnailProvider() = default;

    // Set the runtime Assets/ root so returned paths can be relative to it.
    virtual void SetAssetsRoot(const std::filesystem::path& root) = 0;

    // The handler that makes the thumbnails of `type`; it replaces any earlier one for the type.
    // A feature registers the handler of the asset kind it owns.
    virtual void RegisterHandler(AssetType type, std::unique_ptr<AssetThumbnailHandler> handler) = 0;

    // Returns the path (relative to Assets/, or absolute) of a thumbnail or representative image the
    // provider has now; else starts the work. onReady runs at most once per request, and exactly once
    // for a request that returns empty, unless the provider refuses it (no project open, a size it does
    // not serve): a refused request returns empty and never calls onReady, so a caller cannot tell it
    // from a wait. onReady runs at once on the calling thread, possibly inside the thumbnail service's
    // lock, when the answer is known now (a cached copy, a source declined before); else later, on a job
    // thread. It must not call the provider, and a callback that touches the UI posts its work. A
    // repeated request is answered as the first one was.
    // When \p StaticModelListThumbnail is true (models only), use a separate cached
    // engine texture that does not share the rotating Asset View preview.
    virtual std::string GetOrRequest(const std::filesystem::path& assetPath,
                                     int desiredSize,
                                     std::function<void(const std::string& relPath)> onReady,
                                     bool StaticModelListThumbnail = false) = 0;

    // Browser cells call this on the UI thread. Implementations can defer a
    // miss; stillVisible is evaluated on the UI thread before starting work.
    virtual std::string GetOrRequestBrowser(const std::filesystem::path& assetPath,
                                            int desiredSize, const std::string& /*consumer*/,
                                            std::function<bool()> /*stillVisible*/,
                                            std::function<void(const std::string&)> onReady)
    {
        return GetOrRequest(assetPath, desiredSize, std::move(onReady));
    }

    // An image file shown inline at about its display size (the AI Assistant's
    // captures): a cached copy at most 1024 px on its long edge, apart from the
    // tile images GetOrRequest serves. Returns the copy's path when it is
    // current (and calls onReady with it); otherwise answers once through
    // onReady, possibly on a background thread: the copy, the file itself when
    // it is no larger, or empty when there is none.
    virtual std::string GetOrRequestInlineImage(const std::filesystem::path& /*image*/,
                                                std::function<void(const std::string& path)> onReady)
    {
        if (onReady)
            onReady({});
        return {};
    }
    // Returns true once the live-rendered thumbnail backing `engineName`
    // (e.g. `engine:editor_material_thumb_<guid>`) has produced a frame and
    // is currently bound for UI sampling in the given window. Default
    // implementation returns false — callers can use this to defer
    // swapping a focused preview's bound resource until the new render is
    // ready, avoiding a one-frame blank gap during transitions.
    virtual bool IsEngineThumbnailReadyForWindow(uint64_t /*windowId*/,
                                                 const std::string& /*engineName*/) const
    {
        return false;
    }

    // Ask the provider to produce a live engine thumbnail for `engineName`
    // in `windowId` even before the UI resolver observes the missing texture.
    virtual void EnsureEngineThumbnailRequested(uint64_t /*windowId*/,
                                                const std::string& /*engineName*/)
    {
    }

    // Bakes the persistent thumbnail of every asset under `folder` and its
    // subfolders in the background, after the visible tiles, so later visits
    // show them at once. Returns how many assets were queued; a provider
    // without a persistent cache queues none.
    virtual size_t GenerateFolderThumbnails(const std::filesystem::path& /*folder*/) { return 0; }

    // Called on the main thread whenever the current folder bake's report
    // changes, and once more when it finishes. One listener; an empty function
    // removes it.
    virtual void SetFolderBakeListener(std::function<void(const FolderBakeReport&)> /*listener*/) {}
};

} // namespace GameEngine
