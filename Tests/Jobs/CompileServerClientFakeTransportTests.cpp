#include <gtest/gtest.h>
#include "Jobs/CompileServerClient.h"
#include "Jobs/CompileServerTestDoubles.h" // Tests/Jobs
#include "Jobs/CompileServerVersion.h"
#include "Jobs/HotReloadTestHooks.h"
#include "Jobs/IHotReloadTransport.h"
#include "Jobs/PipeTransport.h"
#include "EngineLogCapture.h" // Engine/Tests
#include "Logger/Logger.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#if defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#elif defined(PLATFORM_WINDOWS)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace GameEngine;

namespace {
// Speaks the CompileServerClient wire protocol: the client sends a __version__
// handshake (and __shutdown__ when recycling a stale server) before the compile
// request, so the fake must answer those control messages or the client treats
// the canned response as a version mismatch and recycles the "server" until it
// gives up (same pattern as HotReloadPipelineMultiInstanceIsolationTests).
class FakeTransport : public IHotReloadTransport {
public:
    explicit FakeTransport(std::string response, bool connectOk = true)
        : m_Response(std::move(response)), m_ConnectOk(connectOk) {}
    bool Connect() override { return m_ConnectOk; }
    bool SendRequest(const std::string& requestJson, std::string& outResponse) override {
        if (!m_ConnectOk) return false;
        if (requestJson == "__version__") {
            outResponse = std::string("{\"Version\":\"") + kExpectedCompileServerVersion + "\"}";
            return true;
        }
        if (requestJson == "__shutdown__") {
            outResponse = "{}";
            return true;
        }
        outResponse = m_Response;
        return true;
    }
    void Close() override {}
private:
    std::string m_Response;
    bool m_ConnectOk;
};

// The version a resident server from before the AllowUnsafe/ImplicitUsings/
// Nullable request fields reports; such a server would drop those fields.
constexpr const char* kPreviousCompileServerVersion = "2026.07.17.2";

struct StaleServerLog {
    bool ShutdownSent = false;
    bool CompiledBeforeShutdown = false;
    bool CompiledAfterShutdown = false;
};

// A resident server of the previous version until the client asks it to shut
// down; the restarted one reports the expected version.
class StaleServerTransport : public IHotReloadTransport {
public:
    explicit StaleServerTransport(StaleServerLog& log) : m_Log(log) {}
    bool Connect() override { return true; }
    bool SendRequest(const std::string& requestJson, std::string& outResponse) override {
        if (requestJson == "__version__") {
            const char* version = m_Log.ShutdownSent ? kExpectedCompileServerVersion : kPreviousCompileServerVersion;
            outResponse = std::string("{\"Version\":\"") + version + "\"}";
            return true;
        }
        if (requestJson == "__shutdown__") {
            m_Log.ShutdownSent = true;
            outResponse = "ok";
            return true;
        }
        (m_Log.ShutdownSent ? m_Log.CompiledAfterShutdown : m_Log.CompiledBeforeShutdown) = true;
        outResponse = R"({"Success": true})";
        return true;
    }
    void Close() override {}
private:
    StaleServerLog& m_Log;
};
}

TEST(CompileServerClientFakeTransport, RecyclesServerOfPreviousVersion) {
    StaleServerLog log;
    CompileServerClient client(std::make_unique<StaleServerTransport>(log), "FAKE_PIPE");
    CompileServerResponse resp;
    ASSERT_TRUE(client.Compile("{}", resp));
    EXPECT_TRUE(log.ShutdownSent);
    EXPECT_FALSE(log.CompiledBeforeShutdown);
    EXPECT_TRUE(log.CompiledAfterShutdown);
}

TEST(CompileServerClientFakeTransport, ParsesSuccessWithBytes) {
    // Response with success and small assembly byte payload
    std::string response = R"({
        "Success": true,
        "Warnings": [],
        "Errors": [],
        "AssemblyBytes": "AQIDBA==",
        "PdbBytes": ""
    })";

    auto transport = std::make_unique<FakeTransport>(response, /*connectOk*/true);
    CompileServerClient client(std::move(transport), "FAKE_PIPE");

    CompileServerResponse resp;
    bool ok = client.Compile("{}", resp);
    ASSERT_TRUE(ok);
    EXPECT_TRUE(resp.Success);
    EXPECT_EQ(resp.AssemblyBytes.size(), 4u);
}

TEST(CompileServerClientFakeTransport, MalformedJsonReturnsFalse) {
    std::string response = "not a json";
    auto transport = std::make_unique<FakeTransport>(response, /*connectOk*/true);
    CompileServerClient client(std::move(transport), "FAKE_PIPE");

    CompileServerResponse resp;
    bool ok = client.Compile("{}", resp);
    EXPECT_FALSE(ok);
}

TEST(CompileServerClientFakeTransport, AssemblyBytesThatAreNotBase64FailTheCompile) {
    std::string response = R"({"Success": true, "AssemblyBytes": "AQ*D"})";
    auto transport = std::make_unique<FakeTransport>(response, /*connectOk*/true);
    CompileServerClient client(std::move(transport), "FAKE_PIPE");

    CompileServerResponse resp;
    EXPECT_FALSE(client.Compile("{}", resp)) << "a payload that does not decode is a failed compile, not an empty assembly";
}

TEST(CompileServerClientFakeTransport, ConnectFailsReturnsFalse) {
    std::string response = R"({"Success":true})";
    auto transport = std::make_unique<FakeTransport>(response, /*connectOk*/false);
    CompileServerClient client(std::move(transport), "FAKE_PIPE");
    CompileServerResponse resp;
    bool ok = client.Compile("{}", resp);
    EXPECT_FALSE(ok);
}

TEST(CompileServerClientFakeTransport, ParsesSuccessWithOutputPath) {
    std::string response = R"({
        "Success": true,
        "OutputPath": "C:/temp/fake.dll"
    })";
    auto transport = std::make_unique<FakeTransport>(response, /*connectOk*/true);
    CompileServerClient client(std::move(transport), "FAKE_PIPE");
    CompileServerResponse resp;
    bool ok = client.Compile("{}", resp);
    ASSERT_TRUE(ok);
    EXPECT_TRUE(resp.Success);
    EXPECT_EQ(resp.OutputPathUtf8, std::string("C:/temp/fake.dll"));
}


TEST(CompileServerClientFakeTransport, SuccessWithoutBytesOrPath) {
    std::string response = R"({"Success": true})";
    auto transport = std::make_unique<FakeTransport>(response, /*connectOk*/true);
    CompileServerClient client(std::move(transport), "FAKE_PIPE");
    CompileServerResponse resp;
    bool ok = client.Compile("{}", resp);
    ASSERT_TRUE(ok);
    EXPECT_TRUE(resp.Success);
    EXPECT_TRUE(resp.AssemblyBytes.empty());
    EXPECT_TRUE(resp.OutputPathUtf8.empty());
}

namespace {
const char* kFailingResponse =
    R"({"Success":false,"Errors":[{"Code":"CS1002","FileUtf8":"C:/p/A.cs","Line":3,"Column":5,"MessageUtf8":"; expected"}]})";

void CompileFailing(const std::string& requestJson) {
    CompileServerClient client(std::make_unique<FakeTransport>(kFailingResponse), "FAKE_PIPE");
    CompileServerResponse resp;
    EXPECT_FALSE(client.Compile(requestJson, resp));
}
}

// Every request's notifications carry the assembly it compiles, and a retried
// request starts again before its batch, so a consumer replaces that
// assembly's rows rather than doubling them.
TEST(CompileServerClientFakeTransport, NotificationsCarryTheRequestsAssemblyName) {
    Tests::CompileNotificationLog log;
    CompileFailing(R"({"AssemblyName":"WatchedPack"})");
    CompileFailing(R"({"AssemblyName":"GameEngine.Editor"})");
    CompileFailing(R"({"AssemblyName":"WatchedPack"})");
    EXPECT_EQ(log.Entries(), (std::vector<std::string>{
                                 "started WatchedPack", "batch WatchedPack 1",
                                 "started GameEngine.Editor", "batch GameEngine.Editor 1",
                                 "started WatchedPack", "batch WatchedPack 1"}));
}

// The hot-reload pipeline's project-scripts request names no assembly.
TEST(CompileServerClientFakeTransport, AnUnnamedRequestIsTheScriptsAssembly) {
    Tests::CompileNotificationLog log;
    CompileFailing(R"({"ProjectRoot":"C:/p"})");
    EXPECT_EQ(log.Entries(), (std::vector<std::string>{"started GameEngine.Scripts", "batch GameEngine.Scripts 1"}));
}

namespace {
// The host of one pipe as the client's probe, launch and transport see it. After __shutdown__ the
// host still accepts connections, and answers nothing, until the probe has seen it LingerProbes times.
struct HostWorld {
    bool Listening = false;
    std::string Version;
    std::string LaunchVersion = kExpectedCompileServerVersion;
    int LingerProbes = 0;
    int ProbesBeforeGone = -1; // -1: the host is not leaving
    int Launches = 0;
    int Probes = 0;
};

bool ProbeWorld(HostWorld& world) {
    ++world.Probes;
    if (world.ProbesBeforeGone == 0) {
        world.Listening = false;
        world.ProbesBeforeGone = -1;
    } else if (world.ProbesBeforeGone > 0) {
        --world.ProbesBeforeGone;
    }
    return world.Listening;
}

bool LaunchIntoWorld(HostWorld& world) {
    ++world.Launches;
    world.Listening = true;
    world.Version = world.LaunchVersion;
    world.ProbesBeforeGone = -1;
    return true;
}

class WorldTransport : public IHotReloadTransport {
public:
    explicit WorldTransport(HostWorld& world) : m_World(world) {}
    bool Connect() override { return m_World.Listening; }
    bool SendRequest(const std::string& requestJson, std::string& outResponse) override {
        if (!m_World.Listening || m_World.ProbesBeforeGone >= 0)
            return false;
        if (requestJson == "__version__") {
            outResponse = "{\"Version\":\"" + m_World.Version + "\"}";
            return true;
        }
        if (requestJson == "__shutdown__") {
            m_World.ProbesBeforeGone = m_World.LingerProbes;
            outResponse = "ok";
            return true;
        }
        outResponse = R"({"Success": true})";
        return true;
    }
    void Close() override {}
private:
    HostWorld& m_World;
};

class ScopedHostWorld {
public:
    explicit ScopedHostWorld(HostWorld& world) {
        SetCompileServerHostFakeForTests({[&world](const std::string&) { return ProbeWorld(world); },
                                          [&world](const std::string&) { return LaunchIntoWorld(world); }});
    }
    ~ScopedHostWorld() { SetCompileServerHostFakeForTests({}); }
};

// A readiness wait for a host nobody starts probes 300 times (30 s); a direct start probes a few times.
constexpr int kProbesOfADirectStart = 20;

size_t CountStaleHostWarnings(const std::vector<std::string>& log) {
    return TestLog::CountLinesContaining(log, "Scripts compile without the server");
}

class ScopedCompileReplyLimit {
public:
    explicit ScopedCompileReplyLimit(std::chrono::milliseconds limit) { SetCompileReplyLimitForTests(limit); }
    ~ScopedCompileReplyLimit() { SetCompileReplyLimitForTests(std::chrono::milliseconds(0)); }
};
}

// An old host that still accepts connections for a moment after __shutdown__: the client waits until it
// has gone, then starts the current host at once and compiles on it.
TEST(CompileServerClientFakeTransport, AHostSentAwayIsReplacedByOneLaunch) {
    HostWorld world;
    world.Listening = true;
    world.Version = kPreviousCompileServerVersion;
    world.LingerProbes = 3;
    ScopedHostWorld fake(world);
    CompileServerClient client(std::make_unique<WorldTransport>(world), "FAKE_PIPE_SENT_AWAY_ONCE");
    CompileServerResponse resp;
    EXPECT_TRUE(client.Compile("{}", resp));
    EXPECT_EQ(world.Launches, 1);
    EXPECT_LT(world.Probes, kProbesOfADirectStart) << "the client waited for a host it had sent away";
}

// A staged host as old as the one it replaces: each compile starts it once, says so once and falls back.
// The second compile comes within the launch gate's window of the first one's launch.
TEST(CompileServerClientFakeTransport, AStagedHostThatIsOldTooFallsBackAtOnce) {
    HostWorld world;
    world.Listening = true;
    world.Version = kPreviousCompileServerVersion;
    world.LaunchVersion = kPreviousCompileServerVersion;
    ScopedHostWorld fake(world);
    for (int compile = 1; compile <= 2; ++compile) {
        std::vector<std::string> log;
        {
            TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
            CompileServerClient client(std::make_unique<WorldTransport>(world), "FAKE_PIPE_SENT_AWAY_TWICE");
            CompileServerResponse resp;
            EXPECT_FALSE(client.Compile("{}", resp));
            Logger::Log::Flush();
        }
        EXPECT_EQ(CountStaleHostWarnings(log), 1u) << "compile " << compile;
        EXPECT_EQ(world.Launches, compile);
        EXPECT_LT(world.Probes, compile * kProbesOfADirectStart) << "compile " << compile << " waited for a host it had sent away";
    }
}

#if defined(PLATFORM_LINUX) || defined(PLATFORM_MACOS)
namespace {
struct SocketPair {
    int Fds[2] = {-1, -1};
    SocketPair() { EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, Fds), 0); }
    ~SocketPair() {
        ::close(Fds[0]);
        ::close(Fds[1]);
    }
};

void SendPiecesLater(int fd, std::vector<std::string> pieces, std::chrono::milliseconds gap) {
    for (const std::string& piece : pieces) {
        std::this_thread::sleep_for(gap);
        (void)::send(fd, piece.data(), piece.size(), 0);
    }
}
}

// A peer that keeps its end open and sends nothing: the read ends at its deadline.
TEST(PipeReplyRead, ASilentPeerEndsAtTheDeadline) {
    SocketPair pair;
    std::string reply;
    EXPECT_EQ(ReadPipeReplyLine(pair.Fds[0], reply, /*idleTimeoutMs=*/200, /*busyPeerPid=*/0), PipeReplyEnd::NoLine);
}

// A reply that comes in pieces, each within the deadline of the one before, is read whole.
TEST(PipeReplyRead, AReplyInPiecesIsReadWhole) {
    SocketPair pair;
    // Four pieces 100 ms apart: the whole reply takes 400 ms, well past one 250 ms deadline.
    std::thread writer(SendPiecesLater, pair.Fds[1], std::vector<std::string>{"{\"Success\"", ": tr", "ue", "}\n"},
                       std::chrono::milliseconds(100));
    std::string reply;
    EXPECT_EQ(ReadPipeReplyLine(pair.Fds[0], reply, /*idleTimeoutMs=*/250, /*busyPeerPid=*/0), PipeReplyEnd::Line);
    writer.join();
    EXPECT_EQ(reply, "{\"Success\": true}\n");
}

// A compile sends nothing until it ends: while the peer process runs, the read outlasts the deadline.
TEST(PipeReplyRead, ALongCompileOfALivePeerIsNotCutOff) {
    SocketPair pair;
    std::thread writer(SendPiecesLater, pair.Fds[1], std::vector<std::string>{"{\"Success\": true}\n"},
                       std::chrono::milliseconds(600));
    std::string reply;
    EXPECT_EQ(ReadPipeReplyLine(pair.Fds[0], reply, /*idleTimeoutMs=*/100, /*busyPeerPid=*/static_cast<int>(::getpid())),
              PipeReplyEnd::Line);
    writer.join();
    EXPECT_EQ(reply, "{\"Success\": true}\n");
}

// A peer process that has exited holds the read no longer than the deadline.
TEST(PipeReplyRead, APeerThatHasExitedEndsAtTheDeadline) {
    const pid_t child = ::fork();
    if (child == 0)
        ::_exit(0);
    ASSERT_GT(child, 0);
    ASSERT_EQ(::waitpid(child, nullptr, 0), child);
    SocketPair pair;
    std::string reply;
    EXPECT_EQ(ReadPipeReplyLine(pair.Fds[0], reply, /*idleTimeoutMs=*/200, /*busyPeerPid=*/static_cast<int>(child)),
              PipeReplyEnd::NoLine);
}

// A reply that the peer ends with no line end is no reply.
TEST(PipeReplyRead, AReplyWithNoLineEndIsNoReply) {
    SocketPair pair;
    const std::string cut = "{\"Success\": true}";
    ASSERT_EQ(::send(pair.Fds[1], cut.data(), cut.size(), 0), static_cast<ssize_t>(cut.size()));
    ::close(pair.Fds[1]);
    pair.Fds[1] = -1;
    std::string reply;
    EXPECT_EQ(ReadPipeReplyLine(pair.Fds[0], reply, /*idleTimeoutMs=*/1000, /*busyPeerPid=*/0), PipeReplyEnd::NoLine);
}

namespace {
// A compile server on the pipe's real socket, in this process: it answers __version__ at once and a compile
// request only after ReplyDelay.
class SlowCompileHost {
public:
    SlowCompileHost(const std::string& pipeNameUtf8, std::chrono::milliseconds replyDelay)
        : m_SocketPath(PipeSocketPath(pipeNameUtf8)), m_ReplyDelay(replyDelay) {
        std::error_code ec;
        std::filesystem::create_directories(m_SocketPath.parent_path(), ec);
        std::filesystem::remove(m_SocketPath, ec);
        m_ListenFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const std::string path = m_SocketPath.string();
        std::memcpy(address.sun_path, path.c_str(), std::min(path.size(), sizeof(address.sun_path) - 1));
        EXPECT_EQ(::bind(m_ListenFd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
        EXPECT_EQ(::listen(m_ListenFd, 4), 0);
        m_Thread = std::thread(&SlowCompileHost::Serve, this);
    }
    ~SlowCompileHost() {
        m_Stop = true;
        m_Thread.join();
        ::close(m_ListenFd);
        std::error_code ec;
        std::filesystem::remove(m_SocketPath, ec);
    }
private:
    // Waits up to 50 ms for fd to be readable.
    static bool Readable(int fd) {
        pollfd readable{fd, POLLIN, 0};
        return ::poll(&readable, 1, 50) > 0;
    }
    void Serve() {
        while (!m_Stop) {
            if (!Readable(m_ListenFd))
                continue;
            const int connection = ::accept(m_ListenFd, nullptr, nullptr);
            if (connection < 0)
                continue;
#ifdef SO_NOSIGPIPE
            const int on = 1;
            (void)::setsockopt(connection, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
            ServeConnection(connection);
            ::close(connection);
        }
    }
    void ServeConnection(int connection) {
        std::string line;
        char byte = 0;
        while (!m_Stop) {
            if (!Readable(connection))
                continue;
            if (::recv(connection, &byte, 1, 0) != 1)
                return;
            if (byte != '\n') {
                line.push_back(byte);
                continue;
            }
            std::string reply = R"({"Success": true})";
            if (line == "__version__") {
                reply = std::string("{\"Version\":\"") + kExpectedCompileServerVersion + "\"}";
            } else {
                const auto replyAt = std::chrono::steady_clock::now() + m_ReplyDelay;
                while (!m_Stop && std::chrono::steady_clock::now() < replyAt)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            reply.push_back('\n');
            (void)::send(connection, reply.data(), reply.size(), kSendFlags);
            line.clear();
        }
    }
#ifdef MSG_NOSIGNAL
    static constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    static constexpr int kSendFlags = 0;
#endif
    std::filesystem::path m_SocketPath;
    std::chrono::milliseconds m_ReplyDelay;
    int m_ListenFd = -1;
    std::atomic<bool> m_Stop{false};
    std::thread m_Thread;
};

// A PipeTransport that counts the compile requests it sends.
class CountingPipeTransport : public PipeTransport {
public:
    CountingPipeTransport(const std::string& pipeNameUtf8, int& compileRequests)
        : PipeTransport(pipeNameUtf8), m_CompileRequests(compileRequests) {}
    bool SendRequest(const std::string& requestJson, std::string& outResponse) override {
        if (!requestJson.starts_with("__"))
            ++m_CompileRequests;
        return PipeTransport::SendRequest(requestJson, outResponse);
    }
private:
    int& m_CompileRequests;
};
}

// A host that runs but sends no reply to a compile: the limit ends the request, one Error names the host, the
// request is not sent again, and a host of another process gets no later compile of this process either.
TEST(CompileServerClientFakeTransport, AHostWithNoReplyEndsAtTheLimitAndIsNotAskedAgain) {
    const std::string pipe = "GE_SlowHost_" + std::to_string(::getpid());
    ScopedCompileReplyLimit limit(std::chrono::milliseconds(300));
    SlowCompileHost host(pipe, std::chrono::milliseconds(1500));
    std::vector<std::string> log;
    {
        TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
        for (int compile = 1; compile <= 2; ++compile) {
            int compileRequests = 0;
            CompileServerClient client(std::make_unique<CountingPipeTransport>(pipe, compileRequests), pipe);
            CompileServerResponse resp;
            EXPECT_FALSE(client.Compile("{}", resp)) << "compile " << compile;
            EXPECT_EQ(compileRequests, compile == 1 ? 1 : 0) << "compile " << compile;
        }
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(log, "sent no reply in"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(log, "process " + std::to_string(::getpid())), 1u);
}

// A host serves one connection at a time. A version request behind another client's compile gets its answer after
// that compile, although its own deadline has passed.
TEST(CompileServerClientFakeTransport, AVersionRequestWaitsBehindACompileOfAnotherClient) {
    const std::string pipe = "GE_BusyHost_" + std::to_string(::getpid());
    SlowCompileHost host(pipe, std::chrono::milliseconds(600));
    PipeTransport compiling(pipe);
    PipeTransport asking(pipe);
    ASSERT_TRUE(compiling.Connect());
    ASSERT_TRUE(asking.Connect());
    (void)::setenv("GE_PIPE_RESPONSE_TIMEOUT_MS", "100", 1);
    std::thread compile([&compiling] {
        std::string compiled;
        EXPECT_TRUE(compiling.SendRequest("{}", compiled));
        compiling.Close();
    });
    std::string version;
    EXPECT_TRUE(asking.SendRequest("__version__", version));
    compile.join();
    (void)::unsetenv("GE_PIPE_RESPONSE_TIMEOUT_MS");
    EXPECT_NE(version.find(kExpectedCompileServerVersion), std::string::npos) << version;
}

// A version request that gets no answer until the limit ends the compile with the one Error, and is not sent again.
TEST(CompileServerClientFakeTransport, AVersionRequestPastTheLimitIsNotAskedAgain) {
    const std::string pipe = "GE_StuckHost_" + std::to_string(::getpid());
    ScopedCompileReplyLimit limit(std::chrono::milliseconds(300));
    SlowCompileHost host(pipe, std::chrono::milliseconds(3000));
    PipeTransport compiling(pipe);
    ASSERT_TRUE(compiling.Connect());
    std::string compiled;
    EXPECT_FALSE(compiling.SendRequest("{}", compiled)) << "premise: the host is busy";
    std::vector<std::string> log;
    {
        TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
        CompileServerClient client(std::make_unique<PipeTransport>(pipe), pipe);
        CompileServerResponse resp;
        EXPECT_FALSE(client.Compile("{}", resp));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(log, "sent no reply in"), 1u);
}

// A host of another process that has exited, and that its parent has not reaped, counts as gone once its socket
// file is gone: the client starts the new host at once and says nothing of the old one.
TEST(CompileServerClientFakeTransport, AnExitedHostThatIsNotReapedCountsAsGone) {
    const pid_t unreaped = ::fork();
    if (unreaped == 0)
        ::_exit(0);
    ASSERT_GT(unreaped, 0);
    const std::string pipe = "FAKE_PIPE_UNREAPED_HOST";
    std::error_code ec;
    const std::filesystem::path pidPath = std::filesystem::temp_directory_path() / "GE_CompileServer" / (pipe + ".pid");
    std::filesystem::create_directories(pidPath.parent_path(), ec);
    {
        std::ofstream pidFile(pidPath);
        pidFile << unreaped << "\n" << "GameEngine.CompileServerHost.dll\n";
    }
    HostWorld world;
    world.Listening = true;
    world.Version = kPreviousCompileServerVersion;
    std::vector<std::string> log;
    {
        ScopedHostWorld fake(world);
        TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
        CompileServerClient client(std::make_unique<WorldTransport>(world), pipe);
        CompileServerResponse resp;
        EXPECT_TRUE(client.Compile("{}", resp));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(log, "still serves pipe"), 0u);
    EXPECT_EQ(world.Launches, 1);
    std::filesystem::remove(pidPath, ec);
    EXPECT_EQ(::waitpid(unreaped, nullptr, 0), unreaped);
}
#endif

#if defined(PLATFORM_WINDOWS)
namespace {
// Sends request to a pipe server in this process that reads the request line and answers after replyDelay.
// The client's response deadline is 100 ms (GE_PIPE_RESPONSE_TIMEOUT_MS).
// hostPastLimit gets the client's HostPastReplyLimit().
bool SendToSlowPipeServer(const std::string& request, std::chrono::milliseconds replyDelay, std::string& reply,
                          int* hostPastLimit = nullptr) {
    const std::wstring name = L"\\\\.\\pipe\\GE_SlowPipeServer_" + std::to_wstring(::GetCurrentProcessId());
    const HANDLE server = ::CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
    EXPECT_NE(server, INVALID_HANDLE_VALUE);
    std::thread answer([server, replyDelay] {
        (void)::ConnectNamedPipe(server, nullptr); // ERROR_PIPE_CONNECTED when the client came first
        char received = 0;
        DWORD count = 0;
        while (::ReadFile(server, &received, 1, &count, nullptr) && count == 1 && received != '\n') {}
        std::this_thread::sleep_for(replyDelay);
        const std::string line = "{\"Success\": true}\n";
        (void)::WriteFile(server, line.data(), static_cast<DWORD>(line.size()), &count, nullptr);
    });
    (void)::_putenv_s("GE_PIPE_RESPONSE_TIMEOUT_MS", "100");
    PipeTransport client(name);
    const bool answered = client.Connect() && client.SendRequest(request, reply);
    if (hostPastLimit)
        *hostPastLimit = client.HostPastReplyLimit();
    (void)::_putenv_s("GE_PIPE_RESPONSE_TIMEOUT_MS", "");
    client.Close();
    answer.join();
    ::CloseHandle(server);
    return answered;
}
}

// A compile sends nothing until it ends: while the server process runs, the read outlasts the deadline.
TEST(PipeTransportWindowsRead, ALongCompileOfALiveServerIsNotCutOff) {
    std::string reply;
    EXPECT_TRUE(SendToSlowPipeServer("{}", std::chrono::milliseconds(600), reply));
    EXPECT_EQ(reply, "{\"Success\": true}\n");
}

// A control message keeps the deadline although the server process runs.
TEST(PipeTransportWindowsRead, AControlMessageEndsAtTheDeadline) {
    std::string reply;
    EXPECT_FALSE(SendToSlowPipeServer("__version__", std::chrono::milliseconds(600), reply));
}

// A compile whose server runs but sends no reply ends at the compile reply limit, which names that server.
TEST(PipeTransportWindowsRead, ACompileOfAServerWithNoReplyEndsAtTheLimit) {
    ScopedCompileReplyLimit limit(std::chrono::milliseconds(300));
    std::string reply;
    int hostPastLimit = 0;
    EXPECT_FALSE(SendToSlowPipeServer("{}", std::chrono::milliseconds(1500), reply, &hostPastLimit));
    EXPECT_EQ(hostPastLimit, static_cast<int>(::GetCurrentProcessId()));
}
#endif
