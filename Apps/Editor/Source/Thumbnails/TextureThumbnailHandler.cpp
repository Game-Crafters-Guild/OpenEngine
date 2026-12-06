#include "Thumbnails/TextureThumbnailHandler.h"

#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Image/Decode.h"
#include "Image/Encode.h"
#include "Image/ImageHeader.h"
#include "Image/Resample.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <span>
#include <string_view>
#include <utility>

namespace GameEngine
{

namespace
{

std::atomic<uint64_t> g_DecodeAttempts{0};

// Plain-text reason when an image header cannot be parsed.
std::string_view DescribeUnreadableHeaderReason(std::span<const uint8_t> bytes)
{
    if (bytes.size() > Image::kMaxDecodeInputBytes)
        return "file is larger than the image decoder limit";
    switch (Image::ReadImageFileFormat(bytes))
    {
    case Image::ImageFileFormat::Webp:
        return "WebP format is not supported";
    case Image::ImageFileFormat::Png:
    case Image::ImageFileFormat::Jpeg:
    case Image::ImageFileFormat::Gif:
        return "corrupt or truncated image header";
    case Image::ImageFileFormat::Other:
        return "unrecognized or invalid image header";
    }
    return "unrecognized or invalid image header";
}

std::filesystem::path MakeCachePath(const std::filesystem::path& cacheRoot,
                                    const std::filesystem::path& assetPath,
                                    int longEdge)
{
    std::string cacheName = TextureThumbnailHandler::MakeCacheFileName(assetPath);
    if (longEdge != TextureThumbnailHandler::kThumbLongEdge)
        cacheName.insert(cacheName.size() - std::string_view(".png").size(), "_" + std::to_string(longEdge));
    return cacheRoot / cacheName;
}

bool IsCacheFileReadOnly(const std::filesystem::path& cachePath)
{
    std::error_code ec;
    const std::filesystem::file_status status = std::filesystem::status(cachePath, ec);
    return !ec && std::filesystem::exists(status) &&
           (status.permissions() & std::filesystem::perms::owner_write) == std::filesystem::perms::none;
}

} // namespace

TextureThumbnailHandler::TextureThumbnailHandler(JobSystem::WorkStealingThreadPool& jobSystem)
    : m_JobSystem(jobSystem)
{
}

TextureThumbnailHandler::~TextureThumbnailHandler()
{
    std::unique_lock<std::mutex> lock(m_Mutex);
    m_Stopping = true;
    m_Queue.clear();
    // Dropping the jobs drops their callbacks: the panels and grids that
    // registered them are torn down alongside the service, so a late
    // invocation would run against freed state.
    m_Jobs.Clear();
    // A decode already past its dequeue holds copies of everything it needs and
    // finishes on its own; waiting for it here is what guarantees no callback
    // runs after this destructor returns. Jobs still queued in the pool return
    // as soon as they see m_Stopping, and EnqueueWork never drops one.
    m_Idle.wait(lock, [this] { return m_DecodesInFlight == 0; });
}

void TextureThumbnailHandler::SetCacheRoot(const std::filesystem::path& root)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_CacheRoot = root;
}

void TextureThumbnailHandler::ResetForProjectSwitch()
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_Queue.clear();
    // A running job keeps its own copy of the paths it was given and finishes
    // against the old project's cache root; erasing the map drops its callbacks,
    // so nothing from the closed project reaches the new project's UI.
    m_Jobs.Clear();
    m_Declined.Clear();
}

uint64_t TextureThumbnailHandler::GetDecodeAttemptCount()
{
    return g_DecodeAttempts.load(std::memory_order_relaxed);
}

std::string TextureThumbnailHandler::MakeCacheFileName(const std::filesystem::path& assetPath)
{
    std::string key = assetPath.generic_string();
    std::replace(key.begin(), key.end(), '\\', '/');
    const std::size_t h = std::hash<std::string>{}(key);
    return "texthumb_" + std::to_string(h) + ".png";
}

bool TextureThumbnailHandler::IsDecodableSourceExtension(const std::filesystem::path& assetPath)
{
    const auto ext = LowerCaseExtension(assetPath);
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" ||
           ext == ".tga" || ext == ".hdr";
}

std::string TextureThumbnailHandler::GetOrRequest(
    const std::filesystem::path& assetPath,
    int desiredSize,
    std::function<void(const std::string& relPath)> onReady,
    bool /*StaticModelListThumbnail*/)
{
    if (!IsDecodableSourceExtension(assetPath))
        return {};

    // A caller asking for more pixels than the cache holds gets the source. The
    // asset preview panes size their request to the viewport (up to 4096), and
    // answering those from a 512-pixel cache would quietly downgrade the surface
    // people inspect textures on.
    if (desiredSize > kThumbLongEdge)
        return {};

    bool answers = false;
    return RequestCachedImage(assetPath, kThumbLongEdge, std::move(onReady), &answers);
}

std::string TextureThumbnailHandler::GetOrRequestInlineImage(const std::filesystem::path& image,
                                                             std::function<void(const std::string& path)> onReady)
{
    // An empty answer from the cache is the source itself when it is no larger than the copy
    // would be, and no image otherwise.
    auto answer = [this, image, onReady = std::move(onReady)](const std::string& cached) {
        if (!cached.empty())
            onReady(cached);
        else
            onReady(IsSmallSource(image, kInlineImageLongEdge) ? image.generic_string() : std::string());
    };
    if (!IsDecodableSourceExtension(image))
    {
        answer({});
        return {};
    }
    bool answers = false;
    std::string cached = RequestCachedImage(image, kInlineImageLongEdge, answer, &answers);
    if (cached.empty() && !answers)
        answer({});
    return cached;
}

std::string TextureThumbnailHandler::MakeJobKey(const std::filesystem::path& assetPath, int longEdge)
{
    // The tile image keeps the bare path as its key.
    return longEdge == kThumbLongEdge ? assetPath.generic_string()
                                      : assetPath.generic_string() + "|" + std::to_string(longEdge);
}

bool TextureThumbnailHandler::IsSmallSource(const std::filesystem::path& assetPath, int longEdge) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const DeclineEntry* declined = m_Declined.Find(MakeJobKey(assetPath, longEdge));
    return declined && declined->Reason == DeclineReason::SmallSource;
}

std::string TextureThumbnailHandler::RequestCachedImage(const std::filesystem::path& assetPath, int longEdge,
                                                        ReadyCallback onReady, bool* outAnswers)
{
    *outAnswers = false;
    std::filesystem::path cacheRoot;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Stopping)
            return {};
        cacheRoot = m_CacheRoot;
    }

    // No project open yet: keep the raw source rather than writing a cache file
    // somewhere the project doesn't own.
    if (cacheRoot.empty())
        return {};

    // The source stamp decides both whether a cached image is current and
    // whether a previous decline still applies.
    std::error_code ec;
    const FileTime sourceTime = std::filesystem::last_write_time(assetPath, ec);
    if (ec)
        return {};

    const std::string key = MakeJobKey(assetPath, longEdge);
    bool declinedBefore = false;
    bool recheckCacheUnwritable = false;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (const DeclineEntry* declined = m_Declined.Find(key))
        {
            if (declined->Time == sourceTime)
            {
                declinedBefore = true;
                recheckCacheUnwritable = (declined->Reason == DeclineReason::CacheUnwritable);
            }
            else
            {
                m_Declined.Erase(key); // the source changed; decide again
            }
        }
    }

    std::filesystem::path cachePath;
    if (recheckCacheUnwritable)
    {
        cachePath = MakeCachePath(cacheRoot, assetPath, longEdge);
        // Recheck outside m_Mutex: normal requests skip this path, and filesystem
        // I/O must not run under the lock.
        if (!IsCacheFileReadOnly(cachePath))
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            const DeclineEntry* declined = m_Declined.Find(key);
            if (declined && declined->Time == sourceTime &&
                declined->Reason == DeclineReason::CacheUnwritable)
            {
                m_Declined.Erase(key);
                declinedBefore = false;
            }
            else if (!declined || declined->Time != sourceTime)
            {
                declinedBefore = false;
            }
        }
    }

    // A request for a source declined before is answered as the first request was, with no decode.
    // The answer runs outside m_Mutex: the service's answer asks the handler for the decline.
    if (declinedBefore)
    {
        *outAnswers = true;
        if (onReady)
            onReady({});
        return {};
    }

    if (cachePath.empty())
        cachePath = MakeCachePath(cacheRoot, assetPath, longEdge);

    const FileTime cacheTime = std::filesystem::last_write_time(cachePath, ec);
    if (!ec && cacheTime >= sourceTime)
    {
        // Absolute, as the scene and material cache hits in ThumbnailService
        // return — the UI layer accepts both absolute and Assets/-relative paths.
        const std::string abs = cachePath.generic_string();
        if (onReady)
            onReady(abs);
        return abs;
    }

    bool dispatch = false;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Stopping)
            return {};

        if (Job* running = m_Jobs.Find(key))
        {
            // Ride the queued or running job instead of decoding the same
            // source twice; the decode collects callbacks when it finishes.
            if (onReady)
                running->Callbacks.push_back(std::move(onReady));
            *outAnswers = true;
            return {};
        }

        Job job;
        job.SourcePath = assetPath;
        job.CachePath = cachePath;
        job.SourceTime = sourceTime;
        job.LongEdge = longEdge;
        if (onReady)
            job.Callbacks.push_back(std::move(onReady));
        m_Jobs.InsertOrAssign(key, std::move(job));
        m_Queue.push_back(key);

        if (m_DecodesInFlight < kMaxDecodesInFlight)
        {
            ++m_DecodesInFlight;
            dispatch = true;
        }
    }

    // Published outside m_Mutex: in the pool's inline mode the job body runs
    // right here, and it takes that lock.
    *outAnswers = true;
    if (dispatch)
        EnqueueDecodeJob();

    // Nothing yet — ThumbnailService falls back to the raw source path for this
    // request and swaps in the thumbnail when the callback fires.
    return {};
}

bool TextureThumbnailHandler::AllowsRawSourceFallback(const std::filesystem::path& assetPath) const
{
    // A compressed file's byte size does not bound its decoded dimensions.
    // Keep the type icon for formats we cannot probe; full previews are not
    // subject to this small-tile guard.
    if (!IsDecodableSourceExtension(assetPath))
        return false;

    std::lock_guard<std::mutex> lock(m_Mutex);
    const DeclineEntry* declined = m_Declined.Find(assetPath.generic_string());
    if (!declined)
        return false; // no verdict yet (decode pending): the PNG callback is coming
    return declined->Reason == DeclineReason::SmallSource;
}

bool TextureThumbnailHandler::IsUndecodable(const std::filesystem::path& assetPath) const
{
    if (!IsDecodableSourceExtension(assetPath))
        return false;

    FileTime declinedTime{};
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        const DeclineEntry* declined = m_Declined.Find(assetPath.generic_string());
        if (!declined || declined->Reason != DeclineReason::Undecodable)
            return false;
        declinedTime = declined->Time;
    }

    // Reopen the verdict outside m_Mutex when the file on disk has changed.
    std::error_code ec;
    const FileTime currentTime = std::filesystem::last_write_time(assetPath, ec);
    return ec || currentTime == declinedTime;
}

void TextureThumbnailHandler::EnqueueDecodeJob()
{
    m_JobSystem.EnqueueWork([this] { DecodeNextQueuedThumbnail(); },
                            JobSystem::JobPriority::Background);
}

void TextureThumbnailHandler::ReleaseDecodeSlotLocked()
{
    if (--m_DecodesInFlight == 0)
        m_Idle.notify_all();
}

void TextureThumbnailHandler::DecodeNextQueuedThumbnail()
{
    std::string key;
    std::filesystem::path sourcePath;
    std::filesystem::path cachePath;
    FileTime sourceTime{};
    int longEdge = kThumbLongEdge;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        bool found = false;
        while (!m_Stopping && !m_Queue.empty())
        {
            key = std::move(m_Queue.front());
            m_Queue.pop_front();

            const Job* job = m_Jobs.Find(key);
            if (!job)
                continue;
            sourcePath = job->SourcePath;
            cachePath = job->CachePath;
            sourceTime = job->SourceTime;
            longEdge = job->LongEdge;
            found = true;
            break;
        }
        if (!found)
        {
            ReleaseDecodeSlotLocked();
            return;
        }
    }

    DeclineReason declineReason = DeclineReason::Undecodable;
    Outcome outcome = Outcome::Retry;
    try
    {
        outcome = GenerateThumbnail(sourcePath, cachePath, sourceTime, longEdge, &declineReason);
    }
    catch (const std::exception& error)
    {
        Logger::Log::Warning("TextureThumbnailHandler: decoding '{}' failed: {}",
                             PathToUtf8(sourcePath), error.what());
    }
    catch (...)
    {
        Logger::Log::Warning("TextureThumbnailHandler: decoding '{}' failed", PathToUtf8(sourcePath));
    }

    std::vector<ReadyCallback> callbacks;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (Job* finished = m_Jobs.Find(key))
        {
            callbacks = std::move(finished->Callbacks);
            m_Jobs.Erase(key);
        }
        if (outcome == Outcome::Declined)
            m_Declined.InsertOrAssign(key, DeclineEntry{sourceTime, declineReason});
        if (m_Stopping)
            callbacks.clear();
    }

    const std::string result =
        (outcome == Outcome::Written) ? cachePath.generic_string() : std::string();
    for (auto& callback : callbacks)
    {
        // A subscriber failure must not skip another subscriber or strand the
        // decode slot that shutdown waits for.
        try
        {
            callback(result);
        }
        catch (const std::exception& error)
        {
            Logger::Log::Warning("TextureThumbnailHandler: callback failed: {}", error.what());
        }
        catch (...)
        {
            Logger::Log::Warning("TextureThumbnailHandler: callback failed");
        }
    }

    // The slot stays claimed while the callbacks run, so the destructor's wait
    // covers them too. Chain rather than loop: each decode is its own pool task,
    // so Normal-priority work is scheduled between thumbnails instead of behind
    // a worker held for the whole queue.
    bool chain = false;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (!m_Stopping && !m_Queue.empty())
            chain = true;
        else
            ReleaseDecodeSlotLocked();
    }
    if (chain)
        EnqueueDecodeJob();
}

TextureThumbnailHandler::Outcome TextureThumbnailHandler::GenerateThumbnail(
    const std::filesystem::path& sourcePath,
    const std::filesystem::path& cachePath,
    FileTime sourceTime,
    int longEdge,
    DeclineReason* outDeclineReason)
{
    ByteBuffer bytes;
    if (!ReadFileBytesShared(sourcePath, bytes) || bytes.Size() == 0)
    {
        // A failed or empty read says nothing about the source (a locked file,
        // a transient share violation). Retrying costs one read; remembering it
        // would cost the thumbnail for the rest of the session. (A race with an
        // in-place writer surfaces as truncated BYTES, not a failed read — that
        // path lands on Declined below, keyed to the pre-write timestamp, and
        // the writer's mtime bump reopens the decision.)
        Logger::Log::Debug("TextureThumbnailHandler: cannot read '{}'", PathToUtf8(sourcePath));
        return Outcome::Retry;
    }

    // Header first: dimensions decide whether a full decode fits the pixel budget.
    const Image::ImageHeader header = Image::ReadImageHeader(bytes);
    if (!header.Valid)
    {
        Logger::Log::Warning("TextureThumbnailHandler: cannot decode '{}': {}",
                             PathToUtf8(sourcePath), DescribeUnreadableHeaderReason(bytes));
        *outDeclineReason = DeclineReason::Undecodable;
        return Outcome::Declined;
    }

    const uint64_t sourcePixels = static_cast<uint64_t>(header.Width) * header.Height;
    if (sourcePixels > kMaxSourcePixels)
    {
        Logger::Log::Debug(
            "TextureThumbnailHandler: '{}' is {}x{}, past the {} pixel decode budget",
            PathToUtf8(sourcePath), header.Width, header.Height, kMaxSourcePixels);
        *outDeclineReason = DeclineReason::TooLarge;
        return Outcome::Declined;
    }

    g_DecodeAttempts.fetch_add(1, std::memory_order_relaxed);
    const Image::Image8 decoded = Image::Decode8(bytes, PathToUtf8(sourcePath), Image::DecodeChannels::Rgba);
    if (!decoded.Valid || decoded.Width == 0 || decoded.Height == 0)
    {
        *outDeclineReason = DeclineReason::Undecodable;
        return Outcome::Declined;
    }

    // The compressed bytes are dead once the pixels exist, and two decodes
    // holding both at once is the peak this handler is budgeted against.
    bytes = ByteBuffer();

    // Already thumbnail-sized and verified decodable: writing a second copy on
    // disk produces nothing smaller, so the service serves the source itself.
    if (static_cast<int64_t>(std::max(decoded.Width, decoded.Height)) <= longEdge)
    {
        *outDeclineReason = DeclineReason::SmallSource;
        return Outcome::Declined;
    }
    

    // sRGB-aware filtering: browsing is dominated by color textures, and
    // averaging those in gamma space darkens every thumbnail. Alpha weights the
    // color taps and stays off the transfer curve.
    const Image::Image8 resized = Image::ResampleToLongEdge(decoded.Pixels, decoded.Width, decoded.Height,
                                                            static_cast<uint32_t>(longEdge));
    if (!resized.Valid)
    {
        Logger::Log::Warning("TextureThumbnailHandler: downscale failed for '{}'",
                             PathToUtf8(sourcePath));
        return Outcome::Retry;
    }

    std::error_code ec;
    std::filesystem::create_directories(cachePath.parent_path(), ec);

    // Stage beside the destination; FileSystem owns unique naming and the
    // platform's publication semantics (atomic replacement where supported).
    const std::filesystem::path tempPath = FileSystem::MakeTemporarySiblingPath(cachePath);

    if (!Image::WritePngFile(tempPath, resized.Pixels, resized.Width, resized.Height))
    {
        Logger::Log::Warning("TextureThumbnailHandler: failed to write '{}'", PathToUtf8(tempPath));
        std::filesystem::remove(tempPath, ec);
        return Outcome::Retry;
    }

    if (!GameEngine::FileSystem::PublishFile(tempPath, cachePath))
    {
        std::error_code cacheError;
        const FileTime cacheTime = std::filesystem::last_write_time(cachePath, cacheError);
        // Another writer won the race only when the file on disk is current for this source.
        if (!cacheError && cacheTime >= sourceTime)
            return Outcome::Written;

        // Decline only when the existing cache file itself is read-only; every other failed
        // publish (such as another program holding the file open) is transient and retried.
        if (IsCacheFileReadOnly(cachePath))
        {
            *outDeclineReason = DeclineReason::CacheUnwritable;
            return Outcome::Declined;
        }
        return Outcome::Retry;
    }

    return Outcome::Written;
}

} // namespace GameEngine
