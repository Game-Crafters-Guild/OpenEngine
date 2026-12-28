#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/PathUtils.h"
#include <chrono>

namespace GameEngine {

Asset::Asset(const GUID& guid, AssetType type, AssetPath path, String typeId)
    : m_Guid(guid)
    , m_Type(type)
    , m_TypeIdString(std::move(typeId))
    , m_Path(std::move(path))
    , m_State(AssetState::Unloaded)
{
    if (m_TypeIdString.empty())
    {
        m_TypeIdString = AssetTypeToString(type);
    }
    m_TypeId = HashAssetTypeId(m_TypeIdString);

    UpdateLastModifiedTime();
}

String Asset::GetName() const {
    return m_Name.empty() ? GetAssetNameFromPath(PathToUtf8(m_Path.OnDisk().filename())) : m_Name;
}

String Asset::GetExtension() const {
    return LowerCaseExtension(m_Path);
}

std::filesystem::file_time_type Asset::GetLastModified() const {
    if (Exists()) {
        try {
            std::filesystem::path extendedPath;
            return std::filesystem::last_write_time(FileSystem::SystemPathOf(m_Path, extendedPath));
        } catch (...) {
            // Return cached value if filesystem operation fails
            return m_LastModified;
        }
    }
    return m_LastModified;
}

bool Asset::Exists() const {
    if (FileSystem::MountedContent().Find(m_Path) == FileSystem::ContentSources::Found::Archive)
        return true;
    try {
        // The extended form past the 260 characters of a plain Windows path.
        std::filesystem::path extendedPath;
        return std::filesystem::exists(FileSystem::SystemPathOf(m_Path, extendedPath));
    } catch (...) {
        return false;
    }
}

ReloadOutcome Asset::Reload() {
    // Sample the timestamp before the read, not after: a write that lands while
    // we are reading leaves a newer one on disk, and stamping that would retire
    // bytes we never saw. Stamping an older timestamp only costs another pass.
    const std::filesystem::file_time_type observed = GetLastModified();

    // Read first. Unloading before the read is what lets a deleted file, a
    // half-written save or a sharing violation strip a perfectly good loaded
    // asset; the bytes have to be in hand before the live payload is touched.
    ByteBuffer data;
    if (!ReadFileBytesShared(m_Path, data)) {
        return ReloadOutcome::Failed;
    }

    // Record the file time of the bytes that were read, whether or not they load.
    // GetLastModified() returns it when the file cannot be read.
    m_LastModified = observed;

    // No bytes is not a payload. A save that truncates before it writes puts
    // the file through zero length first, and that is a change a watcher
    // reports, so an empty read is a save in progress far more often than a
    // file somebody emptied — the same reading AssetIOService takes on the
    // async path. The live payload beats nothing either way.
    //
    // No retry sleep here: this runs inline on the main thread. The writing
    // half of the save raises its own change, so the finished file reloads on
    // its own.
    if (data.Size() == 0) {
        return ReloadOutcome::Deferred;
    }

    if (!ReloadFromData(data)) {
        return ReloadOutcome::Failed;
    }

    PostLoad();
    return ReloadOutcome::Reloaded;
}

bool Asset::ReloadFromData(std::span<const uint8> data) {
    Unload();
    return LoadFromData(data);
}

bool Asset::AdoptReload(Asset& staged) {
    if (!AdoptReloadedPayload(staged)) {
        return false;
    }

    // Same bookkeeping tail as Reload(): the asset now carries the payload of
    // the current on-disk bytes.
    m_SourceContent = staged.m_SourceContent;
    SetState(AssetState::Loaded);
    UpdateLastModifiedTime();
    return true;
}

void Asset::UpdateLastModifiedTime() const {
    if (Exists()) {
        try {
            std::filesystem::path extendedPath;
            m_LastModified = std::filesystem::last_write_time(FileSystem::SystemPathOf(m_Path, extendedPath));
        } catch (...) {
            // Ignore filesystem errors
        }
    }
}

} // namespace GameEngine
