#pragma once

// The atlas previews that the model inspector shows: made in memory from a far form's file when the inspector asks for
// one, as a texture that the UI of every editor window draws by name. Nothing is written to disk.

#include "AssetCore/GUID.h"
#include "JobSystem/TaskHandle.h"
#include "Rendering/Core/Handle.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>

namespace GameEngine
{
class UIManager;
struct FarCombination;
namespace Engine::Renderer
{
class RenderServices;
} // namespace Engine::Renderer

namespace Editor
{

/// A made preview: its UI texture name, and what the far form file that it was made from holds.
struct FarFormPreview
{
    /// The UI texture name; empty before the first preview is made.
    std::string Name;
    std::filesystem::path File;
    uint32 FrameCount = 0;
    uint32 FrameSize = 0;
    uint64 FileBytes = 0;
};

/// Owned by FarRepresentationBakeService; every call is on the frame thread.
class FarFormPreviews
{
  public:
    explicit FarFormPreviews(Engine::Renderer::RenderServices& services);
    ~FarFormPreviews();
    FarFormPreviews(const FarFormPreviews&) = delete;
    FarFormPreviews& operator=(const FarFormPreviews&) = delete;

    /// The inspector shows the far form `identity`: its preview is made once its file is baked, and again after each
    /// new file, until the far form is forgotten.
    void Ask(uint64 identity);

    /// For a far form whose current file `file` is baked: starts the decode of an asked preview, and makes the
    /// texture of a decoded one. A new file keeps the last preview until the preview of the new file is made. Returns
    /// the preview that is made, with an empty name before the first one.
    const FarFormPreview& Update(uint64 identity, const std::filesystem::path& file, const GUID& model,
                                 const FarCombination& combination);

    /// No placement asks for the far form now: its preview is retired and the ask is dropped.
    void Forget(uint64 identity);

    /// Binds each made preview to `ui`, the UI of window `windowId`, and unbinds from it the textures of retired
    /// previews. A retired texture is discarded once no window that still ticks holds it. A window that does not
    /// tick in a full round of the other windows counts as closed.
    void Bind(uint64 windowId, UIManager& ui);

    /// Discards every texture before the renderer is torn down, with no unbind: the windows' UIs go with it. Later
    /// calls make no texture.
    void Release();

  private:
    struct Job;
    struct Preview;
    // A texture bound to one window's UI under one name.
    struct Binding
    {
        std::string Name;
        Rendering::TextureHandle Texture;
    };
    // What one window's UI holds.
    struct Window
    {
        UIManager* Ui = nullptr;
        Vector<Binding> Bound;
        bool Ticking = true;
    };

    // Runs as a job: reads the file and decodes one level of map 0.
    static void Decode(Job& job);
    Rendering::TextureHandle MakeTexture(const Job& job) const;
    // Moves the preview's texture to the retired list; the decode in flight goes to the orphans.
    void RetireTexture(Preview& preview);
    void StopDecode(Preview& preview);
    // Marks the windows that did not tick since `windowId` last ticked as closed.
    void TrackRound(uint64 windowId);
    // True when `binding` is the texture of a made preview under its name.
    bool IsLive(const Binding& binding) const;
    static bool Holds(const Window& window, Rendering::TextureHandle texture);
    bool IsHeldByATickingWindow(Rendering::TextureHandle texture) const;
    // Unbinds from the window's UI each binding that is not live any more.
    void UnbindStale(Window& window);
    // Discards each retired texture that no ticking window holds.
    void DiscardUnheldRetired();

    // Null once the renderer is released.
    Engine::Renderer::RenderServices* m_Services = nullptr;
    std::weak_ptr<std::atomic<bool>> m_ServicesAlive;
    // By identity, each far form whose preview the inspector asked for.
    FlatMap<uint64, std::unique_ptr<Preview>> m_Previews;
    Vector<Rendering::TextureHandle> m_Retired;
    FlatMap<uint64, Window> m_Windows;
    // The windows that ticked since the first of them ticked last.
    Vector<uint64> m_Round;
    // The decode jobs of retired previews, until they end.
    Vector<JobSystem::TaskHandle> m_OrphanJobs;
};

} // namespace Editor
} // namespace GameEngine
