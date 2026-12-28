#pragma once

#include "AssetCore/GUID.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/AssetTypeId.h"
#include "AssetCore/AssetFileContent.h"
#include "AssetCore/AssetPath.h"
#include "Types/Types.h"
#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace GameEngine {

class AssetManager;
struct SaveResult;

/**
 * @brief What a Reload() attempt did to the asset.
 *
 * Deferred is not a failure: the file was readable but had no bytes yet,
 * which is the state a truncate-then-write save passes through. The live
 * payload is kept and nothing went wrong, so callers that report failures
 * must not report this one.
 */
enum class ReloadOutcome {
    Reloaded, ///< The asset now holds the file's bytes.
    Deferred, ///< The read came back empty; a save is in progress.
    Failed    ///< The file could not be read, or its bytes were rejected.
};

/**
 * @brief Base class for all assets
 *
 * This is the core asset interface that all asset types must implement.
 * It provides basic functionality for asset identification, loading, and state management.
 */
class Asset {
public:
    /**
     * @brief Constructor
     * @param guid Unique identifier for the asset
     * @param type Type of the asset
     * @param path File path to the asset
     * @param typeId Programmable type id string (optional; defaults to AssetTypeToString(type))
     */
    Asset(const GUID& guid, AssetType type, AssetPath path, String typeId = {});

    /**
     * @brief Virtual destructor
     */
    virtual ~Asset() = default;

    /**
     * @brief Get asset GUID
     * @return The unique identifier for this asset
     */
    const GUID& GetGUID() const { return m_Guid; }

    /**
     * @brief Get asset type
     * @return The type of this asset
     */
    AssetType GetType() const { return m_Type; }

    /**
     * @brief Get programmable type id (hashed)
     */
    AssetTypeId GetTypeId() const { return m_TypeId; }

    /**
     * @brief Get programmable type id string (authoritative for persistence/debugging)
     */
    const String& GetTypeIdString() const { return m_TypeIdString; }

    /**
     * @brief Get asset file path
     * @return The file of this asset, with the name that it has on disk
     */
    const AssetPath& GetPath() const { return m_Path; }

    /**
     * @brief Get asset loading state
     * @return The current loading state of this asset
     */
    AssetState GetState() const { return m_State.load(std::memory_order_relaxed); }

    /**
     * @brief Get asset name (the file name without its whole registered extension)
     * @return The registry's AssetMetadata::Name, as spelled on disk, for an asset the AssetManager
     * created; GetAssetNameFromPath of GetPath() for one built without it.
     */
    String GetName() const;

    /**
     * @brief Get file extension
     * @return The file extension of the asset in lower case (Warm.CUBE gives ".cube")
     */
    String GetExtension() const;

    /**
     * @brief Get last modified time
     * @return The last modification time of the asset file
     */
    std::filesystem::file_time_type GetLastModified() const;

    /**
     * @brief Check if asset file exists
     * @return true if a packed file of the game's mounted content (FileSystem::MountedContent) holds the
     * asset file, or the file exists on disk
     */
    bool Exists() const;

    /**
     * @brief Load asset from file
     * @return true if loading was successful, false otherwise
     */
    virtual bool Load() = 0;

    /**
     * @brief Load asset from memory data (for async loading)
     * @param data The raw data to load from
     * @return true if loading was successful, false otherwise
     */
    virtual bool LoadFromData(std::span<const uint8> data) = 0;

    /**
     * @brief Unload asset from memory
     */
    virtual void Unload() = 0;

    /**
     * @brief Reload the asset from its file.
     *
     * The file is read before the loaded payload is touched, so a missing,
     * locked, unreadable or still-empty file leaves the asset exactly as it
     * was. An empty read is never adopted: a save that truncates before it
     * writes passes through zero length, so on a reload zero bytes mean a save
     * in progress, whether or not this type would accept an empty file on an
     * initial load. Anything else goes through ReloadFromData().
     *
     * A rejected or empty file is not read again until a watcher or a writer
     * reports the next change to it. The writing half of a truncate-then-write
     * is such a change, so the finished file still reloads.
     *
     * @return Reloaded once the asset holds the file's bytes, Deferred when
     *         the read came back empty, Failed when the file could not be
     *         read or its bytes were rejected.
     */
    ReloadOutcome Reload();

    /**
     * @brief True when this asset type can hot-reload through the async
     * pipeline: a fresh instance is decoded on worker threads and its payload
     * is adopted in place on the main thread via AdoptReload(). Types
     * returning true must implement AdoptReloadedPayload().
     */
    virtual bool SupportsAsyncReload() const { return false; }

    /**
     * @brief Names the stored payload that this asset holds, such as the cooked artifact of a texture.
     * Equal names hold equal bytes, so an async reload that ends at this name keeps the payload.
     * Empty when the payload has no such name. Call it where no reload can be adopted: on the main
     * thread or in an ECS wave.
     */
    virtual String GetPayloadName() const { return {}; }

    /**
     * @brief Adopt the payload of a freshly decoded instance of this asset
     * (main thread, cheap member swaps only). Equivalent to Reload() with the
     * read+decode already done: on success this object holds the new payload
     * (its pointer identity is unchanged — consumers holding Asset* stay
     * valid) and `staged` holds the previous payload, released when the
     * caller drops it. Returns false when `staged` is not adoptable (wrong
     * concrete type); the caller falls back to an inline Reload().
     */
    bool AdoptReload(Asset& staged);

    /**
     * @brief Post-load hook invoked after Load() / LoadFromData() succeeds.
     *
     * Runs on every load path (initial load, reload, sync, async) so derived
     * classes can put data-dependent build steps here without worrying about
     * which path produced the data. Default is a no-op. Overrides MUST NOT
     * throw — exceptions during hot-reload would unwind with the asset in a
     * Loaded-but-PostLoad-incomplete state.
     *
     * AssetManager::CheckForReloads invokes Reload() (and therefore PostLoad)
     * from the main thread after taking a shared_ptr snapshot of the loaded
     * asset. Overrides should still prefer local state only; re-entering
     * AssetManager APIs during reload can schedule additional work and event
     * dispatch while the current reload is still completing.
     *
     * Loaders that bypass AssetManager (direct calls to Load/LoadFromData on
     * a freshly-constructed Asset) are responsible for calling PostLoad
     * themselves on success; AssetManager and Asset::Reload() do this for
     * their callers.
     */
    virtual void PostLoad() {}

    /**
     * @brief The GUIDs of the assets that this asset's PostLoad registered beside it, as its own data. When the
     * asset manager takes this asset out of the registry, it takes these out too and does not unload them.
     */
    virtual Vector<GUID> GetPublishedAssetGuids() const { return {}; }

    /**
     * @brief Get memory usage of this asset in bytes
     * @return Estimated memory usage in bytes
     */
    virtual size_t GetMemoryUsage() const { return 0; }

    /**
     * @brief Check if asset is loaded
     * @return true if the asset is in the Loaded state
     */
    bool IsLoaded() const { return GetState() == AssetState::Loaded; }

    /**
     * @brief Check if asset is loading
     * @return true if the asset is in the Loading state
     */
    bool IsLoading() const { return GetState() == AssetState::Loading; }

    /**
     * @brief Check if asset failed to load
     * @return true if the asset is in the Failed state
     */
    bool HasFailed() const { return GetState() == AssetState::Failed; }

    /**
     * @brief True after a reload that the file's bytes refused, until the file loads: the asset holds its last good
     * content, and not what the file holds. A type that saves with ReplaceAssetFile and whose ReloadFromData keeps that
     * content says so here.
     */
    virtual bool KeptAfterRefusal() const { return false; }

    /**
     * @brief Expires when this object is destroyed, so work that outlives it (an editor undo entry) can
     * tell whether it may still reach it
     */
    std::weak_ptr<const void> Liveness() const { return m_Liveness; }

protected:
    /**
     * @brief Replace the loaded payload with the current file bytes, for
     * Reload(). The default unloads and loads from `data`.
     *
     * Override this in types whose consumers hold handles into the payload:
     * such a type parses `data` into a candidate first and commits into the
     * live objects only once the whole candidate parsed, so that returning
     * false leaves every consumer on the last good payload. The default
     * implementation cannot offer that — Unload() has already run by the time
     * LoadFromData() can fail.
     *
     * @return true when the asset now holds the payload of `data`.
     */
    virtual bool ReloadFromData(std::span<const uint8> data);

    /**
     * @brief Type-specific payload adoption for AdoptReload: swap the decoded
     * data members with `staged` (same concrete type, freshly loaded).
     * Non-payload user state (e.g. sampler settings) stays untouched, exactly
     * as it survives a Reload(). Runs on the main thread and must stay cheap —
     * member swaps, no decoding, no I/O.
     */
    virtual bool AdoptReloadedPayload(Asset& staged) { (void)staged; return false; }

    /**
     * @brief Set the loading state of the asset. An asset that is not loaded holds nothing of its file, so every
     * state but Loaded also drops what KeepSourceContent kept.
     * @param state The new state to set
     */
    void SetState(AssetState state)
    {
        if (state != AssetState::Loaded)
            m_SourceContent.reset();
        m_State.store(state, std::memory_order_relaxed);
    }

    /**
     * @brief Says that the asset holds `bytes`, the content of its file. A type that saves its own file
     * (ReplaceAssetFile) calls this in each load that worked; without it every save over an existing file is refused.
     */
    void KeepSourceContent(std::string_view bytes) { m_SourceContent = AssetFileContentOf(bytes); }

    /**
     * @brief Update the last modified time cache
     */
    void UpdateLastModifiedTime() const;

private:
    /**
     * @brief The asset's file moved. Owner thread only, and only through
     * AssetManager::RenameAssetPath, which keeps the registry binding and this path in step.
     */
    friend class AssetManager;
    friend SaveResult CheckAssetSave(const Asset& asset);
    friend SaveResult ReplaceAssetFile(const Asset& asset, const std::filesystem::path& file, std::string_view bytes);
    void SetPath(AssetPath path) { m_Path = std::move(path); }
    /** The file's spelling, from the registry. Set where the path is set, by the AssetManager. */
    void SetName(String name) { m_Name = std::move(name); }

    GUID m_Guid;                                                    ///< Unique identifier
    AssetType m_Type;                                              ///< Asset type
    AssetTypeId m_TypeId = 0;                                      ///< Programmable type id hash
    String m_TypeIdString;                                         ///< Programmable type id string
    AssetPath m_Path;                                              ///< File path
    String m_Name;                                                 ///< Name as spelled; empty = GetAssetNameFromPath(path)
    // Relaxed atomic: a script reads IsLoaded from any thread while a loader thread sets it.
    // It orders nothing; what a loaded asset holds is published by its own synchronization.
    std::atomic<AssetState> m_State;                               ///< Loading state
    mutable std::filesystem::file_time_type m_LastModified;       ///< Last modification time of the file
    mutable std::optional<AssetFileContent> m_SourceContent;      ///< What the file held at the last good load or save
    std::shared_ptr<const void> m_Liveness = std::make_shared<const bool>(true); ///< See Liveness()

    DISALLOW_COPY_AND_ASSIGN(Asset);
};

/**
 * @brief Asset metadata structure
 *
 * Contains all the information needed to identify and create an asset.
 */
struct AssetMetadata {
    GUID Guid;                          ///< Unique identifier
    AssetType Type;                     ///< Asset type
    String TypeId;                      ///< Programmable type id string (may be custom)
    AssetPath Path;                     ///< File path
    String Name;                        ///< Asset name
    String Extension;                   ///< File extension
    /// @brief Last modification time. ADVISORY: at warm-start, populated
    /// from the snapshot's recorded mtime — may be stale relative to
    /// disk if the file was edited offline without bumping its parent
    /// dir's mtime. Consumers needing the authoritative value must stat
    /// the file themselves.
    std::filesystem::file_time_type LastModified;
    /// @brief File size in bytes. ADVISORY: same staleness contract as
    /// LastModified. Anything that depends on the size matching disk
    /// (integrity checks, streaming chunk sizing) must re-stat.
    size_t FileSize;

    // Dependency information
    Vector<GUID> Dependencies;          ///< Assets this asset depends on
    Vector<String> DependencyPaths;     ///< Dependency paths (for debugging/logging)
    bool DependenciesExtracted = false; ///< Whether dependencies have been extracted

    /// @brief True when AssetRegistry::HasAssetFile said that the asset has a file. False does not say that the file is
    /// gone. Only the registry writes it.
    bool HasKnownFile = false;

    /**
     * @brief Default constructor
     */
    AssetMetadata() : Type(AssetType::Unknown), FileSize(0) {}

    /**
     * @brief Check if metadata is valid
     */
    bool IsValid() const {
        return !Guid.IsNull() && Type != AssetType::Unknown && !Path.empty();
    }
};

} // namespace GameEngine
