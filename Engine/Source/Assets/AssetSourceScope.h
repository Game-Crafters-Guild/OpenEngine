#pragma once

// The files a model load may read: those in the asset sources of the project that runs the load.

#include <filesystem>
#include <optional>

namespace GameEngine {

class AssetRegistry;

/// The asset sources of the asset manager that runs a load on this thread, else of the engine's asset manager.
/// With no asset manager no project bounds the load, and every file is in scope.
class AssetSourceScope
{
  public:
    AssetSourceScope();
    /// The asset sources of `registry`: the scope of a load step.
    explicit AssetSourceScope(const AssetRegistry& registry) : m_Registry(&registry) {}

    /// True when a project bounds the load.
    bool IsBounded() const { return m_Registry != nullptr; }

    /// True when the load may read `file`: no project bounds the load, or `file` (made absolute and
    /// lexically normal) lies in one of its asset sources.
    bool Contains(const std::filesystem::path& file) const;

    /// Contains for a thread that must not reach the disk (FileSystem::NoFileIoScope): true when the absolute
    /// `file` is spelled in an asset source, false when it is on no source's drive, nullopt when only its
    /// symbolic links on the disk can tell, and for a relative `file`.
    std::optional<bool> ContainsWithoutDisk(const std::filesystem::path& file) const;

    /// True when a search for a file outside the project may read `file`: no project bounds the load, or `file`
    /// (made absolute) is on the drive of one of its asset sources (for a share, its server). Reads no file system.
    bool IsOnSourceDrive(const std::filesystem::path& file) const;

    /// The registry's warning that `model` names `file` outside the project, once per pair for the registry.
    void WarnFileOutside(const std::filesystem::path& model, const std::filesystem::path& file) const;

  private:
    const AssetRegistry* m_Registry = nullptr;
};

} // namespace GameEngine
