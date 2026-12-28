// The pieces of the DbgHelp session that a fault handler calls: the walk from a context and the crash dump writer.

#include "Logger/Backtrace.h"
#include "Logger/CrashDump.h"

#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <intrin.h> // _ReturnAddress

using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ScopedTempDir;
using Logger::CrashDumpOutcome;
using Logger::CrashDumpResult;
using Logger::WriteCrashDump;

namespace
{
constexpr std::size_t kFrameCapacity = 32;

// The module that holds `address`, or nullptr.
HMODULE ModuleOf(std::uint64_t address)
{
    HMODULE module = nullptr;
    ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(address), &module);
    return module;
}

// Not inlined, so that its caller is a frame of its own.
__declspec(noinline) int WalkFromHere(std::array<std::uint64_t, kFrameCapacity>& frames)
{
    CONTEXT context{};
    ::RtlCaptureContext(&context);
    return Logger::CaptureBacktraceFromContext(context, frames);
}

// Its return address lies in the caller, on the line of the call.
__declspec(noinline) std::uint64_t ReturnAddressOfThisCall()
{
    return reinterpret_cast<std::uint64_t>(_ReturnAddress());
}
} // namespace

TEST(ResolveBacktrace, NamesTheFunctionAndTheLineOfEachCall)
{
    const int line = __LINE__ + 1;
    const std::uint64_t caller = ReturnAddressOfThisCall();
    const std::uint64_t failed = reinterpret_cast<std::uint64_t>(&::GetCurrentProcessId);

    const std::vector<Logger::BacktraceFrame> frames = Logger::ResolveBacktrace(std::array{failed, caller});

    ASSERT_GE(frames.size(), 2u);
    EXPECT_FALSE(frames.front().Module.empty());
    const auto isTheCall = [=](const Logger::BacktraceFrame& frame) {
        return frame.Line == line && frame.File.ends_with("/CrashReportTests.cpp") &&
               frame.Symbol.find("NamesTheFunctionAndTheLineOfEachCall") != std::string::npos;
    };
    EXPECT_TRUE(std::ranges::any_of(frames, isTheCall)) << frames.back().Symbol << " " << frames.back().File << ":"
                                                        << frames.back().Line;
}

TEST(CaptureBacktraceFromContext, WalksFromTheContextIntoTheCallersOfThisModule)
{
    std::array<std::uint64_t, kFrameCapacity> frames{};

    const int count = WalkFromHere(frames);

    ASSERT_GE(count, 3);
    const HMODULE self = ::GetModuleHandleW(nullptr);
    EXPECT_EQ(ModuleOf(frames[0]), self);
    EXPECT_EQ(ModuleOf(frames[1]), self);
    for (int index = 0; index < count; ++index)
        EXPECT_NE(frames[static_cast<std::size_t>(index)], 0u) << "frame " << index;
}

TEST(CaptureBacktraceFromContext, StopsAtTheCapacityOfTheFrames)
{
    std::array<std::uint64_t, kFrameCapacity> frames{};
    CONTEXT context{};
    ::RtlCaptureContext(&context);

    const int count = Logger::CaptureBacktraceFromContext(context, std::span<std::uint64_t>(frames).first(1));

    EXPECT_EQ(count, 1);
    EXPECT_EQ(frames[1], 0u);
}

TEST(CrashDump, WritesADumpOfThisProcess)
{
    const ScopedTempDir folder(MakeUniqueTempDirectory("CrashDumpWrite"));
    const std::filesystem::path file = folder.Path() / "this-process.dmp";

    const CrashDumpResult result = WriteCrashDump(file, nullptr, Logger::CrashDumpMemory::Referenced);

    EXPECT_EQ(result.Outcome, CrashDumpOutcome::Written);
    EXPECT_EQ(result.SystemError, 0u);
    ASSERT_TRUE(std::filesystem::exists(file));
    EXPECT_GT(std::filesystem::file_size(file), 0u);
}

TEST(CrashDump, WritesTheDumpWhileAnotherThreadHoldsTheDbgHelpLock)
{
    const ScopedTempDir folder(MakeUniqueTempDirectory("CrashDumpLocked"));
    const std::filesystem::path file = folder.Path() / "this-process.dmp";
    std::mutex& dbgHelp = Logger::DbgHelpMutex();
    std::mutex held;
    held.lock();
    std::thread holder([&dbgHelp, &held] {
        const std::lock_guard<std::mutex> lock(dbgHelp);
        const std::lock_guard<std::mutex> wait(held);
    });
    while (dbgHelp.try_lock())
        dbgHelp.unlock();

    const CrashDumpResult result = WriteCrashDump(file, nullptr, Logger::CrashDumpMemory::Referenced);

    held.unlock();
    holder.join();
    EXPECT_EQ(result.Outcome, CrashDumpOutcome::Written);
    EXPECT_GT(std::filesystem::file_size(file), 0u);
}

TEST(CrashDump, NamesTheErrorWhenTheFileCannotBeCreated)
{
    const ScopedTempDir folder(MakeUniqueTempDirectory("CrashDumpMissing"));

    const CrashDumpResult result =
        WriteCrashDump(folder.Path() / "missing" / "this-process.dmp", nullptr, Logger::CrashDumpMemory::Referenced);

    EXPECT_EQ(result.Outcome, CrashDumpOutcome::FileNotCreated);
    EXPECT_EQ(result.SystemError, static_cast<uint32_t>(ERROR_PATH_NOT_FOUND));
}
