#include "Navigation/NavigationBakedDataSave.h"

#include "Editor/Entities/EntityDisplayName.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/SceneEntityTag.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "PathfindingECS/Navigation.h"
#include "Types/FlatSet.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UI/Controls/MarkdownText.h"

#include <algorithm>
#include <format>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

// A dialog list longer than this plus one shows this many entries, so the closing sentence stays in
// view without scrolling. A cut always hides two entries or more; the editor log has the full list.
constexpr std::size_t kEntriesShownInCutList = 6;

// Preserves the asset root's spelling (including any symbolic link in the root) while taking the
// on-disk letter case beneath it, so writes, ExpectWrite, and registry registration match the
// file watcher under a linked project root.
std::filesystem::path PathWithOnDiskCaseUnderSource(const std::filesystem::path& path, const AssetManager& assets)
{
    const std::filesystem::path onDiskTarget = FileSystem::PathAsOnDisk(path);
    const std::filesystem::path assetRoot = assets.GetAssetRoot();
    if (!assetRoot.empty())
    {
        std::string relative;
        if (AssetRegistry::TryComputeCanonicalRelativePath(FileSystem::PathAsOnDisk(assetRoot), onDiskTarget, relative))
            return assetRoot / PathFromUtf8(relative);
    }
    if (!path.parent_path().empty() && !onDiskTarget.filename().empty())
        return path.parent_path() / onDiskTarget.filename();
    return path;
}

// The file name a surface's baked data takes beside `scenePath`: the scene's name, then the
// surface's scene tag (16 hex digits of its FNV-1a) once it has one, else a new GUID.
std::filesystem::path BakedDataFileFor(ECS::World& world, ECS::EntityHandle entity, const std::filesystem::path& scenePath)
{
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity);
    const std::string identity = tag && !tag->View().empty() ? std::format("{:016x}", Hashing::Fnv1a64(tag->View()))
                                                             : GUID::Generate().ToString();
    return scenePath.parent_path() / (scenePath.stem().string() + "-" + identity + ".navsurface");
}

// True when `stem` is a name BakedDataFileFor gives under `prefix`: the prefix, then a tag's 16 hex
// digits or a GUID's 36 characters. Compared without case.
bool IsSceneFileName(const std::string& stem, const std::string& prefix)
{
    if (!ToLowerAscii(stem).starts_with(ToLowerAscii(prefix)))
        return false;
    const size_t identity = stem.size() - prefix.size();
    return identity == 16 || identity == 36;
}

// The file a surface's baked data goes to. The file its BakedData names is kept when it is this
// scene's (beside it, named after it) and no surface before it in `claimed` writes it; otherwise
// the surface gets its own: a copied surface or a scene saved under a new name never writes into
// another's file.
std::filesystem::path BakedDataTarget(ECS::World& world, ECS::EntityHandle entity,
                                      const Components::NavigationSurface& surface,
                                      const std::filesystem::path& scenePath, AssetRegistry& registry,
                                      const AssetManager& assets, FlatSet<std::string>& claimed)
{
    AssetMetadata metadata{};
    const std::string prefix = scenePath.stem().string() + "-";
    if (!surface.BakedData.IsNull() && registry.TryGetAssetMetadata(surface.BakedData.ToGuid(), metadata) &&
        LowerCaseExtension(metadata.Path) == ".navsurface" &&
        ToLowerAscii(metadata.Path.parent_path().generic_string()) == ToLowerAscii(scenePath.parent_path().generic_string()) &&
        IsSceneFileName(metadata.Path.stem().string(), prefix) && claimed.Insert(ToLowerAscii(metadata.Path.generic_string())))
        return PathWithOnDiskCaseUnderSource(metadata.Path, assets);
    std::filesystem::path target = BakedDataFileFor(world, entity, scenePath);
    while (!claimed.Insert(ToLowerAscii(target.generic_string())))
        target = scenePath.parent_path() / (prefix + GUID::Generate().ToString() + ".navsurface");
    return PathWithOnDiskCaseUnderSource(target, assets);
}

bool SameBytes(const std::filesystem::path& file, const std::vector<uint8>& bytes)
{
    ByteBuffer existing;
    return ReadFileBytesShared(file, existing) && std::ranges::equal(existing, bytes);
}

std::vector<ECS::EntityHandle> SortedNavigationSurfaces(ECS::World& world)
{
    std::vector<ECS::EntityHandle> surfaces;
    world.Query<ECS::Read<Components::NavigationSurface>>().Each(
        [&surfaces](ECS::EntityHandle entity, const Components::NavigationSurface&)
        { surfaces.push_back(entity); });
    // Entity order, so the first of two surfaces that name one file keeps it.
    std::sort(surfaces.begin(), surfaces.end());
    return surfaces;
}

bool IsBakingMeshSurface(const Components::NavigationSurface& surface)
{
    return surface.Mode == Components::NavigationSurfaceMode::Mesh &&
           surface.BakePhase == Components::NavigationBakePhase::Baking;
}

struct BakingSurfaceEntry
{
    std::string DisplayName;
    std::string Status;
};

struct WriteFailureEntry
{
    std::string DisplayName;
    std::string NoticePath;
};

// Strips the leading "Baking: " prefix from FormatBakeStatus so sentences that already state the
// bake is in progress do not repeat the word.
std::string FormatBakingProgress(const Components::NavigationSurface& surface)
{
    constexpr std::string_view kBakingPrefix = "Baking: ";
    std::string status = Navigation::FormatBakeStatus(surface);
    if (status.starts_with(kBakingPrefix))
        status.erase(0, kBakingPrefix.size());
    return status;
}

// Replaces ordinary spaces with no-break spaces so parenthesized tile counts stay on one line.
std::string KeepOnOneLine(std::string_view text)
{
    return ReplaceAll(std::string(text), " ", kNoBreakSpace);
}

// Joins the Markdown bullet lines. A cut list ends with "and N more <pluralNoun>." and the optional
// note; the note names the same noun.
std::string FormatCappedBulletList(const std::vector<std::string>& lines, std::string_view pluralNoun,
                                   std::string_view overflowNote = {})
{
    const std::size_t shownCount = lines.size() > kEntriesShownInCutList + 1u ? kEntriesShownInCutList : lines.size();
    std::vector<std::string> shown;
    shown.reserve(shownCount);
    for (std::size_t index = 0; index < shownCount; ++index)
        shown.push_back(lines[index]);
    std::string list = Join(shown, "\n");
    if (lines.size() > shownCount)
    {
        const std::size_t remaining = lines.size() - shownCount;
        list += "\n\nand " + FormatGroupedInteger(remaining) + " more " + std::string(pluralNoun) + ".";
        if (!overflowNote.empty())
        {
            list += ' ';
            list += overflowNote;
        }
    }
    return list;
}

std::vector<std::string> FormatBakingBulletLines(const std::vector<BakingSurfaceEntry>& baking)
{
    std::vector<std::string> lines;
    lines.reserve(baking.size());
    for (const BakingSurfaceEntry& entry : baking)
        lines.push_back("- \"" + EscapeMarkdownInline(entry.DisplayName) + "\" (" + KeepOnOneLine(entry.Status) + ")");
    return lines;
}

std::vector<std::string> FormatWriteFailureBulletLines(const std::vector<WriteFailureEntry>& writeFailures)
{
    std::vector<std::string> lines;
    lines.reserve(writeFailures.size());
    for (const WriteFailureEntry& failure : writeFailures)
    {
        lines.push_back("- \"" + EscapeMarkdownInline(failure.DisplayName) + "\" (\"" +
                        EscapeMarkdownInline(failure.NoticePath) + "\")");
    }
    return lines;
}

// Project-relative path with on-disk letter case for notices, matching the Assets panel;
// falls back to the full UTF-8 path when outside the project and asset roots.
std::string DisplayPathForNotice(const std::filesystem::path& target, const AssetManager& assets)
{
    const std::filesystem::path onDiskTarget = FileSystem::PathAsOnDisk(target);
    std::string relative;
    const std::filesystem::path& workspaceRoot = EngineCore::GetInstance().GetWorkspaceRoot();
    if (!workspaceRoot.empty() &&
        AssetRegistry::TryComputeCanonicalRelativePath(FileSystem::PathAsOnDisk(workspaceRoot), onDiskTarget, relative))
        return relative;
    if (AssetRegistry::TryComputeCanonicalRelativePath(FileSystem::PathAsOnDisk(assets.GetAssetRoot()), onDiskTarget,
                                                       relative))
        return relative;
    return PathToUtf8(onDiskTarget);
}

std::string FormatWriteFailureLog(std::string_view displayName, std::string_view fullPath)
{
    return std::format(
        "Baked navigation data of navigation surface \"{}\" could not be written to \"{}\". Check that the file is not "
        "read-only or open in another program, then save again. The scene will bake any missing or outdated tiles the "
        "next time it opens.",
        displayName, fullPath);
}

std::string FormatBakingSurfacesLog(const std::vector<BakingSurfaceEntry>& baking)
{
    if (baking.size() == 1u)
    {
        return std::format(
            "Baked navigation data of navigation surface \"{}\" was not saved because its bake is still in progress "
            "({}). The scene will bake any missing or outdated tiles the next time it opens. Save again after the bake "
            "finishes to save the baked navigation data for this surface.",
            baking[0].DisplayName, baking[0].Status);
    }

    std::vector<std::string> lines;
    lines.reserve(baking.size());
    for (const BakingSurfaceEntry& entry : baking)
        lines.push_back("- \"" + entry.DisplayName + "\" (" + entry.Status + ")");
    return "Baked navigation data of these navigation surfaces was not saved because their bakes are still in "
           "progress:\n" +
           Join(lines, "\n") +
           "\n\nThe scene will bake any missing or outdated tiles the next time it opens. Save again after the bakes "
           "finish to save the baked navigation data for these surfaces.";
}

std::string FormatPassiveBakingNotice(const std::vector<BakingSurfaceEntry>& baking)
{
    if (baking.empty())
        return {};
    if (baking.size() == 1u)
        return "Scene saved. 1 navigation surface is still baking; save again when it finishes.";
    return std::format("Scene saved. {} navigation surfaces are still baking; save again when they finish.",
                       FormatGroupedInteger(baking.size()));
}

// The fix paragraph of the failure notice. When an action (a quit, a scene change) goes on after the
// notice, the user cannot save the scene now. The scene bakes when it opens again, so the save waits.
std::string FormatWriteFailureFix(std::size_t writeFailureCount, std::size_t bakingCount, bool actionFollows)
{
    const std::string fileCheck = writeFailureCount == 1u
                                      ? "Check that the file is not read-only or open in another program"
                                      : "Check that the files are not read-only or open in another program";
    if (actionFollows)
        return fileCheck +
               ". When you close this window, the editor goes on with the action you chose. To write the baked "
               "navigation data, open this scene again, wait for its bakes to finish, and save it.";
    const std::string_view bakeWait = bakingCount == 0u   ? ","
                                      : bakingCount == 1u ? ", wait for the bake to finish,"
                                                          : ", wait for the bakes to finish,";
    return fileCheck + std::string(bakeWait) + " then save again.";
}

std::string FormatSaveWarningsNoticeMarkdown(const std::vector<WriteFailureEntry>& writeFailures,
                                             const std::vector<BakingSurfaceEntry>& baking, bool actionFollows)
{
    if (writeFailures.empty())
        return {};

    std::vector<std::string> sections;
    if (writeFailures.size() == 1u)
    {
        sections.push_back(std::format(
            "The scene is saved. Baked navigation data of navigation surface \"{}\" could not be written to \"{}\".",
            EscapeMarkdownInline(writeFailures[0].DisplayName), EscapeMarkdownInline(writeFailures[0].NoticePath)));
    }
    else
    {
        sections.push_back(
            "The scene is saved. Baked navigation data of these navigation surfaces could not be written:\n" +
            FormatCappedBulletList(FormatWriteFailureBulletLines(writeFailures), "files",
                                   "The Log panel lists every file."));
    }

    if (baking.size() == 1u)
    {
        sections.push_back(std::format(
            "Baked navigation data of navigation surface \"{}\" was not saved because its bake is still in progress "
            "({}).",
            EscapeMarkdownInline(baking[0].DisplayName), KeepOnOneLine(baking[0].Status)));
    }
    else if (baking.size() > 1u)
    {
        sections.push_back(
            "Baked navigation data of these navigation surfaces was not saved because their bakes are still in "
            "progress:\n" +
            FormatCappedBulletList(FormatBakingBulletLines(baking), "surfaces"));
    }

    sections.push_back(FormatWriteFailureFix(writeFailures.size(), baking.size(), actionFollows));
    sections.push_back("The scene will bake any missing or outdated tiles the next time it opens.");
    return Join(sections, "\n\n");
}

std::vector<BakingSurfaceEntry> DescribeBakingNavigationSurfaces(ECS::World& world)
{
    std::vector<BakingSurfaceEntry> baking;
    for (const ECS::EntityHandle entity : SortedNavigationSurfaces(world))
    {
        const auto& surface = *world.GetComponent<Components::NavigationSurface>(entity);
        if (IsBakingMeshSurface(surface))
            baking.push_back({EntityDisplayName(world, entity), FormatBakingProgress(surface)});
    }
    return baking;
}

} // namespace

uint64_t ComputeNavigationBakeStateDigest(ECS::World& world, std::size_t surfaceCount)
{
    std::uint64_t sum = 0;
    std::uint64_t parity = 0;
    world.Query<ECS::Read<Components::NavigationSurface>>().Each(
        [&sum, &parity](ECS::EntityHandle entity, const Components::NavigationSurface& surface)
        {
            if (surface.Mode != Components::NavigationSurfaceMode::Mesh)
                return;
            std::uint64_t entry = Hashing::kFnv1a64OffsetBasis;
            entry = Hashing::Fnv1a64Value(entry, entity.Bits());
            entry = Hashing::Fnv1a64Value(entry, surface.BakePhase);
            entry = Hashing::Fnv1a64Value(entry, surface.BakeDone);
            entry = Hashing::Fnv1a64Value(entry, surface.BakeTotal);
            const std::uint64_t mixed = Hashing::SplitMix64(entry);
            sum += mixed;
            parity ^= mixed;
        });
    std::uint64_t digest =
        Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, static_cast<std::uint64_t>(surfaceCount));
    digest = Hashing::HashCombine(digest, sum);
    digest = Hashing::HashCombine(digest, parity);
    return digest;
}

std::string FormatBakingNavigationPromptMarkdown(ECS::World& world, std::string_view baseMessage)
{
    const std::vector<BakingSurfaceEntry> baking = DescribeBakingNavigationSurfaces(world);
    if (baking.empty())
        return {};

    std::string prompt = EscapeMarkdownInline(baseMessage);
    if (baking.size() == 1u)
    {
        prompt += "\n\nNavigation surface \"" + EscapeMarkdownInline(baking[0].DisplayName) +
                  "\" has not finished its bake (" + KeepOnOneLine(baking[0].Status) +
                  ").\n\nSaving now skips its baked navigation data. The scene will bake any missing or outdated tiles "
                  "the next time it opens. Cancel to stay in the scene until the bake finishes.";
        return prompt;
    }

    prompt += "\n\nThese navigation surfaces have not finished their bakes:\n" +
              FormatCappedBulletList(FormatBakingBulletLines(baking), "surfaces") +
              "\n\nSaving now skips their baked navigation data. The scene will bake any missing or outdated tiles "
              "the next time it opens. Cancel to stay in the scene until the bakes finish.";
    return prompt;
}

NavigationBakedDataSaveReport WriteNavigationBakedDataForSave(ECS::World& world,
                                                              const std::filesystem::path& scenePath,
                                                              AssetManager& assets)
{
    AssetRegistry& registry = assets.GetRegistry();
    const std::vector<ECS::EntityHandle> surfaces = SortedNavigationSurfaces(world);
    std::vector<WriteFailureEntry> writeFailures;
    std::vector<BakingSurfaceEntry> bakingSkipped;
    FlatSet<std::string> claimed;
    claimed.Reserve(surfaces.size());
    NavigationBakedDataSaveReport report{};
    for (const ECS::EntityHandle entity : surfaces)
    {
        const auto& surface = *world.GetComponent<Components::NavigationSurface>(entity);
        std::vector<uint8> bytes;
        if (!Navigation::WriteBakedSurface(world, entity, bytes))
        {
            if (IsBakingMeshSurface(surface))
                bakingSkipped.push_back({EntityDisplayName(world, entity), FormatBakingProgress(surface)});
            continue;
        }
        const std::filesystem::path target =
            BakedDataTarget(world, entity, surface, scenePath, registry, assets, claimed);
        if (!SameBytes(target, bytes))
        {
            auto write = assets.ExpectWrite(target);
            if (!FileSystem::ReplaceFileContents(target, {reinterpret_cast<const char*>(bytes.data()), bytes.size()}))
            {
                const std::string displayName = EntityDisplayName(world, entity);
                Logger::Log::Warning("{}", FormatWriteFailureLog(displayName, PathToUtf8(FileSystem::PathAsOnDisk(target))));
                writeFailures.push_back({displayName, DisplayPathForNotice(target, assets)});
                continue;
            }
            write.Report(target);
            ++report.WrittenCount;
        }
        const auto registered = registry.RegisterAssetByPath(target);
        if (!registered.IsOk() || registered.Value() == surface.BakedData.ToGuid())
            continue;
        if (auto* writable = world.GetComponentForWrite<Components::NavigationSurface>(entity))
            writable->BakedData.Set(registered.Value());
    }
    if (!bakingSkipped.empty())
        Logger::Log::Warning("{}", FormatBakingSurfacesLog(bakingSkipped));
    if (!writeFailures.empty())
    {
        report.FailureNoticeMarkdown = FormatSaveWarningsNoticeMarkdown(writeFailures, bakingSkipped, false);
        report.FailureNoticeBeforeActionMarkdown = FormatSaveWarningsNoticeMarkdown(writeFailures, bakingSkipped, true);
    }
    else if (!bakingSkipped.empty())
        report.PassiveNotice = FormatPassiveBakingNotice(bakingSkipped);
    return report;
}

} // namespace GameEngine::Editor
