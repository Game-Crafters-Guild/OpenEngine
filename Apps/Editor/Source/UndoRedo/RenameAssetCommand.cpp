#include "UndoRedo/RenameAssetCommand.h"

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ExpectedAssetWrite.h"
#include "Assets/MaterialAsset.h"
#include "Core/Engine.h"
#include "Engine/Rendering/MaterialCompiler.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Types/PathUtils.h"

#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

bool IsMaterialPath(const std::filesystem::path& path)
{
    return GetAssetTypeFromExtension(PathToUtf8(path.extension())) == AssetType::Material;
}

bool IsMove(const std::filesystem::path& from, const std::filesystem::path& to)
{
    return from.parent_path() != to.parent_path();
}

// Tells the user why `from` keeps its name or its folder, and what to do.
void ShowNotRenamed(const std::filesystem::path& from, const std::filesystem::path& to, std::string_view reasonAndFix)
{
    const bool isMove = IsMove(from, to);
    const char* done = isMove ? "moved" : "renamed";
    Logger::Log::Error("Assets: '{}' was not {} to '{}', {}", PathToNativeUtf8(from), done, PathToNativeUtf8(to),
                       reasonAndFix);
    const std::filesystem::path shownTo = isMove ? to.parent_path().filename() : to.filename();
    ShowSceneViewNoticeOrDialog(isMove ? "Not moved" : "Not renamed",
                                std::format("\"{}\" was not {} to \"{}\", {}", PathToUtf8(from.filename()), done,
                                            PathToUtf8(shownTo), reasonAndFix));
}

// The fix in the notice is not a rename or a move in the editor: that is an undo step of its own, and the next undo
// would take it back.
void ShowTaken(const std::filesystem::path& from, const std::filesystem::path& to, std::string_view taken,
               std::string_view again)
{
    ShowNotRenamed(from, to, std::format("because {}. Use the file manager of your system to move the file or folder "
                                         "that has it to another folder, then {} again.",
                                         taken, again));
}

void ShowNameTaken(const std::filesystem::path& from, const std::filesystem::path& to, std::string_view again)
{
    ShowTaken(from, to,
              IsMove(from, to) ? std::format("the name \"{}\" is taken there", PathToUtf8(to.filename()))
                               : std::string("that name is taken"),
              again);
}

// A file beside its twin is no asset, so that case is refused as a taken name is.
bool DestinationOccupied(const AssetManager* assets, const std::filesystem::path& from,
                         const std::filesystem::path& to, std::string_view again)
{
    if (FileSystem::RenameWouldReplace(from, to))
        ShowNameTaken(from, to, again);
    else if (const AssetPath twin = assets ? assets->GetRegistry().FindUsedTwin(to) : AssetPath();
             !twin.empty() && !FileSystem::IsSameItem(twin, from))
        ShowTaken(from, to, std::format("\"{}\" counts as the same name", PathToUtf8(twin.OnDisk().filename())), again);
    else
        return false;
    return true;
}

bool MoveOnDisk(const std::filesystem::path& from, const std::filesystem::path& to, std::string_view again)
{
    const std::error_code ec = FileSystem::RenameToFreeName(from, to);
    if (ec == std::errc::file_exists)
        ShowNameTaken(from, to, again);
    else if (ec)
        ShowNotRenamed(from, to, std::format("because the system does not {} it ({}). Make sure that no other program "
                                             "has it open and that you can write to {}, then {} again.",
                                             IsMove(from, to) ? "move" : "rename", FileSystem::SystemReason(ec),
                                             IsMove(from, to) ? "the two folders" : "its folder", again));
    return !ec;
}

// An item that cannot be looked at counts as there, so the rename fails and names the cause. A link is an item also
// when its target is missing.
bool IsThere(const std::filesystem::path& path)
{
    return !path.empty() && FileSystem::IsNameTaken(path);
}

} // namespace

RenameAssetCommand::RenameAssetCommand(AssetRenamePlan plan,
                                       AssetManager* assets,
                                       std::function<void(const std::filesystem::path& renamedTo)> onRenamed)
    : m_Plan(std::move(plan)), m_Assets(assets), m_OnRenamed(std::move(onRenamed))
{
    std::error_code ec;
    if (FileSystem::IsLink(m_Plan.From))
        m_Name = "Rename Link";
    else if (std::filesystem::is_directory(m_Plan.From, ec))
        m_Name = "Rename Folder";
}

ReplayResult RenameAssetCommand::TryRedo()
{
    const std::string_view first = IsMove(m_Plan.From, m_Plan.To) ? "move it" : "rename";
    const std::string_view again = std::exchange(m_HasRun, true) ? "redo" : first;
    if (m_IsRenamed) // Play Mode's Apply runs Do a second time
        return ReplayResult::PassedOver;
    const ReplayResult result = Apply(m_Plan.From, m_Plan.To, m_Plan.CompanionFrom, m_Plan.CompanionTo,
                                      Direction::Forward, again);
    m_IsRenamed = result == ReplayResult::Written;
    return result;
}

ReplayResult RenameAssetCommand::TryUndo()
{
    if (!m_IsRenamed)
        return ReplayResult::PassedOver;
    const ReplayResult result = Apply(m_Plan.To, m_Plan.From, m_Plan.CompanionTo, m_Plan.CompanionFrom,
                                      Direction::Back, "undo");
    m_IsRenamed = result != ReplayResult::Written;
    return result;
}

ReplayResult RenameAssetCommand::Apply(const std::filesystem::path& from,
                                       const std::filesystem::path& to,
                                       const std::filesystem::path& companionFrom,
                                       const std::filesystem::path& companionTo,
                                       Direction direction,
                                       std::string_view again)
{
    if (!IsThere(from))
    {
        Logger::Log::Warning("Assets: '{}' is not there, so it does not get the name '{}'.", PathToNativeUtf8(from),
                             PathToNativeUtf8(to));
        return ReplayResult::PassedOver;
    }
    const bool hasCompanion = IsThere(companionFrom);

    // Shader-error entries are keyed by the registry's canonical absolute path,
    // which a plan path from the browser need not match (it can be
    // project-relative). Resolved before the rename — afterwards the registry
    // no longer knows the old paths.
    const std::filesystem::path fromRegistryPath = ResolveRegistryAssetPath(m_Assets, from);
    const std::filesystem::path companionFromRegistryPath =
        ResolveRegistryAssetPath(m_Assets, companionFrom);

    // The pair is renamed whole or not at all: a renamed shader whose material
    // still sits at the old stem has a broken surfaceShader reference. So both
    // names are looked at before the shader moves.
    if (DestinationOccupied(m_Assets, from, to, again))
        return ReplayResult::Refused;
    if (hasCompanion && DestinationOccupied(m_Assets, companionFrom, companionTo, again))
        return ReplayResult::Refused;
    if (!RenameOne(from, to, again))
        return ReplayResult::Refused;
    const bool isCompanionRenamed = hasCompanion && RenameOne(companionFrom, companionTo, again);
    if (hasCompanion && !isCompanionRenamed && RenameOne(to, from, again))
        return ReplayResult::Refused;

    std::error_code ec;
    if (std::filesystem::is_directory(to, ec))
    {
        if (m_OnRenamed)
            m_OnRenamed(to);
        return ReplayResult::Written;
    }
    PurgeShaderErrors(fromRegistryPath);

    const auto renameMaterial = [&from, &to]
    { return RewriteMaterialName(to, PathToUtf8(from.stem()), PathToUtf8(to.stem())); };
    if (IsMaterialPath(to) && RewriteMaterial(to, m_MaterialChange, direction, renameMaterial))
        ReloadMaterial(to);

    if (isCompanionRenamed)
    {
        PurgeShaderErrors(companionFromRegistryPath);
        if (FileSystem::IsLink(companionTo) && !FileSystem::IsLink(to))
            Logger::Log::Warning("'{}' is a link, so its material was not changed and still names the shader '{}'. "
                                 "Select the renamed shader in the material.",
                                 PathToNativeUtf8(companionTo), PathToUtf8(from.filename()));
        const auto renameCompanion = [&]
        {
            const bool referenceRewritten =
                RewriteMaterialShaderReferences(companionTo, PathToUtf8(from.filename()), PathToUtf8(to.filename()));
            const bool nameRewritten =
                RewriteMaterialName(companionTo, PathToUtf8(companionFrom.stem()), PathToUtf8(companionTo.stem()));
            return referenceRewritten || nameRewritten;
        };
        if (RewriteMaterial(companionTo, m_CompanionChange, direction, renameCompanion))
            ReloadMaterial(companionTo);
    }

    if (m_OnRenamed)
        m_OnRenamed(to);
    return ReplayResult::Written;
}

bool RenameAssetCommand::RewriteMaterial(const std::filesystem::path& material, SourceFileChange& change,
                                         Direction direction, const std::function<bool()>& rewrite)
{
    if (direction == Direction::Forward)
        return change.Record(material, rewrite);
    // A link can take the place of the material after the rename. The bytes behind it belong to another material.
    return (!FileSystem::IsLink(material) && change.Undo(material)) || rewrite();
}

bool RenameAssetCommand::RenameOne(const std::filesystem::path& from, const std::filesystem::path& to,
                                   std::string_view again)
{
    if (!m_Assets)
        return MoveOnDisk(from, to, again);

    // Announced before the move, so the watcher's notice of it is this move arriving and is dropped:
    // the call below applies the move, and the report sends its change notice.
    ExpectedAssetWrite move = m_Assets->ExpectWritesUnder(to);
    if (!MoveOnDisk(from, to, again))
        return false;

    // A folder keeps the GUIDs of the assets under it; a folder with no registered asset has
    // nothing to rebind. A link without its target has nothing either.
    std::error_code ec;
    if (!m_Assets->RenameAssetPath(from, to) && std::filesystem::is_regular_file(to, ec))
    {
        // Not a registered asset (or it crossed a source root): rebind by path so
        // the new name is at least known to the registry.
        (void)m_Assets->GetRegistry().TryUnregisterAssetByPath(from);
        (void)m_Assets->RegisterCreatedFile(to);
    }
    move.Report(to);
    return true;
}

// The loaded material keeps the document it was parsed with, and pass-variant
// warming compiles it on worker threads: re-register it from the rewritten file
// now so no NEW compile is enqueued against the old shader name. Variants
// already queued with the old document still run to completion and fail against
// the moved file — ShaderCompilationCache drops those failures (vanished
// material file), and PurgeShaderErrors below clears entries that landed before
// the rename.
void RenameAssetCommand::ReloadMaterial(const std::filesystem::path& materialPath)
{
    if (!m_Assets)
        return;
    const GUID guid = m_Assets->GetRegistry().GetAssetGUID(materialPath);
    if (guid.IsNull() || m_Assets->ReloadAssetNow(guid) != ReloadOutcome::Reloaded)
        return;

    auto* material = dynamic_cast<MaterialAsset*>(m_Assets->GetAsset(guid).get());
    auto* renderServices = EngineCore::GetInstance().GetRenderServices();
    if (!material || !renderServices)
        return;
    renderServices->Materials().Compiler().Clear(guid);
    renderServices->RegisterAndPrewarmMaterial(guid, material->GetDocument());
}

// A renamed file's shader-error entries are keyed to a path nothing can
// recompile: no later success can clear them, so they would sit in the Shader
// Errors panel pointing at a file that no longer exists. Genuine breakage
// re-registers under the new name on the next compile. `oldPath` must be the
// registry's canonical absolute form (ResolveRegistryAssetPath) — the log's
// compare folds but cannot re-base.
void RenameAssetCommand::PurgeShaderErrors(const std::filesystem::path& oldPath)
{
    auto* renderServices = EngineCore::GetInstance().GetRenderServices();
    if (renderServices)
        renderServices->Materials().ShaderErrors().RemoveMaterialAsset(oldPath);
}

} // namespace GameEngine::Editor
