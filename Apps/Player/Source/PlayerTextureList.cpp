#include "PlayerTextureList.h"

#include "Engine/Rendering/ResidentTextureReport.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <fstream>
#include <utility>

namespace GameEngine
{

PlayerTextureList::PlayerTextureList(std::filesystem::path path)
    : m_Path(std::move(path))
{
}

bool PlayerTextureList::IsWaiting() const
{
    return !m_Path.empty() && !m_Written;
}

bool PlayerTextureList::Observe(size_t pendingTextures, size_t retiredTextures, uint64 textureBytes)
{
    return m_Settle.Observe(pendingTextures, retiredTextures, textureBytes);
}

void PlayerTextureList::Take(Engine::Renderer::ResidentTextureReport report, uint64 frame)
{
    const bool waitEnded = m_Settle.Frames() >= PlayerTextureListSettle::kMaxFrames;
    if (!report.Steady && !waitEnded)
    {
        m_Settle.Restart();
        return;
    }
    report.Frame = frame;
    report.Settled = m_Settle.Settled() && report.Steady;
    m_Written = true;
    Write(report);
}

void PlayerTextureList::LogIfNotWritten() const
{
    if (!IsWaiting())
        return;
    Logger::Log::Error("Player: --texture-list '{}' was not written: the run ended {} frame(s) into the wait for "
                       "settled textures. Run longer, or remove --quit-after.",
                       PathToUtf8(m_Path), m_Settle.Frames());
}

void PlayerTextureList::Write(const Engine::Renderer::ResidentTextureReport& report) const
{
    std::ofstream file(m_Path, std::ios::binary | std::ios::trunc);
    file << Engine::Renderer::ResidentTextureReportToJson(report) << '\n';
    if (!file)
    {
        Logger::Log::Error("Player: could not write --texture-list '{}'. Check that its folder exists and is writable.",
                           PathToUtf8(m_Path));
        return;
    }
    Logger::Log::Info("Player: wrote texture list '{}' at frame {}: backend {}, {} listed texture(s) {} B + "
                      "remainder {} B in {} label(s) = {} B; device texture total {} B; settled {}",
                      PathToUtf8(m_Path), report.Frame, report.Backend, report.Listed.size(), report.ListedBytes,
                      report.RemainderBytes, report.Remainder.size(), report.ListedBytes + report.RemainderBytes,
                      report.TotalBytes, report.Settled);
    if (!report.Balanced())
        Logger::Log::Error("Player: texture list does not balance: listed {} B + remainder {} B = {} B, but the device "
                           "texture total is {} B",
                           report.ListedBytes, report.RemainderBytes, report.ListedBytes + report.RemainderBytes,
                           report.TotalBytes);
    if (!report.Settled)
        Logger::Log::Error("Player: texture list taken unsettled after {} frames: textures kept loading or the total "
                           "kept moving",
                           m_Settle.Frames());
}

} // namespace GameEngine
