#include "Thumbnails/VideoThumbnailHandler.h"

#include "Logger/Logger.h"
#include "Image/Encode.h"
#include "Image/Resample.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Video/VideoPlayer.h"

#include <cstdint>
#include <filesystem>
#include <thread>
#include <vector>

namespace GameEngine
{

namespace
{

constexpr int kThumbLongEdge = 512;
constexpr float kMinBrightness = 15.0f; // average pixel value threshold to skip dark frames
// Longest this offline extractor blocks for one seek's frame to be decoded.
constexpr float kFrameWaitTimeoutSeconds = 1.0f;

float AveragePixelBrightness(const std::vector<uint8_t>& rgba, int w, int h)
{
    if (rgba.empty())
        return 0.0f;
    uint64_t sum = 0;
    const size_t pixelCount = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < pixelCount; ++i)
    {
        // Approximate luminance: (R + G + B) / 3
        sum += rgba[i * 4 + 0];
        sum += rgba[i * 4 + 1];
        sum += rgba[i * 4 + 2];
    }
    return static_cast<float>(sum) / static_cast<float>(pixelCount * 3);
}

} // namespace

VideoThumbnailHandler::VideoThumbnailHandler(JobSystem::WorkStealingThreadPool& jobs)
    : m_Jobs(jobs)
{
}

std::filesystem::path VideoThumbnailHandler::GetCachePath(const std::filesystem::path& assetPath) const
{
    // Hash the path's native UTF-8 text to create a unique cache filename.
    std::string filename = "vidthumb_" + std::to_string(Hashing::Fnv1a64(PathToNativeUtf8(assetPath))) + ".png";

    if (!m_CacheRoot.empty())
        return m_CacheRoot / filename;

    // Fallback: next to the video file
    return assetPath.parent_path() / (".thumbcache_" + filename);
}

std::string VideoThumbnailHandler::GetOrRequest(const std::filesystem::path& assetPath,
                                                 int /*desiredSize*/,
                                                 std::function<void(const std::string& relPath)> onReady,
                                                 bool /*StaticModelListThumbnail*/)
{
    const auto cachePath = GetCachePath(assetPath);

    // If cached thumbnail exists, return it immediately.
    std::error_code ec;
    if (std::filesystem::exists(cachePath, ec))
    {
        std::string relativePath;
        if (!m_AssetsRoot.empty())
        {
            auto relative = std::filesystem::relative(cachePath, m_AssetsRoot, ec);
            if (!ec && !relative.empty())
                relativePath = PathToUtf8(relative);
        }
        if (relativePath.empty())
            relativePath = PathToUtf8(cachePath);

        if (onReady)
            onReady(relativePath);
        return relativePath;
    }

    // A request for a source being extracted waits for that extraction.
    const std::string key = PathToUtf8(assetPath);
    {
        std::lock_guard<std::mutex> lock(m_State->Mutex);
        if (std::vector<ReadyCallback>* inFlight = m_State->InFlight.Find(key))
        {
            if (onReady)
                inFlight->push_back(std::move(onReady));
            return {};
        }
        std::vector<ReadyCallback>& waiting = m_State->InFlight.GetOrInsert(key);
        if (onReady)
            waiting.push_back(std::move(onReady));
    }

    // Dispatch to a background job for async frame extraction.
    auto assetsRoot = m_AssetsRoot;

    m_Jobs.EnqueueWork([state = m_State, assetPath, cachePath, assetsRoot, key]()
    {
        Video::VideoPlayer player;
        bool extracted = false;

        if (player.Load(PathToUtf8(assetPath)))
        {
            const float duration = player.GetDuration();
            const int srcW = player.GetWidth();
            const int srcH = player.GetHeight();

            if (duration > 0.0f && srcW > 0 && srcH > 0)
            {
                std::vector<uint8_t> frameRGBA(static_cast<size_t>(srcW) * srcH * 4);

                // Try a series of seek positions to find a non-black frame.
                // Start at 10% of duration, then 20%, 30%, etc.
                constexpr float kSeekSteps[] = {0.10f, 0.20f, 0.30f, 0.50f, 0.02f};

                for (float pct : kSeekSteps)
                {
                    const float seekTime = duration * pct;
                    player.Seek(seekTime);
                    // Pump one frame after seek.
                    player.Play();

                    if (player.WaitForFrame(kFrameWaitTimeoutSeconds))
                    {
                        player.GetFrameRGBA(frameRGBA.data());
                        if (AveragePixelBrightness(frameRGBA, srcW, srcH) >= kMinBrightness)
                        {
                            extracted = true;
                            break;
                        }
                    }
                    player.Stop();
                }

                // If all seeks were dark, use the last extracted frame anyway.
                if (!extracted && player.PollNewFrame())
                {
                    player.GetFrameRGBA(frameRGBA.data());
                    extracted = true;
                }

                if (extracted)
                {
                    // Downscale so the long edge is kThumbLongEdge, preserving aspect ratio.
                    const Image::Image8 thumb =
                        Image::ResampleToLongEdge(frameRGBA, static_cast<uint32_t>(srcW), static_cast<uint32_t>(srcH),
                                                  static_cast<uint32_t>(kThumbLongEdge));

                    // Ensure cache directory exists.
                    std::error_code dirEc;
                    std::filesystem::create_directories(cachePath.parent_path(), dirEc);

                    if (thumb.Valid)
                        Image::WritePngFile(cachePath, thumb.Pixels, thumb.Width, thumb.Height);
                }
            }
            player.Unload();
        }

        // Every request that waited for this extraction gets its answer, outside the lock.
        std::vector<ReadyCallback> waiting;
        {
            std::lock_guard<std::mutex> lock(state->Mutex);
            if (std::vector<ReadyCallback>* inFlight = state->InFlight.Find(key))
            {
                waiting = std::move(*inFlight);
                state->InFlight.Erase(key);
            }
        }

        std::string relativePath;
        if (extracted)
        {
            std::error_code ec;
            if (!assetsRoot.empty())
            {
                auto relative = std::filesystem::relative(cachePath, assetsRoot, ec);
                if (!ec && !relative.empty())
                    relativePath = PathToUtf8(relative);
            }
            if (relativePath.empty())
                relativePath = PathToUtf8(cachePath);
        }
        for (const ReadyCallback& callback : waiting)
            callback(relativePath);
    }, JobSystem::JobPriority::Background);

    return {};
}

} // namespace GameEngine
