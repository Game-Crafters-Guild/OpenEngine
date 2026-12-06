#pragma once

#include "PlayerTextureListSettle.h"
#include "Types/Types.h"

#include <cstddef>
#include <filesystem>

namespace GameEngine
{
namespace Engine::Renderer
{
struct ResidentTextureReport;
}

/// The Player's --texture-list: waits for a settled frame after the startup scene is ready, then writes
/// the resident texture report to the path once. An empty path asks for no report.
class PlayerTextureList
{
public:
    explicit PlayerTextureList(std::filesystem::path path);

    /// True while a path is given and the report is not written.
    [[nodiscard]] bool IsWaiting() const;
    /// Advances the wait by one frame. Returns true when the caller is to read the report now.
    bool Observe(size_t pendingTextures, size_t retiredTextures, uint64 textureBytes);
    /// Takes the report that the caller read after Observe returned true. When the total moved during the
    /// read, the wait starts again, unless the wait ran out. Otherwise the report is written, settled or not.
    void Take(Engine::Renderer::ResidentTextureReport report, uint64 frame);
    /// Logs an error when the run ends before the report is written.
    void LogIfNotWritten() const;

private:
    void Write(const Engine::Renderer::ResidentTextureReport& report) const;

    std::filesystem::path m_Path;
    PlayerTextureListSettle m_Settle;
    bool m_Written = false;
};

} // namespace GameEngine
