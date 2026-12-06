// Local fallback provider: offline account, file/slot saves on local disk,
// and deterministic mock achievements/entitlements. This is the provider for
// editor play mode, tests, and player builds without a vendor platform SDK.

#include "PlatformServices/PlatformProviderV1.h"
#include "PlatformServices/PlatformServicesTypes.h"

#include "Core/StandardPaths.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace
{

namespace Limits = GameEngine::PlatformServices::Limits;

constexpr std::string_view kProviderName = "Local";
constexpr std::string_view kProviderVersion = "1.0";
constexpr std::string_view kAccountId = "local-offline";
constexpr std::string_view kAccountDisplayName = "Local User";
// Lives directly in the save root; never collides with slot directories
// (ListSlots only reports directories) or save files (those live inside
// slot directories).
constexpr std::string_view kAchievementsFileName = "achievements.state";

struct LocalProviderState
{
    bool Initialized = false;
    bool SignedIn = false;
    std::filesystem::path SaveRoot;
    std::vector<std::string> Entitlements;
    GameEngine::FlatMap<std::string, GE_PS_AchievementStateV1> Achievements;
    // True from a failed save until a save succeeds. Shutdown saves once more while it is true.
    bool AchievementsUnsaved = false;
    // True while the store exists but cannot be read. The achievement calls then return IOError.
    bool AchievementsUnreadable = false;
};

LocalProviderState& State()
{
    static LocalProviderState s_State;
    return s_State;
}

// Provider entry points may be called from game and script threads
// concurrently; one coarse lock keeps state and filesystem access coherent.
// Kept outside LocalProviderState so Shutdown can reset the state by
// assignment.
std::mutex& StateMutex()
{
    static std::mutex s_Mutex;
    return s_Mutex;
}

std::string_view ToView(GE_PS_Str str)
{
    return std::string_view(str.data ? str.data : "", str.length);
}

GE_PS_Str ToStr(std::string_view view)
{
    return GE_PS_Str{view.data(), static_cast<uint32_t>(view.size())};
}

// Slot and file names form on-disk paths, so they are restricted to a strict
// portable subset: alphanumerics plus '.', '_', '-', no leading dot, bounded
// length. This rejects traversal ("..", separators) by construction. Length
// caps come from the shared portability limits (slots are tighter than
// files). The facade enforces the same caps; this is the filesystem-side
// guard.
bool IsValidName(std::string_view name, size_t maxLength)
{
    if (name.empty() || name.size() > maxLength)
        return false;
    if (name.front() == '.')
        return false;
    for (const char c : name)
    {
        const bool valid = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!valid)
            return false;
    }
    return true;
}

bool IsValidSlot(std::string_view slot)
{
    return IsValidName(slot, Limits::kMaxSlotNameLength);
}

// A name of the temporary-file shape is refused: Initialize removes such a
// file when its writer stopped, and ListFiles must never show it.
bool IsValidFile(std::string_view name)
{
    return IsValidName(name, Limits::kMaxFileNameLength) &&
           !GameEngine::FileSystem::IsTemporarySiblingName(name);
}

// Achievements are mock state for tests/editor play, but they survive
// restarts so play-mode sessions behave like a real platform. One line per
// achievement: "<unlocked>|<current>|<target>|<id>" (id last — it may
// contain '|').
std::filesystem::path AchievementsStorePath(const LocalProviderState& state)
{
    return state.SaveRoot / kAchievementsFileName;
}

// Returns false when the store exists but cannot be read. An unreadable store is not an empty
// store: the map stays empty and nothing may save over the store.
[[nodiscard]] bool LoadAchievements(LocalProviderState& state)
{
    state.Achievements.Clear();
    const std::filesystem::path path = AchievementsStorePath(state);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) && !ec)
        return true;
    std::ifstream stream(path);
    if (!stream)
        return false;
    std::string line;
    while (std::getline(stream, line))
    {
        uint32_t fields[3] = {};
        size_t offset = 0;
        bool valid = true;
        for (uint32_t& field : fields)
        {
            const size_t separator = line.find('|', offset);
            const std::optional<uint64_t> value =
                separator == std::string::npos
                    ? std::nullopt
                    : GameEngine::ParseUnsigned(std::string_view(line).substr(offset, separator - offset));
            if (!value || *value > std::numeric_limits<uint32_t>::max())
            {
                valid = false;
                break;
            }
            field = static_cast<uint32_t>(*value);
            offset = separator + 1;
        }
        if (!valid || offset >= line.size())
            continue;
        state.Achievements.InsertOrAssign(line.substr(offset),
                                          GE_PS_AchievementStateV1{fields[0] != 0 ? 1 : 0, fields[1], fields[2]});
    }
    if (!stream.bad())
        return true;
    state.Achievements.Clear();
    return false;
}

// Reads the store again while it is unreadable. Returns false while it stays unreadable.
[[nodiscard]] bool EnsureAchievementsLoaded(LocalProviderState& state)
{
    if (!state.AchievementsUnreadable)
        return true;
    if (!LoadAchievements(state))
        return false;
    state.AchievementsUnreadable = false;
    return true;
}

// Writes the data to the temporary file and closes it. The check comes after the close, because
// a buffered write can fail only at the close. A failed write removes the file.
bool WriteTemporaryFile(const std::filesystem::path& path, const void* data, size_t size)
{
    {
        std::ofstream stream(path, std::ios::binary | std::ios::trunc);
        if (stream && size > 0)
            stream.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        stream.close();
        if (!stream.fail())
            return true;
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return false;
}

// Writes every achievement through a temporary file, so a failed save keeps the earlier store.
// The state keeps the change in memory. The next save and Shutdown write it again.
[[nodiscard]] GE_PS_Result SaveAchievements(LocalProviderState& state)
{
    std::ostringstream content;
    for (const auto& [id, achievement] : state.Achievements)
    {
        content << achievement.unlocked << '|' << achievement.current << '|'
                << achievement.target << '|' << id << '\n';
    }

    const std::filesystem::path finalPath = AchievementsStorePath(state);
    const std::filesystem::path tempPath = GameEngine::FileSystem::MakeTemporarySiblingPath(finalPath);
    const std::string data = content.str();
    if (WriteTemporaryFile(tempPath, data.data(), data.size()) &&
        GameEngine::FileSystem::PublishFile(tempPath, finalPath))
    {
        state.AchievementsUnsaved = false;
        return GE_PS_Ok;
    }
    if (!state.AchievementsUnsaved)
    {
        LOG_WARNING("Local provider: could not save the achievements to '{}'. The provider saves them again at the "
                    "next unlock or progress change and at shutdown. Make the save folder writable and free disk "
                    "space.",
                    GameEngine::PathToUtf8(finalPath));
    }
    state.AchievementsUnsaved = true;
    return GE_PS_IOError;
}

// Removes the temporary files that a writer which stopped before its rename
// left in the save root and in each slot.
void RemoveOrphanedWrites(const std::filesystem::path& saveRoot)
{
    GameEngine::FileSystem::RemoveOrphanedTemporaryFiles(saveRoot, kAchievementsFileName);
    for (const std::filesystem::path& slot : GameEngine::FileSystem::ListDirectories(saveRoot))
        GameEngine::FileSystem::RemoveOrphanedTemporaryFiles(slot, {});
}

GE_PS_Result Local_Initialize(const GE_PS_ConfigV1* config)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    LocalProviderState& state = State();
    if (state.Initialized)
        return GE_PS_AlreadyInitialized;
    if (config == nullptr)
        return GE_PS_InvalidArgument;

    const std::string_view appName = ToView(config->appName);
    const std::string_view saveRoot = ToView(config->saveRoot);
    if (appName.empty() && saveRoot.empty())
        return GE_PS_InvalidArgument;

    state.SaveRoot = saveRoot.empty() ? GameEngine::StandardPaths::GameSavesRoot(appName)
                                      : GameEngine::PathFromUtf8(saveRoot);

    std::error_code ec;
    std::filesystem::create_directories(state.SaveRoot, ec);
    if (ec)
        return GE_PS_IOError;
    RemoveOrphanedWrites(state.SaveRoot);

    state.Entitlements.clear();
    for (uint32_t i = 0; i < config->entitlementCount; ++i)
        state.Entitlements.emplace_back(ToView(config->entitlements[i]));

    state.AchievementsUnreadable = !LoadAchievements(state);
    if (state.AchievementsUnreadable)
    {
        LOG_WARNING("Local provider: could not read the achievements in '{}'. The achievement calls return IOError "
                    "until the file can be read. Close the program that holds the file, or give read access to it.",
                    GameEngine::PathToUtf8(AchievementsStorePath(state)));
    }
    state.SignedIn = true;
    state.Initialized = true;
    return GE_PS_Ok;
}

void Local_Shutdown(void)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    LocalProviderState& state = State();
    if (state.AchievementsUnsaved && SaveAchievements(state) != GE_PS_Ok)
    {
        LOG_WARNING("Local provider: the achievement changes that could not be saved to '{}' are lost.",
                    GameEngine::PathToUtf8(AchievementsStorePath(state)));
    }
    state = LocalProviderState{};
}

void Local_Tick(void)
{
}

void Local_GetProviderInfo(GE_PS_ProviderInfoV1* outInfo)
{
    outInfo->name = ToStr(kProviderName);
    outInfo->version = ToStr(kProviderVersion);
}

uint32_t Local_GetCapabilities(void)
{
    return GE_PS_Cap_Accounts | GE_PS_Cap_LocalSaves | GE_PS_Cap_Achievements |
           GE_PS_Cap_Entitlements | GE_PS_Cap_OfflineMode;
}

GE_PS_Result Local_GetPrimaryAccount(GE_PS_AccountV1* outAccount)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    const LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    outAccount->id = ToStr(kAccountId);
    outAccount->displayName = ToStr(kAccountDisplayName);
    outAccount->signedIn = state.SignedIn ? 1 : 0;
    outAccount->guestOrOffline = 1;
    return GE_PS_Ok;
}

GE_PS_Result Local_RequestSignIn(void)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    state.SignedIn = true;
    return GE_PS_Ok;
}

GE_PS_Result Local_RequestSignOut(void)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    state.SignedIn = false;
    return GE_PS_Ok;
}

GE_PS_Result Local_ListSlots(GE_PS_StringSinkFn sink, void* userData)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    const LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;

    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(state.SaveRoot, ec))
    {
        if (!entry.is_directory())
            continue;
        const std::string name = GameEngine::PathToUtf8(entry.path().filename());
        if (IsValidSlot(name))
            sink(ToStr(name), userData);
    }
    return ec ? GE_PS_IOError : GE_PS_Ok;
}

GE_PS_Result Local_ListFiles(GE_PS_Str slot, GE_PS_StringSinkFn sink, void* userData)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    const LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    if (!IsValidSlot(ToView(slot)))
        return GE_PS_InvalidArgument;

    const std::filesystem::path slotPath = state.SaveRoot / ToView(slot);
    std::error_code ec;
    if (!std::filesystem::is_directory(slotPath, ec))
        return GE_PS_NotFound;

    for (const auto& entry : std::filesystem::directory_iterator(slotPath, ec))
    {
        if (!entry.is_regular_file())
            continue;
        const std::string name = GameEngine::PathToUtf8(entry.path().filename());
        if (IsValidFile(name))
            sink(ToStr(name), userData);
    }
    return ec ? GE_PS_IOError : GE_PS_Ok;
}

GE_PS_Result Local_ReadFile(GE_PS_Str slot, GE_PS_Str name, GE_PS_BytesSinkFn sink, void* userData)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    const LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    if (!IsValidSlot(ToView(slot)) || !IsValidFile(ToView(name)))
        return GE_PS_InvalidArgument;

    const std::filesystem::path filePath = state.SaveRoot / ToView(slot) / ToView(name);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(filePath, ec))
        return GE_PS_NotFound;

    std::ifstream stream(filePath, std::ios::binary);
    if (!stream)
        return GE_PS_IOError;
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(stream)),
                               std::istreambuf_iterator<char>());
    if (stream.bad())
        return GE_PS_IOError;

    sink(bytes.data(), bytes.size(), userData);
    return GE_PS_Ok;
}

GE_PS_Result Local_WriteFile(GE_PS_Str slot, GE_PS_Str name, const uint8_t* data, uint64_t size)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    const LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    if (!IsValidSlot(ToView(slot)) || !IsValidFile(ToView(name)))
        return GE_PS_InvalidArgument;
    if (data == nullptr && size > 0)
        return GE_PS_InvalidArgument;

    const std::filesystem::path slotPath = state.SaveRoot / ToView(slot);
    std::error_code ec;
    std::filesystem::create_directories(slotPath, ec);
    if (ec)
        return GE_PS_IOError;

    // Write through a temporary file of this write only, then rename it.
    // An interrupted write never leaves a truncated save, and two
    // processes never write the same temporary file.
    const std::filesystem::path finalPath = slotPath / ToView(name);
    const std::filesystem::path tempPath = GameEngine::FileSystem::MakeTemporarySiblingPath(finalPath);
    if (!WriteTemporaryFile(tempPath, data, size))
        return GE_PS_IOError;
    if (!GameEngine::FileSystem::PublishFile(tempPath, finalPath))
        return GE_PS_IOError;
    return GE_PS_Ok;
}

GE_PS_Result Local_DeleteFile(GE_PS_Str slot, GE_PS_Str name)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    const LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    if (!IsValidSlot(ToView(slot)) || !IsValidFile(ToView(name)))
        return GE_PS_InvalidArgument;

    const std::filesystem::path filePath = state.SaveRoot / ToView(slot) / ToView(name);
    std::error_code ec;
    if (!std::filesystem::remove(filePath, ec) || ec)
        return ec ? GE_PS_IOError : GE_PS_NotFound;
    return GE_PS_Ok;
}

GE_PS_Result Local_DeleteSlot(GE_PS_Str slot)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    const LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    if (!IsValidSlot(ToView(slot)))
        return GE_PS_InvalidArgument;

    const std::filesystem::path slotPath = state.SaveRoot / ToView(slot);
    std::error_code ec;
    if (!std::filesystem::is_directory(slotPath, ec))
        return GE_PS_NotFound;
    std::filesystem::remove_all(slotPath, ec);
    return ec ? GE_PS_IOError : GE_PS_Ok;
}

GE_PS_Result Local_GetFileInfo(GE_PS_Str slot, GE_PS_Str name, GE_PS_FileInfoV1* outInfo)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    const LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    if (outInfo == nullptr || !IsValidSlot(ToView(slot)) || !IsValidFile(ToView(name)))
        return GE_PS_InvalidArgument;

    const std::filesystem::path filePath = state.SaveRoot / ToView(slot) / ToView(name);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(filePath, ec))
        return GE_PS_NotFound;
    const uint64_t size = std::filesystem::file_size(filePath, ec);
    if (ec)
        return GE_PS_IOError;
    const std::filesystem::file_time_type writeTime = std::filesystem::last_write_time(filePath, ec);
    if (ec)
        return GE_PS_IOError;

    // Converts file_clock to system_clock through the offset between the two clocks now.
    // Some libc++ versions do not have std::chrono::clock_cast.
    const auto systemTime = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        writeTime - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    outInfo->sizeBytes = size;
    outInfo->lastWriteUnixMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(systemTime.time_since_epoch()).count();
    return GE_PS_Ok;
}

GE_PS_Result Local_Commit(GE_PS_Str slot)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    // Local writes are already durable (temp + rename); nothing to sync.
    if (!State().Initialized)
        return GE_PS_NotInitialized;
    if (!IsValidSlot(ToView(slot)))
        return GE_PS_InvalidArgument;
    return GE_PS_Ok;
}

GE_PS_Result Local_UnlockAchievement(GE_PS_Str id)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    const std::string_view idView = ToView(id);
    if (idView.empty())
        return GE_PS_InvalidArgument;
    if (!EnsureAchievementsLoaded(state))
        return GE_PS_IOError;

    GE_PS_AchievementStateV1& achievement = state.Achievements.GetOrInsert(std::string(idView));
    achievement.unlocked = 1;
    if (achievement.target > 0)
        achievement.current = achievement.target;
    return SaveAchievements(state);
}

GE_PS_Result Local_SetAchievementProgress(GE_PS_Str id, uint32_t current, uint32_t target)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    const std::string_view idView = ToView(id);
    if (idView.empty() || target == 0)
        return GE_PS_InvalidArgument;
    if (!EnsureAchievementsLoaded(state))
        return GE_PS_IOError;

    GE_PS_AchievementStateV1& achievement = state.Achievements.GetOrInsert(std::string(idView));
    achievement.current = current;
    achievement.target = target;
    if (current >= target)
        achievement.unlocked = 1;
    return SaveAchievements(state);
}

GE_PS_Result Local_GetAchievementState(GE_PS_Str id, GE_PS_AchievementStateV1* outState)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    const std::string_view idView = ToView(id);
    if (idView.empty())
        return GE_PS_InvalidArgument;
    if (!EnsureAchievementsLoaded(state))
        return GE_PS_IOError;

    // Untouched achievements report a default (locked, zero progress) state
    // rather than NotFound — the provider has no achievement schema to
    // validate ids against.
    const GE_PS_AchievementStateV1* const achievement = state.Achievements.Find(std::string(idView));
    *outState = achievement != nullptr ? *achievement : GE_PS_AchievementStateV1{};
    return GE_PS_Ok;
}

GE_PS_Result Local_HasEntitlement(GE_PS_Str id, int32_t* outHas)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    const LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    const std::string_view idView = ToView(id);
    *outHas = 0;
    for (const std::string& entitlement : state.Entitlements)
    {
        if (entitlement == idView)
        {
            *outHas = 1;
            break;
        }
    }
    return GE_PS_Ok;
}

GE_PS_Result Local_ListEntitlements(GE_PS_StringSinkFn sink, void* userData)
{
    const std::lock_guard<std::mutex> lock(StateMutex());
    const LocalProviderState& state = State();
    if (!state.Initialized)
        return GE_PS_NotInitialized;
    for (const std::string& entitlement : state.Entitlements)
        sink(ToStr(entitlement), userData);
    return GE_PS_Ok;
}

const GE_PlatformProviderV1 kLocalProviderTable = {
    /*abiMajor*/ 1,
    /*abiMinor*/ 1,
    /*sizeBytes*/ sizeof(GE_PlatformProviderV1),
    &Local_Initialize,
    &Local_Shutdown,
    &Local_Tick,
    &Local_GetProviderInfo,
    &Local_GetCapabilities,
    &Local_GetPrimaryAccount,
    &Local_RequestSignIn,
    &Local_RequestSignOut,
    &Local_ListSlots,
    &Local_ListFiles,
    &Local_ReadFile,
    &Local_WriteFile,
    &Local_DeleteFile,
    &Local_Commit,
    &Local_UnlockAchievement,
    &Local_SetAchievementProgress,
    &Local_GetAchievementState,
    &Local_HasEntitlement,
    &Local_ListEntitlements,
    // No native platform UI: NULL maps to Unsupported in the facade.
    /*ShowAchievements*/ nullptr,
    /*ShowAccountPicker*/ nullptr,
    /*ShowStorePage*/ nullptr,
    &Local_DeleteSlot,
    &Local_GetFileInfo,
};

} // namespace

extern "C" const GE_PlatformProviderV1* GE_GetPlatformProviderV1(void)
{
    return &kLocalProviderTable;
}
