#include "PlatformServices/PlatformProviderV1.h"
#include "PlatformServices/PlatformServices.h"

#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <share.h>
#else
#include <unistd.h>
#endif

namespace PS = GameEngine::PlatformServices;

namespace
{

// Keyed by process id so parallel test runs on one machine don't share a
// save root.
std::filesystem::path TestSaveRoot()
{
#ifdef _WIN32
    const int processId = _getpid();
#else
    const int processId = getpid();
#endif
    return std::filesystem::temp_directory_path() / "GEPlatformServicesTests" /
           std::to_string(processId);
}

std::vector<uint8_t> Bytes(std::initializer_list<uint8_t> values)
{
    return std::vector<uint8_t>(values);
}

// The facade is a process-wide singleton, so every test goes through this
// fixture to guarantee a clean Initialize/Shutdown bracket and an empty
// save root.
class PlatformServicesTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        PS::Get().Shutdown();
        std::filesystem::remove_all(TestSaveRoot());

        PS::Config config;
        config.AppName = "PlatformServicesTests";
        config.SaveRootOverride = TestSaveRoot();
        config.MockEntitlements = {"base-game", "dlc-1"};
        ASSERT_EQ(PS::Get().Initialize(config), PS::Result::Ok);
    }

    void TearDown() override
    {
        PS::Get().Shutdown();
        std::filesystem::remove_all(TestSaveRoot());
    }
};

TEST(PlatformServicesLifecycle, CallsBeforeInitializeReturnNotInitialized)
{
    PS::Get().Shutdown();
    std::vector<std::string> slots;
    EXPECT_EQ(PS::Get().ListSlots(slots), PS::Result::NotInitialized);
    PS::Account account;
    EXPECT_EQ(PS::Get().GetPrimaryAccount(account), PS::Result::NotInitialized);
    EXPECT_EQ(PS::Get().GetCapabilities(), 0u);
    EXPECT_FALSE(PS::Get().IsInitialized());
}

TEST(PlatformServicesLifecycle, InitializeRequiresAppNameOrSaveRoot)
{
    PS::Get().Shutdown();
    EXPECT_EQ(PS::Get().Initialize(PS::Config{}), PS::Result::InvalidArgument);
    EXPECT_FALSE(PS::Get().IsInitialized());
}

TEST_F(PlatformServicesTest, DoubleInitializeReturnsAlreadyInitialized)
{
    PS::Config config;
    config.AppName = "PlatformServicesTests";
    EXPECT_EQ(PS::Get().Initialize(config), PS::Result::AlreadyInitialized);
}

TEST_F(PlatformServicesTest, ReportsLocalProvider)
{
    const PS::ProviderInfo info = PS::Get().GetProviderInfo();
    EXPECT_EQ(info.Name, "Local");
    EXPECT_FALSE(info.Version.empty());
}

TEST_F(PlatformServicesTest, CapabilitiesMatchLocalProvider)
{
    EXPECT_TRUE(PS::Get().Supports(PS::Capability::Accounts));
    EXPECT_TRUE(PS::Get().Supports(PS::Capability::LocalSaves));
    EXPECT_TRUE(PS::Get().Supports(PS::Capability::Achievements));
    EXPECT_TRUE(PS::Get().Supports(PS::Capability::Entitlements));
    EXPECT_TRUE(PS::Get().Supports(PS::Capability::OfflineMode));
    EXPECT_FALSE(PS::Get().Supports(PS::Capability::CloudSaves));
    EXPECT_FALSE(PS::Get().Supports(PS::Capability::PlatformUI));
}

// Game code must branch from capabilities, not provider identity: this is
// the capability-driven path a CloudSaves-less build takes.
TEST_F(PlatformServicesTest, CapabilityBranchSkipsCloudSync)
{
    ASSERT_EQ(PS::Get().WriteFile("slot0", "state.bin", Bytes({1})), PS::Result::Ok);
    if (PS::Get().Supports(PS::Capability::CloudSaves))
    {
        FAIL() << "Local provider must not report CloudSaves";
    }
    // Commit is still valid without cloud saves; the provider decides it is
    // a local flush / no-op.
    EXPECT_EQ(PS::Get().Commit("slot0"), PS::Result::Ok);
}

TEST_F(PlatformServicesTest, PrimaryAccountIsOfflineGuest)
{
    PS::Account account;
    ASSERT_EQ(PS::Get().GetPrimaryAccount(account), PS::Result::Ok);
    EXPECT_FALSE(account.Id.empty());
    EXPECT_FALSE(account.DisplayName.empty());
    EXPECT_TRUE(account.SignedIn);
    EXPECT_TRUE(account.GuestOrOffline);
}

TEST_F(PlatformServicesTest, SignOutAndSignInToggleAccountState)
{
    ASSERT_EQ(PS::Get().RequestSignOut(), PS::Result::Ok);
    PS::Account account;
    ASSERT_EQ(PS::Get().GetPrimaryAccount(account), PS::Result::Ok);
    EXPECT_FALSE(account.SignedIn);

    ASSERT_EQ(PS::Get().RequestSignIn(), PS::Result::Ok);
    ASSERT_EQ(PS::Get().GetPrimaryAccount(account), PS::Result::Ok);
    EXPECT_TRUE(account.SignedIn);
}

TEST_F(PlatformServicesTest, WriteReadRoundTripPreservesBytes)
{
    const std::vector<uint8_t> payload = Bytes({0x00, 0xFF, 0x42, 0x00, 0x7F});
    ASSERT_EQ(PS::Get().WriteFile("slot1", "save.bin", payload), PS::Result::Ok);

    std::vector<uint8_t> readBack;
    ASSERT_EQ(PS::Get().ReadFile("slot1", "save.bin", readBack), PS::Result::Ok);
    EXPECT_EQ(readBack, payload);
}

TEST_F(PlatformServicesTest, OverwriteReplacesContent)
{
    ASSERT_EQ(PS::Get().WriteFile("slot1", "save.bin", Bytes({1, 2, 3})), PS::Result::Ok);
    ASSERT_EQ(PS::Get().WriteFile("slot1", "save.bin", Bytes({9})), PS::Result::Ok);

    std::vector<uint8_t> readBack;
    ASSERT_EQ(PS::Get().ReadFile("slot1", "save.bin", readBack), PS::Result::Ok);
    EXPECT_EQ(readBack, Bytes({9}));
}

TEST_F(PlatformServicesTest, EmptyFileRoundTrips)
{
    ASSERT_EQ(PS::Get().WriteFile("slot1", "empty.bin", {}), PS::Result::Ok);
    std::vector<uint8_t> readBack = Bytes({1});
    ASSERT_EQ(PS::Get().ReadFile("slot1", "empty.bin", readBack), PS::Result::Ok);
    EXPECT_TRUE(readBack.empty());
}

TEST_F(PlatformServicesTest, SlotsAreCreatedImplicitlyAndListed)
{
    std::vector<std::string> slots;
    ASSERT_EQ(PS::Get().ListSlots(slots), PS::Result::Ok);
    EXPECT_TRUE(slots.empty());

    ASSERT_EQ(PS::Get().WriteFile("alpha", "a.bin", Bytes({1})), PS::Result::Ok);
    ASSERT_EQ(PS::Get().WriteFile("beta", "b.bin", Bytes({2})), PS::Result::Ok);

    ASSERT_EQ(PS::Get().ListSlots(slots), PS::Result::Ok);
    ASSERT_EQ(slots.size(), 2u);
    EXPECT_NE(std::find(slots.begin(), slots.end(), "alpha"), slots.end());
    EXPECT_NE(std::find(slots.begin(), slots.end(), "beta"), slots.end());
}

TEST_F(PlatformServicesTest, ListFilesReturnsSlotContents)
{
    ASSERT_EQ(PS::Get().WriteFile("slot1", "a.bin", Bytes({1})), PS::Result::Ok);
    ASSERT_EQ(PS::Get().WriteFile("slot1", "b.bin", Bytes({2})), PS::Result::Ok);

    std::vector<std::string> files;
    ASSERT_EQ(PS::Get().ListFiles("slot1", files), PS::Result::Ok);
    ASSERT_EQ(files.size(), 2u);

    EXPECT_EQ(PS::Get().ListFiles("missing-slot", files), PS::Result::NotFound);
}

TEST_F(PlatformServicesTest, DeleteRemovesFile)
{
    ASSERT_EQ(PS::Get().WriteFile("slot1", "save.bin", Bytes({1})), PS::Result::Ok);
    ASSERT_EQ(PS::Get().DeleteFile("slot1", "save.bin"), PS::Result::Ok);

    std::vector<uint8_t> readBack;
    EXPECT_EQ(PS::Get().ReadFile("slot1", "save.bin", readBack), PS::Result::NotFound);
    EXPECT_EQ(PS::Get().DeleteFile("slot1", "save.bin"), PS::Result::NotFound);
}

TEST_F(PlatformServicesTest, DeleteSlotRemovesTheSlotAndItsFiles)
{
    ASSERT_EQ(PS::Get().WriteFile("slot1", "a.bin", Bytes({1})), PS::Result::Ok);
    ASSERT_EQ(PS::Get().WriteFile("slot1", "b.bin", Bytes({2})), PS::Result::Ok);
    ASSERT_EQ(PS::Get().WriteFile("slot2", "c.bin", Bytes({3})), PS::Result::Ok);

    ASSERT_EQ(PS::Get().DeleteSlot("slot1"), PS::Result::Ok);

    std::vector<std::string> slots;
    ASSERT_EQ(PS::Get().ListSlots(slots), PS::Result::Ok);
    EXPECT_EQ(slots, std::vector<std::string>{"slot2"});
    EXPECT_FALSE(std::filesystem::exists(TestSaveRoot() / "slot1"));
    EXPECT_EQ(PS::Get().DeleteSlot("slot1"), PS::Result::NotFound);
}

TEST_F(PlatformServicesTest, FileInfoGivesTheSizeAndTheWriteTime)
{
    const auto before = std::chrono::system_clock::now();
    ASSERT_EQ(PS::Get().WriteFile("slot1", "save.bin", Bytes({1, 2, 3})), PS::Result::Ok);

    PS::SaveFileInfo info;
    ASSERT_EQ(PS::Get().GetFileInfo("slot1", "save.bin", info), PS::Result::Ok);
    EXPECT_EQ(info.SizeBytes, 3u);
    EXPECT_LT(std::chrono::abs(info.LastWriteTime - before), std::chrono::seconds(1));
    EXPECT_EQ(PS::Get().GetFileInfo("slot1", "missing.bin", info), PS::Result::NotFound);
}

TEST_F(PlatformServicesTest, ConcurrentWritesOfOneFileLeaveOneCompleteFile)
{
    const std::vector<uint8_t> first(4096, 0x11);
    const std::vector<uint8_t> second(4096, 0x22);
    std::thread writer([&] {
        for (int i = 0; i < 50; ++i)
            EXPECT_EQ(PS::Get().WriteFile("slot1", "save.bin", first), PS::Result::Ok);
    });
    for (int i = 0; i < 50; ++i)
        EXPECT_EQ(PS::Get().WriteFile("slot1", "save.bin", second), PS::Result::Ok);
    writer.join();

    std::vector<std::string> files;
    ASSERT_EQ(PS::Get().ListFiles("slot1", files), PS::Result::Ok);
    EXPECT_EQ(files, std::vector<std::string>{"save.bin"});
    std::vector<uint8_t> readBack;
    ASSERT_EQ(PS::Get().ReadFile("slot1", "save.bin", readBack), PS::Result::Ok);
    EXPECT_TRUE(readBack == first || readBack == second);
}

TEST_F(PlatformServicesTest, InitializeRemovesTheTemporaryFileOfAStoppedWriter)
{
    ASSERT_EQ(PS::Get().WriteFile("slot1", "save.bin", Bytes({1})), PS::Result::Ok);
    // No process has this id, so the writer of this file stopped before its rename.
    const std::filesystem::path orphan = TestSaveRoot() / "slot1" / "save.bin.ge-2147483600-77-0.tmp";
    std::ofstream(orphan, std::ios::binary) << "partial";

    PS::Get().Shutdown();
    PS::Config config;
    config.AppName = "PlatformServicesTests";
    config.SaveRootOverride = TestSaveRoot();
    ASSERT_EQ(PS::Get().Initialize(config), PS::Result::Ok);

    std::vector<std::string> files;
    ASSERT_EQ(PS::Get().ListFiles("slot1", files), PS::Result::Ok);
    EXPECT_EQ(files, std::vector<std::string>{"save.bin"});
    EXPECT_FALSE(std::filesystem::exists(orphan));
}

TEST_F(PlatformServicesTest, ListFilesSkipsTheTemporaryFileOfARunningWriter)
{
    ASSERT_EQ(PS::Get().WriteFile("slot1", "save.bin", Bytes({1})), PS::Result::Ok);
    // The save root's name is this process's id, so this writer is still running.
    const std::string processId = TestSaveRoot().filename().string();
    std::ofstream(TestSaveRoot() / "slot1" / ("save.bin.ge-" + processId + "-77-0.tmp"), std::ios::binary) << "partial";

    std::vector<std::string> files;
    ASSERT_EQ(PS::Get().ListFiles("slot1", files), PS::Result::Ok);
    EXPECT_EQ(files, std::vector<std::string>{"save.bin"});
}

TEST_F(PlatformServicesTest, TemporaryFileNamesAreRejected)
{
    EXPECT_EQ(PS::Get().WriteFile("slot1", "level.ge-2147483600-77-0.tmp", Bytes({1})), PS::Result::InvalidArgument);
    // A date has the numbers but not the mark of the engine, so this is a name like any other.
    EXPECT_EQ(PS::Get().WriteFile("slot1", "level.2026-12-26.tmp", Bytes({1})), PS::Result::Ok);
}

TEST_F(PlatformServicesTest, SavesPersistAcrossReinitialize)
{
    const std::vector<uint8_t> payload = Bytes({0xDE, 0xAD, 0xBE, 0xEF});
    ASSERT_EQ(PS::Get().WriteFile("slot1", "persist.bin", payload), PS::Result::Ok);
    ASSERT_EQ(PS::Get().Commit("slot1"), PS::Result::Ok);

    PS::Get().Shutdown();
    PS::Config config;
    config.AppName = "PlatformServicesTests";
    config.SaveRootOverride = TestSaveRoot();
    ASSERT_EQ(PS::Get().Initialize(config), PS::Result::Ok);

    std::vector<uint8_t> readBack;
    ASSERT_EQ(PS::Get().ReadFile("slot1", "persist.bin", readBack), PS::Result::Ok);
    EXPECT_EQ(readBack, payload);
}

TEST_F(PlatformServicesTest, InvalidNamesAreRejected)
{
    const std::vector<uint8_t> payload = Bytes({1});
    const char* invalidNames[] = {"", "a/b", "a\\b", "..", ".hidden", "name with spaces", "a:b"};
    for (const char* name : invalidNames)
    {
        EXPECT_EQ(PS::Get().WriteFile("slot1", name, payload), PS::Result::InvalidArgument)
            << "file name: '" << name << "'";
        EXPECT_EQ(PS::Get().WriteFile(name, "file.bin", payload), PS::Result::InvalidArgument)
            << "slot name: '" << name << "'";
    }
}

TEST_F(PlatformServicesTest, FileAtSizeLimitWritesAndOversizeIsRejected)
{
    const std::vector<uint8_t> atLimit(PS::Limits::kMaxSaveFileBytes, 0xAB);
    ASSERT_EQ(PS::Get().WriteFile("slot1", "max.bin", atLimit), PS::Result::Ok);
    std::vector<uint8_t> readBack;
    ASSERT_EQ(PS::Get().ReadFile("slot1", "max.bin", readBack), PS::Result::Ok);
    EXPECT_EQ(readBack.size(), PS::Limits::kMaxSaveFileBytes);

    const std::vector<uint8_t> overLimit(PS::Limits::kMaxSaveFileBytes + 1, 0xAB);
    EXPECT_EQ(PS::Get().WriteFile("slot1", "over.bin", overLimit), PS::Result::FileTooLarge);
    // Nothing should have been created for the rejected write.
    EXPECT_EQ(PS::Get().ReadFile("slot1", "over.bin", readBack), PS::Result::NotFound);
}

TEST_F(PlatformServicesTest, NamesAtLimitAreAcceptedAndOverLimitRejected)
{
    const std::string maxSlot(PS::Limits::kMaxSlotNameLength, 'a');
    const std::string maxFile(PS::Limits::kMaxFileNameLength, 'b');
    const std::vector<uint8_t> payload = Bytes({1});
    EXPECT_EQ(PS::Get().WriteFile(maxSlot, maxFile, payload), PS::Result::Ok);

    const std::string longSlot(PS::Limits::kMaxSlotNameLength + 1, 'a');
    const std::string longFile(PS::Limits::kMaxFileNameLength + 1, 'b');
    EXPECT_EQ(PS::Get().WriteFile(longSlot, "ok.bin", payload), PS::Result::InvalidArgument);
    EXPECT_EQ(PS::Get().WriteFile("slot1", longFile, payload), PS::Result::InvalidArgument);
}

TEST_F(PlatformServicesTest, UnlockAchievementSetsState)
{
    PS::AchievementState state;
    ASSERT_EQ(PS::Get().GetAchievementState("ach-first", state), PS::Result::Ok);
    EXPECT_FALSE(state.Unlocked);

    ASSERT_EQ(PS::Get().UnlockAchievement("ach-first"), PS::Result::Ok);
    ASSERT_EQ(PS::Get().GetAchievementState("ach-first", state), PS::Result::Ok);
    EXPECT_TRUE(state.Unlocked);
}

TEST_F(PlatformServicesTest, AchievementProgressAutoUnlocksAtTarget)
{
    ASSERT_EQ(PS::Get().SetAchievementProgress("ach-collect", 3, 10), PS::Result::Ok);
    PS::AchievementState state;
    ASSERT_EQ(PS::Get().GetAchievementState("ach-collect", state), PS::Result::Ok);
    EXPECT_FALSE(state.Unlocked);
    EXPECT_EQ(state.Current, 3u);
    EXPECT_EQ(state.Target, 10u);

    ASSERT_EQ(PS::Get().SetAchievementProgress("ach-collect", 10, 10), PS::Result::Ok);
    ASSERT_EQ(PS::Get().GetAchievementState("ach-collect", state), PS::Result::Ok);
    EXPECT_TRUE(state.Unlocked);
}

TEST_F(PlatformServicesTest, AchievementsPersistAcrossReinitialize)
{
    ASSERT_EQ(PS::Get().SetAchievementProgress("ach-collect", 7, 10), PS::Result::Ok);
    ASSERT_EQ(PS::Get().UnlockAchievement("ach-first"), PS::Result::Ok);

    PS::Get().Shutdown();
    PS::Config config;
    config.AppName = "PlatformServicesTests";
    config.SaveRootOverride = TestSaveRoot();
    ASSERT_EQ(PS::Get().Initialize(config), PS::Result::Ok);

    PS::AchievementState state;
    ASSERT_EQ(PS::Get().GetAchievementState("ach-collect", state), PS::Result::Ok);
    EXPECT_FALSE(state.Unlocked);
    EXPECT_EQ(state.Current, 7u);
    EXPECT_EQ(state.Target, 10u);
    ASSERT_EQ(PS::Get().GetAchievementState("ach-first", state), PS::Result::Ok);
    EXPECT_TRUE(state.Unlocked);
}

#if !defined(__EMSCRIPTEN__)
// Removing every write permission makes a file read-only on Windows too.
constexpr auto kAllWrite =
    std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;

std::filesystem::path AchievementsStorePath()
{
    return TestSaveRoot() / "achievements.state";
}

std::string ReadAll(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

void ReinitializeServices()
{
    PS::Get().Shutdown();
    PS::Config config;
    config.AppName = "PlatformServicesTests";
    config.SaveRootOverride = TestSaveRoot();
    ASSERT_EQ(PS::Get().Initialize(config), PS::Result::Ok);
}

// Counts the warnings that contain `text`, from the construction until Count.
class WarningCounter
{
  public:
    explicit WarningCounter(std::string text) : m_Text(std::move(text))
    {
        Logger::Log::Initialize({Logger::LogLevel::Debug, false});
        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        Logger::Log::AddSink(std::move(sink));
        m_CallbackId = m_Sink->RegisterCallback([this](const Logger::LogMessage& message) { Record(message); });
    }

    ~WarningCounter() { m_Sink->UnregisterCallback(m_CallbackId); }

    WarningCounter(const WarningCounter&) = delete;
    WarningCounter& operator=(const WarningCounter&) = delete;

    int Count()
    {
        Logger::Log::Flush();
        return m_Count.load();
    }

  private:
    void Record(const Logger::LogMessage& message)
    {
        if (message.Level == Logger::LogLevel::Warning && message.Message.find(m_Text) != std::string::npos)
            ++m_Count;
    }

    std::string m_Text;
    Logger::CallbackSink* m_Sink = nullptr;
    std::uint64_t m_CallbackId = 0;
    std::atomic<int> m_Count{0};
};

// Keeps a file open so that no other open can read it, until destruction. On POSIX, takes the
// read permissions away instead.
class UnreadableFileScope
{
  public:
    explicit UnreadableFileScope(std::filesystem::path path) : m_Path(std::move(path))
    {
#ifdef _WIN32
        m_Holder = _wfsopen(m_Path.c_str(), L"rb", _SH_DENYRW);
#else
        std::filesystem::permissions(m_Path, kAllRead, std::filesystem::perm_options::remove);
#endif
    }

    ~UnreadableFileScope() { Release(); }

    UnreadableFileScope(const UnreadableFileScope&) = delete;
    UnreadableFileScope& operator=(const UnreadableFileScope&) = delete;

    void Release()
    {
#ifdef _WIN32
        if (m_Holder != nullptr)
            std::fclose(m_Holder);
        m_Holder = nullptr;
#else
        std::filesystem::permissions(m_Path, std::filesystem::perms::owner_read, std::filesystem::perm_options::add);
#endif
    }

  private:
#ifndef _WIN32
    static constexpr auto kAllRead =
        std::filesystem::perms::owner_read | std::filesystem::perms::group_read | std::filesystem::perms::others_read;
#endif

    std::filesystem::path m_Path;
#ifdef _WIN32
    FILE* m_Holder = nullptr;
#endif
};

TEST_F(PlatformServicesTest, AFailedAchievementsSaveIsReportedAndKeepsTheStoredFile)
{
    ASSERT_EQ(PS::Get().UnlockAchievement("ach-first"), PS::Result::Ok);
    const std::string stored = ReadAll(AchievementsStorePath());
    std::filesystem::permissions(AchievementsStorePath(), kAllWrite, std::filesystem::perm_options::remove);

    EXPECT_EQ(PS::Get().UnlockAchievement("ach-second"), PS::Result::IOError);
    EXPECT_EQ(PS::Get().SetAchievementProgress("ach-collect", 4, 10), PS::Result::IOError);
    EXPECT_EQ(ReadAll(AchievementsStorePath()), stored);

    ReinitializeServices();
    PS::AchievementState state;
    EXPECT_EQ(PS::Get().GetAchievementState("ach-first", state), PS::Result::Ok);
    EXPECT_TRUE(state.Unlocked);
    EXPECT_EQ(PS::Get().GetAchievementState("ach-second", state), PS::Result::Ok);
    EXPECT_FALSE(state.Unlocked) << "a failed save must not be stored";
    std::filesystem::permissions(AchievementsStorePath(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
}

TEST_F(PlatformServicesTest, AFailedAchievementsWriteIsReportedWithTheStoreFile)
{
    // A file in the place of the save folder makes the temporary write fail.
    std::filesystem::remove_all(TestSaveRoot());
    { std::ofstream(TestSaveRoot(), std::ios::binary) << "not a folder"; }
    WarningCounter storeWarnings("could not save the achievements to '" +
                                 GameEngine::PathToUtf8(AchievementsStorePath()) + "'");

    EXPECT_EQ(PS::Get().UnlockAchievement("ach-first"), PS::Result::IOError);
    EXPECT_EQ(storeWarnings.Count(), 1);
}

TEST_F(PlatformServicesTest, RepeatedFailedAchievementsSavesLogOneProviderWarning)
{
    ASSERT_EQ(PS::Get().UnlockAchievement("ach-first"), PS::Result::Ok);
    std::filesystem::permissions(AchievementsStorePath(), kAllWrite, std::filesystem::perm_options::remove);
    WarningCounter providerWarnings("Local provider");

    EXPECT_EQ(PS::Get().UnlockAchievement("ach-second"), PS::Result::IOError);
    EXPECT_EQ(PS::Get().SetAchievementProgress("ach-collect", 4, 10), PS::Result::IOError);
    EXPECT_EQ(providerWarnings.Count(), 1);

    std::filesystem::permissions(AchievementsStorePath(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
}

TEST_F(PlatformServicesTest, AGoodAchievementsSaveEndsAFailureSoTheNextFailureWarnsAgain)
{
    ASSERT_EQ(PS::Get().UnlockAchievement("ach-first"), PS::Result::Ok);
    WarningCounter providerWarnings("Local provider");
    std::filesystem::permissions(AchievementsStorePath(), kAllWrite, std::filesystem::perm_options::remove);
    EXPECT_EQ(PS::Get().UnlockAchievement("ach-second"), PS::Result::IOError);
    std::filesystem::permissions(AchievementsStorePath(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    EXPECT_EQ(PS::Get().UnlockAchievement("ach-second"), PS::Result::Ok);

    std::filesystem::permissions(AchievementsStorePath(), kAllWrite, std::filesystem::perm_options::remove);
    EXPECT_EQ(PS::Get().SetAchievementProgress("ach-collect", 4, 10), PS::Result::IOError);
    std::filesystem::permissions(AchievementsStorePath(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    EXPECT_EQ(providerWarnings.Count(), 2);
}

TEST_F(PlatformServicesTest, AFailedAchievementsSaveIsStoredAtShutdown)
{
    ASSERT_EQ(PS::Get().UnlockAchievement("ach-first"), PS::Result::Ok);
    std::filesystem::permissions(AchievementsStorePath(), kAllWrite, std::filesystem::perm_options::remove);
    EXPECT_EQ(PS::Get().UnlockAchievement("ach-second"), PS::Result::IOError);
    std::filesystem::permissions(AchievementsStorePath(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);

    ReinitializeServices();
    PS::AchievementState state;
    ASSERT_EQ(PS::Get().GetAchievementState("ach-second", state), PS::Result::Ok);
    EXPECT_TRUE(state.Unlocked);
}

TEST_F(PlatformServicesTest, AnAchievementsStoreThatCannotBeReadAtStartIsNotReplaced)
{
    ASSERT_EQ(PS::Get().UnlockAchievement("ach-first"), PS::Result::Ok);
    PS::Get().Shutdown();
    UnreadableFileScope unreadable(AchievementsStorePath());
    PS::Config config;
    config.AppName = "PlatformServicesTests";
    config.SaveRootOverride = TestSaveRoot();
    ASSERT_EQ(PS::Get().Initialize(config), PS::Result::Ok);

    PS::AchievementState state;
    EXPECT_EQ(PS::Get().GetAchievementState("ach-first", state), PS::Result::IOError);
    EXPECT_EQ(PS::Get().UnlockAchievement("ach-second"), PS::Result::IOError);
    unreadable.Release();
    EXPECT_EQ(PS::Get().UnlockAchievement("ach-second"), PS::Result::Ok);

    ReinitializeServices();
    ASSERT_EQ(PS::Get().GetAchievementState("ach-first", state), PS::Result::Ok);
    EXPECT_TRUE(state.Unlocked) << "a store that could not be read must not be replaced";
    ASSERT_EQ(PS::Get().GetAchievementState("ach-second", state), PS::Result::Ok);
    EXPECT_TRUE(state.Unlocked);
}

TEST_F(PlatformServicesTest, TheNextAchievementsSaveStoresWhatAFailedSaveLeftInMemory)
{
    ASSERT_EQ(PS::Get().UnlockAchievement("ach-first"), PS::Result::Ok);
    std::filesystem::permissions(AchievementsStorePath(), kAllWrite, std::filesystem::perm_options::remove);
    EXPECT_EQ(PS::Get().UnlockAchievement("ach-second"), PS::Result::IOError);
    std::filesystem::permissions(AchievementsStorePath(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);

    ASSERT_EQ(PS::Get().SetAchievementProgress("ach-collect", 4, 10), PS::Result::Ok);
    ReinitializeServices();
    PS::AchievementState state;
    ASSERT_EQ(PS::Get().GetAchievementState("ach-second", state), PS::Result::Ok);
    EXPECT_TRUE(state.Unlocked);
    ASSERT_EQ(PS::Get().GetAchievementState("ach-collect", state), PS::Result::Ok);
    EXPECT_EQ(state.Current, 4u);
}

TEST_F(PlatformServicesTest, AnAchievementsStoreLineWithANonNumberFieldIsSkipped)
{
    { std::ofstream(AchievementsStorePath(), std::ios::binary) << "1|x|10|ach-bad\n1|3|3|ach-good\n"; }
    ReinitializeServices();
    PS::AchievementState state;
    ASSERT_EQ(PS::Get().GetAchievementState("ach-bad", state), PS::Result::Ok);
    EXPECT_FALSE(state.Unlocked);
    ASSERT_EQ(PS::Get().GetAchievementState("ach-good", state), PS::Result::Ok);
    EXPECT_TRUE(state.Unlocked);
}
#endif

TEST_F(PlatformServicesTest, CommitRejectsInvalidSlotName)
{
    EXPECT_EQ(PS::Get().Commit("a/b"), PS::Result::InvalidArgument);
    EXPECT_EQ(PS::Get().Commit(""), PS::Result::InvalidArgument);
}

TEST_F(PlatformServicesTest, EntitlementsComeFromConfig)
{
    bool has = false;
    ASSERT_EQ(PS::Get().HasEntitlement("base-game", has), PS::Result::Ok);
    EXPECT_TRUE(has);
    ASSERT_EQ(PS::Get().HasEntitlement("dlc-99", has), PS::Result::Ok);
    EXPECT_FALSE(has);

    std::vector<std::string> entitlements;
    ASSERT_EQ(PS::Get().ListEntitlements(entitlements), PS::Result::Ok);
    EXPECT_EQ(entitlements, (std::vector<std::string>{"base-game", "dlc-1"}));
}

TEST_F(PlatformServicesTest, PlatformUIIsUnsupported)
{
    EXPECT_EQ(PS::Get().ShowAchievements(), PS::Result::Unsupported);
    EXPECT_EQ(PS::Get().ShowAccountPicker(), PS::Result::Unsupported);
    EXPECT_EQ(PS::Get().ShowStorePage("product-1"), PS::Result::Unsupported);
}

// ABI-level contract checks against the linked provider table.
TEST(PlatformProviderAbi, TableReportsCompatibleVersionAndSize)
{
    const GE_PlatformProviderV1* table = GE_GetPlatformProviderV1();
    ASSERT_NE(table, nullptr);
    EXPECT_EQ(table->abiMajor, 1u);
    EXPECT_GE(table->sizeBytes, sizeof(GE_PlatformProviderV1));
}

TEST(PlatformProviderAbi, RequiredFunctionsAreNonNull)
{
    const GE_PlatformProviderV1* table = GE_GetPlatformProviderV1();
    ASSERT_NE(table, nullptr);
    EXPECT_NE(table->Initialize, nullptr);
    EXPECT_NE(table->Shutdown, nullptr);
    EXPECT_NE(table->Tick, nullptr);
    EXPECT_NE(table->GetProviderInfo, nullptr);
    EXPECT_NE(table->GetCapabilities, nullptr);
}

TEST(PlatformProviderAbi, OptionalUiFunctionsMayBeNullAndMapToUnsupported)
{
    const GE_PlatformProviderV1* table = GE_GetPlatformProviderV1();
    ASSERT_NE(table, nullptr);
    // Local ships no native UI; the facade must map these to Unsupported
    // (verified end-to-end by PlatformServicesTest.PlatformUIIsUnsupported).
    EXPECT_EQ(table->ShowAchievements, nullptr);
    EXPECT_EQ(table->ShowAccountPicker, nullptr);
    EXPECT_EQ(table->ShowStorePage, nullptr);
}

} // namespace
