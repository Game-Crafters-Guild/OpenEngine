#pragma once
#include <filesystem>
#include <string>

namespace GameEngine {

// A stable identifier of a workspace, computed from its project root.
class WorkspaceId {
public:
    /// The first 16 hex digits of the SHA-1 of the canonical `projectRoot` in its native form, read as UTF-8.
    /// The root does not have to exist. It names the project's user settings folder and its compile server's pipe.
    /// Never throws: when the query of the canonical form fails (a link loop, a folder without search permission),
    /// the id is made from the root's lexically normal form. A root whose text differs from its canonical form (a
    /// link, a relative root, another letter case on Windows or macOS) gets another id while its query fails.
    static std::string Compute(const std::filesystem::path& projectRoot);
};

} // namespace GameEngine
