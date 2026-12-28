// EditorDebugServer's request gates over a real loopback connection, with the mark-ups'
// attribution gate as the editor registers it: a request runs inside the Agent scope and
// the scope closes when the handler returns or throws, a deferred handler included; the
// input-injection methods run outside it (issue #3289); a refusing gate keeps the handler
// from running and answers the client with its reason; a parked request waits, with its
// connection's later requests behind it, and is dropped when the connection closes; the
// gates hear each response, a deferred one included, and a reply serialized on a job as the
// client's response without its PNG payload; an assistant's binding is admitted only by a
// gate that claims it; a network-thread handler runs and is answered while the main thread
// is inside a long frame, without the gates (issue #5836); a process that holds more files than
// an fd_set has room for is served.

#include "DebugServer/AssistantSessionHandlers.h"
#include "DebugServer/DebugHandlers.h"
#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"

#include "Components/Markup/Markup.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Editor/Registries/DebugRequestGateRegistry.h"
#include "EditorChangeNotifications.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "LogCapture.h"
#include "Logger/Logger.h"
#include "MarkupECS/MarkupService.h"
#include "Markups/MarkupEditorBridge.h"
#include "Markups/MarkupRequestGate.h"
#include "Panels/Script/ScriptTextEditCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

#ifdef _WIN32
using SocketType = SOCKET;
constexpr SocketType kInvalidSocket = INVALID_SOCKET;
void CloseSocket(SocketType socket) { closesocket(socket); }
#else
using SocketType = int;
constexpr SocketType kInvalidSocket = -1;
void CloseSocket(SocketType socket) { ::close(socket); }
#endif

constexpr auto kDeadline = std::chrono::seconds(10);

sockaddr_in Loopback(uint16_t port)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    return address;
}

// A port the socket stack just handed out and released.
uint16_t FreeLoopbackPort()
{
    const SocketType socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket == kInvalidSocket)
        return 0;
    sockaddr_in address = Loopback(0);
#ifdef _WIN32
    int length = static_cast<int>(sizeof(address));
#else
    socklen_t length = sizeof(address);
#endif
    uint16_t port = 0;
    if (bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
        getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) == 0)
        port = ntohs(address.sin_port);
    CloseSocket(socket);
    return port;
}

class DebugServerRequestGatesTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
#ifdef _WIN32
        WSADATA wsa{};
        ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa), 0);
#endif
        m_OwnsMarkups = !MarkupECS::MarkupService::IsInitialized();
        if (m_OwnsMarkups)
            MarkupECS::MarkupService::Initialize();
        m_Bridge = std::make_unique<Editor::MarkupEditorBridge>(
            m_Notifications, []() { return int64{1000}; }, []() { return std::optional<std::filesystem::path>(); });
        Editor::MarkupEditorBridge::Install(m_Bridge.get());
        m_Lake = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Lake, Components::Markup{});
        ASSERT_TRUE(MarkupECS::MarkupService::Get().BeginMarkup(m_World, m_Lake, Components::MarkupAuthor::User, 1000));
        Editor::RegisterMarkupRequestGate(m_Gates);
    }

    void TearDown() override
    {
        if (m_Client != kInvalidSocket)
            CloseSocket(m_Client);
        m_Server.Stop();
        m_Bridge.reset();
        if (m_OwnsMarkups)
            MarkupECS::MarkupService::Shutdown();
#ifdef _WIN32
        WSACleanup();
#endif
    }

    void StartAndConnect()
    {
        m_Port = FreeLoopbackPort();
        ASSERT_NE(m_Port, 0);
        ASSERT_TRUE(m_Server.Start(m_Port));
        m_Client = Connect();
        ASSERT_NE(m_Client, kInvalidSocket);
    }

    // A second, non-blocking connection to the started server; the caller closes it.
    SocketType Connect()
    {
        const SocketType client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (client == kInvalidSocket)
            return client;
        sockaddr_in address = Loopback(m_Port);
        if (connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
        {
            CloseSocket(client);
            return kInvalidSocket;
        }
#ifdef _WIN32
        u_long nonBlocking = 1;
        ioctlsocket(client, FIONBIO, &nonBlocking);
#else
        fcntl(client, F_SETFL, fcntl(client, F_GETFL, 0) | O_NONBLOCK);
#endif
        return client;
    }

    void Send(const std::string& id, const std::string& method) { SendOn(m_Client, id, method); }

    void SendOn(SocketType client, const std::string& id, const std::string& method, const std::string& params = "{}")
    {
        const std::string request = "{\"id\":\"" + id + "\",\"method\":\"" + method + "\",\"params\":" + params + "}\n";
        ASSERT_EQ(send(client, request.data(), static_cast<int>(request.size()), 0),
                  static_cast<int>(request.size()));
    }

    // Runs the server's frames until `done` holds or the deadline passes.
    bool FlushUntil(const std::function<bool()>& done)
    {
        const auto deadline = std::chrono::steady_clock::now() + kDeadline;
        while (!done() && std::chrono::steady_clock::now() < deadline)
        {
            m_Server.FlushPendingRequests();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return done();
    }

    // The next reply line, parsed (discarded when the deadline passes first); the server's
    // frames run while it waits, since they are what sends the reply.
    nlohmann::json ReadReply()
    {
        std::string line;
        const auto deadline = std::chrono::steady_clock::now() + kDeadline;
        while (std::chrono::steady_clock::now() < deadline)
        {
            m_Server.FlushPendingRequests();
            char c = 0;
            while (recv(m_Client, &c, 1, 0) == 1)
            {
                if (c == '\n')
                    return nlohmann::json::parse(line, nullptr, false);
                line.push_back(c);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return nlohmann::json::parse(line, nullptr, false);
    }

    // A user's edit to the lake mark-up outside any request, and the author it was stamped with.
    Components::MarkupAuthor UserEditAuthor()
    {
        m_Notifications.NotifyComponentChange<Components::Markup>(&m_World, m_Lake,
                                                                  Editor::EditorChangeNotifications::ChangeKind::Commit);
        return m_World.GetComponent<Components::Markup>(m_Lake)->UpdatedBy;
    }

    Editor::EditorChangeNotifications m_Notifications;
    std::unique_ptr<Editor::MarkupEditorBridge> m_Bridge;
    ECS::World m_World;
    ECS::EntityHandle m_Lake;
    Editor::DebugRequestGateRegistry m_Gates;
    EditorDebugServer m_Server{m_Gates};
    SocketType m_Client = kInvalidSocket;
    uint16_t m_Port = 0;
    bool m_OwnsMarkups = false;
};

} // namespace

TEST_F(DebugServerRequestGatesTest, PrimaryFrameCallbacksRunOnceEvenWithExtraOrMissingWindows)
{
    int renders = 0;
    int missed = 0;
    int singleShots = 0;
    m_Server.SetPrimaryFrameCallbacks([] { return true; }, [&](bool rendered) {
        if (rendered)
            ++renders;
        else
            ++missed;
    });

    EXPECT_FALSE(m_Server.WantsComposite(false));
    m_Server.EnqueueRenderCallback([&] { ++singleShots; });
    EXPECT_TRUE(m_Server.WantsComposite(false));
    m_Server.RunRenderCallbacks(false);
    EXPECT_EQ(1, singleShots);
    EXPECT_EQ(0, renders);
    EXPECT_TRUE(m_Server.WantsComposite(true));
    m_Server.RunRenderCallbacks(true);
    EXPECT_FALSE(m_Server.WantsComposite(true));
    m_Server.RunRenderCallbacks(true);
    m_Server.EndFrame();
    EXPECT_EQ(1, renders);
    EXPECT_EQ(0, missed);

    m_Server.RunRenderCallbacks(false);
    m_Server.EndFrame();
    EXPECT_EQ(1, renders);
    EXPECT_EQ(1, missed);
    EXPECT_EQ(1, singleShots);
}

TEST_F(DebugServerRequestGatesTest, AThrowingHandlerStillClosesTheAgentScope)
{
    bool handled = false;
    m_Server.RegisterHandler("markup_comment", [&](const EditorDebugServer::RequestContext&) -> nlohmann::json {
        handled = true;
        EXPECT_EQ(m_Bridge->CurrentAuthor(), Components::MarkupAuthor::Agent);
        throw std::runtime_error("handler failure");
    });
    StartAndConnect();
    Send("1", "markup_comment");

    ASSERT_TRUE(FlushUntil([&] { return handled; })) << "the request never reached the handler";
    EXPECT_EQ(m_Bridge->CurrentAuthor(), Components::MarkupAuthor::User);
    EXPECT_EQ(UserEditAuthor(), Components::MarkupAuthor::User);
}

// A handler that throws is refused to its caller and logged with its method, on the main thread
// and on the network thread: the reply alone leaves the editor's log without a trace of it.
TEST_F(DebugServerRequestGatesTest, AThrowingHandlerIsLoggedWithItsMethodOnEitherThread)
{
    std::vector<std::string> errors;
    const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
    m_Server.RegisterHandler("markup_comment", [](const EditorDebugServer::RequestContext&) -> nlohmann::json {
        throw std::runtime_error("main failure");
    });
    m_Server.RegisterHandler(
        "shutdown",
        [](const EditorDebugServer::RequestContext&) -> nlohmann::json { throw std::runtime_error("network failure"); },
        EditorDebugServer::HandlerThread::Network);
    StartAndConnect();

    Send("1", "markup_comment");
    const std::string mainReply = ReadReply().dump();
    Send("2", "shutdown");
    const std::string networkReply = ReadReply().dump();

    EXPECT_NE(mainReply.find("main failure"), std::string::npos) << mainReply;
    EXPECT_NE(networkReply.find("network failure"), std::string::npos) << networkReply;
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "markup_comment failed: Handler exception: main failure"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "shutdown failed: Handler exception: network failure"), 1u);
}

// A throw of a type that is not a std::exception is refused and logged with its method too.
TEST_F(DebugServerRequestGatesTest, AHandlerThatThrowsANonStandardTypeIsLoggedWithItsMethod)
{
    std::vector<std::string> errors;
    const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
    m_Server.RegisterHandler("get_log", [](const EditorDebugServer::RequestContext&) -> nlohmann::json { throw 1; });
    StartAndConnect();

    Send("1", "get_log");
    const std::string reply = ReadReply().dump();

    EXPECT_NE(reply.find("non-standard exception"), std::string::npos) << reply;
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "get_log failed: Handler threw a non-standard exception"), 1u);
}

// Issue #3289: input_text (like send_key) routes its event inside the request, so the edit
// it causes is made during the handler; it is the user's. A port edit stays the agent's.
TEST_F(DebugServerRequestGatesTest, InjectedInputIsTheUsersAndAPortEditIsTheAgents)
{
    std::optional<Components::MarkupAuthor> typed;
    std::optional<Components::MarkupAuthor> commented;
    const auto editTheLake = [this](std::optional<Components::MarkupAuthor>& stamped) {
        m_Notifications.NotifyComponentChange<Components::Markup>(&m_World, m_Lake,
                                                                  Editor::EditorChangeNotifications::ChangeKind::Commit);
        stamped = m_World.GetComponent<Components::Markup>(m_Lake)->UpdatedBy;
        return nlohmann::json::object();
    };
    m_Server.RegisterHandler("input_text",
                             [&](const EditorDebugServer::RequestContext&) { return editTheLake(typed); });
    m_Server.RegisterHandler("markup_comment",
                             [&](const EditorDebugServer::RequestContext&) { return editTheLake(commented); });
    StartAndConnect();
    Send("1", "input_text");
    Send("2", "markup_comment");

    ASSERT_TRUE(FlushUntil([&] { return typed && commented; }));
    EXPECT_EQ(*typed, Components::MarkupAuthor::User);
    EXPECT_EQ(*commented, Components::MarkupAuthor::Agent);
}

// The scope closes when a deferred handler returns, not when its response is sent: the
// user's edits in the frames between are the user's.
TEST_F(DebugServerRequestGatesTest, ADeferredHandlerClosesTheAgentScopeBeforeItsResponse)
{
    bool handled = false;
    bool ready = false;
    m_Server.RegisterHandler("take_screenshot", [&](const EditorDebugServer::RequestContext& ctx) {
        handled = true;
        EXPECT_EQ(m_Bridge->CurrentAuthor(), Components::MarkupAuthor::Agent);
        m_Server.EnqueueDeferredResponse(ctx.id, [&](nlohmann::json& result) {
            result = nlohmann::json{{"captured", true}};
            return ready;
        });
        return EditorDebugServer::DeferredMarker();
    });
    StartAndConnect();
    Send("1", "take_screenshot");

    ASSERT_TRUE(FlushUntil([&] { return handled; }));
    m_Server.FlushPendingRequests();
    EXPECT_EQ(UserEditAuthor(), Components::MarkupAuthor::User);
    ready = true;
    const nlohmann::json reply = ReadReply();
    EXPECT_EQ(reply.value("ok", false), true) << reply.dump();
}

// The second half of a deferred request runs UI code too (click_element releases its button in a
// later frame). A poll that throws is refused to its caller and logged like a throwing handler, and
// the server answers the next request.
TEST_F(DebugServerRequestGatesTest, ADeferredPollThatThrowsIsRefusedAndTheServerGoesOn)
{
    std::vector<std::string> errors;
    const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
    m_Server.RegisterHandler("click_element", [&](const EditorDebugServer::RequestContext& ctx) {
        m_Server.EnqueueDeferredResponse(ctx.id, [](nlohmann::json&) -> bool {
            throw std::runtime_error("release failure");
        });
        return EditorDebugServer::DeferredMarker();
    });
    m_Server.RegisterHandler("get_log",
                             [](const EditorDebugServer::RequestContext&) { return nlohmann::json{{"lines", 0}}; });
    StartAndConnect();

    Send("1", "click_element");
    const nlohmann::json refused = ReadReply();
    Send("2", "get_log");
    const nlohmann::json answered = ReadReply();

    EXPECT_EQ(refused.value("ok", true), false) << refused.dump();
    EXPECT_NE(refused.dump().find("release failure"), std::string::npos) << refused.dump();
    EXPECT_EQ(answered.value("ok", false), true) << answered.dump();
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "click_element failed: Handler exception: release failure"), 1u);
}

TEST_F(DebugServerRequestGatesTest, ARefusingGateAnswersWithItsReasonAndTheHandlerNeverRuns)
{
    Editor::DebugRequestGate refuses;
    refuses.GateId = "refuses";
    refuses.Before = [](const Editor::DebugRequestGateContext&) {
        return Editor::DebugRequestVerdict{Editor::DebugRequestDecision::Refuse, "Stop play mode, then retry."};
    };
    m_Gates.Register(std::move(refuses));
    bool handled = false;
    m_Server.RegisterHandler("save_scene", [&](const EditorDebugServer::RequestContext&) {
        handled = true;
        return nlohmann::json::object();
    });
    StartAndConnect();
    Send("1", "save_scene");

    const nlohmann::json reply = ReadReply();
    EXPECT_FALSE(handled);
    EXPECT_EQ(reply.value("ok", true), false) << reply.dump();
    EXPECT_EQ(reply.value("error", std::string()), "Stop play mode, then retry.");
    EXPECT_EQ(m_Bridge->CurrentAuthor(), Components::MarkupAuthor::User);
}

// A gate hears that a connection closed, after the requests it sent.
TEST_F(DebugServerRequestGatesTest, AGateHearsThatAConnectionClosed)
{
    std::vector<std::string> log;
    Editor::DebugRequestGate gate;
    gate.GateId = "listens";
    gate.Before = [&log](const Editor::DebugRequestGateContext& context) {
        log.push_back("before:" + std::to_string(context.ClientId));
        return Editor::DebugRequestVerdict{};
    };
    gate.ClientClosed = [&log](uint32_t clientId) { log.push_back("closed:" + std::to_string(clientId)); };
    m_Gates.Register(std::move(gate));
    m_Server.RegisterHandler("get_log", [](const EditorDebugServer::RequestContext&) { return nlohmann::json::object(); });
    StartAndConnect();
    Send("1", "get_log");
    ASSERT_TRUE(FlushUntil([&] { return !log.empty(); }));
    CloseSocket(m_Client);
    m_Client = kInvalidSocket;

    ASSERT_TRUE(FlushUntil([&] { return log.size() == 2; })) << "the gate never heard the close";
    EXPECT_EQ(log[0].substr(0, 7), "before:");
    EXPECT_EQ(log[1], "closed:" + log[0].substr(7));
}

// A caller without a screen hears that its undo was refused, why, and for which document. With `force` the undo runs.
TEST_F(DebugServerRequestGatesTest, AnUndoThatADocumentRefusesIsNotReportedAsDone)
{
    const auto history = std::make_unique<Editor::UndoRedoService>();
    const auto script = Editor::ScriptHistoryDocument::Open("debug-port-pulled.cs", "one");
    script->SetText("two");
    history->CommitAlreadyApplied(std::make_unique<Editor::ScriptTextEditCommand>(script, "one", "two"));
    script->MarkSaved();
    script->ReconcileDiskText("pulled");
    RegisterUndoDebugHandlers(m_Server, history);
    StartAndConnect();

    Send("1", "undo");
    const nlohmann::json refused = ReadReply().value("result", nlohmann::json::object());
    EXPECT_EQ(refused.value("undone", true), false) << refused.dump();
    EXPECT_NE(refused.value("reason", "").find("changed since this step"), std::string::npos) << refused.dump();
    EXPECT_EQ(refused.value("changedDocuments", nlohmann::json()), nlohmann::json({"debug-port-pulled.cs"}));
    EXPECT_EQ(script->GetText(), "pulled");

    SendOn(m_Client, "2", "undo", R"({"force":true})");
    const nlohmann::json forced = ReadReply().value("result", nlohmann::json::object());
    EXPECT_EQ(forced.value("undone", false), true) << forced.dump();
    EXPECT_EQ(script->GetText(), "one");

    Send("3", "redo");
    const nlohmann::json redone = ReadReply().value("result", nlohmann::json::object());
    EXPECT_EQ(redone.value("redone", false), true) << redone.dump();
    EXPECT_EQ(script->GetText(), "pulled");
}

// With no gate claiming assistant_bind (no AI Assistant loaded), the binding is refused,
// so the assistant's MCP server fails closed; a claiming gate's admission binds.
TEST_F(DebugServerRequestGatesTest, AnAssistantBindingIsAdmittedOnlyByAClaimingGate)
{
    RegisterAssistantSessionHandlers(m_Server);
    StartAndConnect();
    Send("1", "assistant_bind");
    const nlohmann::json unclaimed = ReadReply();
    EXPECT_EQ(unclaimed.value("ok", true), false) << unclaimed.dump();

    Editor::DebugRequestGate assistant;
    assistant.GateId = "assistant";
    assistant.Before = [](const Editor::DebugRequestGateContext&) { return Editor::DebugRequestVerdict{}; };
    assistant.ClaimedMethods = {"assistant_bind"};
    m_Gates.Register(std::move(assistant));
    Send("2", "assistant_bind");
    const nlohmann::json claimed = ReadReply();
    EXPECT_EQ(claimed.value("ok", false), true) << claimed.dump();
}

namespace
{
// A gate that parks `parkedMethod` while `hold` is set and logs every Before as
// "<method>#<request id>".
Editor::DebugRequestGate ParkingGate(const std::string& parkedMethod, const bool& hold, std::vector<std::string>& log)
{
    Editor::DebugRequestGate gate;
    gate.GateId = "parks";
    gate.Before = [parkedMethod, &hold, &log](const Editor::DebugRequestGateContext& context) {
        log.push_back(std::string(context.Method) + "#" + std::to_string(context.RequestId));
        if (hold && context.Method == parkedMethod)
            return Editor::DebugRequestVerdict{Editor::DebugRequestDecision::Park, ""};
        return Editor::DebugRequestVerdict{};
    };
    return gate;
}
} // namespace

// A parked request is offered again each frame under its own id; its connection's later
// request (a read) waits behind it and runs after it, while another connection's runs.
TEST_F(DebugServerRequestGatesTest, AParkedRequestHoldsItsConnectionsLaterRequestsInOrder)
{
    bool hold = true;
    std::vector<std::string> gateLog;
    m_Gates.Register(ParkingGate("save_scene", hold, gateLog));
    std::vector<std::string> ran;
    for (const char* method : {"save_scene", "get_log", "get_camera"})
        m_Server.RegisterHandler(method, [&ran, method](const EditorDebugServer::RequestContext&) {
            ran.push_back(method);
            return nlohmann::json::object();
        });
    StartAndConnect();
    const SocketType other = Connect();
    ASSERT_NE(other, kInvalidSocket);
    Send("1", "save_scene");
    Send("2", "get_log");
    ASSERT_TRUE(FlushUntil([&] { return gateLog.size() >= 3; })) << "the parked request was not offered again";
    SendOn(other, "3", "get_camera");
    ASSERT_TRUE(FlushUntil([&] { return ran.size() == 1; }));
    EXPECT_EQ(ran, (std::vector<std::string>{"get_camera"}));

    hold = false;
    ASSERT_TRUE(FlushUntil([&] { return ran.size() == 3; }));
    CloseSocket(other);
    EXPECT_EQ(ran, (std::vector<std::string>{"get_camera", "save_scene", "get_log"}));
    EXPECT_EQ(gateLog[0], gateLog[1]) << "a parked request keeps its id when offered again";
    EXPECT_EQ(std::count(gateLog.begin(), gateLog.end(), std::string("get_log#2")), 1)
        << "a request behind a parked one is offered once, after it";
    const nlohmann::json first = ReadReply();
    const nlohmann::json second = ReadReply();
    EXPECT_EQ(first.value("id", std::string()), "1") << first.dump();
    EXPECT_EQ(second.value("id", std::string()), "2") << second.dump();
}

TEST_F(DebugServerRequestGatesTest, AParkedRequestIsDroppedUnansweredWhenItsConnectionCloses)
{
    const bool hold = true;
    std::vector<std::string> gateLog;
    Editor::DebugRequestGate gate = ParkingGate("save_scene", hold, gateLog);
    bool closed = false;
    int answered = 0;
    gate.ClientClosed = [&closed](uint32_t) { closed = true; };
    gate.After = [&answered](const Editor::DebugRequestGateContext&, const nlohmann::json*) { ++answered; };
    m_Gates.Register(std::move(gate));
    bool handled = false;
    m_Server.RegisterHandler("save_scene", [&handled](const EditorDebugServer::RequestContext&) {
        handled = true;
        return nlohmann::json::object();
    });
    StartAndConnect();
    Send("1", "save_scene");
    ASSERT_TRUE(FlushUntil([&] { return gateLog.size() >= 2; }));
    CloseSocket(m_Client);
    m_Client = kInvalidSocket;

    ASSERT_TRUE(FlushUntil([&] { return closed; })) << "the gate never heard the close";
    const size_t offers = gateLog.size();
    m_Server.FlushPendingRequests();
    EXPECT_EQ(gateLog.size(), offers) << "a dropped request is not offered again";
    EXPECT_FALSE(handled);
    EXPECT_EQ(answered, 0);
}

// After hears each response under the request's id: a refusal at once, a deferred
// response when it is sent.
TEST_F(DebugServerRequestGatesTest, TheGatesHearEachResponseADeferredOneWhenItIsSent)
{
    std::vector<uint64_t> admitted;
    std::vector<std::string> answered;
    Editor::DebugRequestGate gate;
    gate.GateId = "listens";
    gate.Before = [&admitted](const Editor::DebugRequestGateContext& context) {
        admitted.push_back(context.RequestId);
        return context.Method == "save_scene"
                   ? Editor::DebugRequestVerdict{Editor::DebugRequestDecision::Refuse, "Not now."}
                   : Editor::DebugRequestVerdict{};
    };
    gate.After = [&answered](const Editor::DebugRequestGateContext& context, const nlohmann::json* response) {
        answered.push_back(std::string(context.Method) + "#" + std::to_string(context.RequestId) + ":" +
                           (response ? (response->value("ok", false) ? "true" : "false") : "null"));
    };
    m_Gates.Register(std::move(gate));
    bool ready = false;
    m_Server.RegisterHandler("take_screenshot", [&](const EditorDebugServer::RequestContext& ctx) {
        m_Server.EnqueueDeferredResponse(ctx.id, [&ready](nlohmann::json& result) {
            result = nlohmann::json{{"captured", true}};
            return ready;
        });
        return EditorDebugServer::DeferredMarker();
    });
    m_Server.RegisterHandler("save_scene", [](const EditorDebugServer::RequestContext&) { return nlohmann::json::object(); });
    StartAndConnect();
    Send("1", "take_screenshot");
    Send("2", "save_scene");

    ASSERT_TRUE(FlushUntil([&] { return answered.size() == 1; }));
    ASSERT_EQ(admitted.size(), 2u);
    EXPECT_EQ(answered[0], "save_scene#" + std::to_string(admitted[1]) + ":false");
    ready = true;
    ASSERT_TRUE(FlushUntil([&] { return answered.size() == 2; }));
    EXPECT_EQ(answered[1], "take_screenshot#" + std::to_string(admitted[0]) + ":true");
}

// A capture reply serialized on a job goes to the client whole, and the gates hear it as the
// same response without the PNG's base64: the file path and size a gate records stay.
TEST_F(DebugServerRequestGatesTest, TheGatesHearAReplySerializedOnAJobWithoutItsImagePayload)
{
    std::optional<nlohmann::json> heard;
    Editor::DebugRequestGate gate;
    gate.GateId = "listens";
    gate.Before = [](const Editor::DebugRequestGateContext&) { return Editor::DebugRequestVerdict{}; };
    gate.After = [&heard](const Editor::DebugRequestGateContext&, const nlohmann::json* response) {
        heard = response ? *response : nlohmann::json(nullptr);
    };
    m_Gates.Register(std::move(gate));
    // An inline pool runs the job when the handler submits it. The reply is ready at its first
    // poll, so the server's poll budget cannot end the request first.
    JobSystem::WorkStealingThreadPool jobs(0);
    const nlohmann::json capture{{"filePath", "C:/captures/screenshot_viewport_1.png"},
                                 {"pngBase64", "iVBORw0KGgo="},
                                 {"width", 640},
                                 {"height", 360}};
    m_Server.RegisterHandler("take_screenshot", [&](const EditorDebugServer::RequestContext& ctx) {
        auto job = std::make_shared<JobSystem::TaskHandle>(
            Editor::SubmitHandlerReplyJob(jobs, ctx.id, [capture] { return capture; }));
        m_Server.EnqueueDeferredResponse(ctx.id, [job](nlohmann::json& result) {
            std::string error;
            return Editor::PollHandlerReplyJob(*job, result, error);
        });
        return EditorDebugServer::DeferredMarker();
    });
    StartAndConnect();
    Send("1", "take_screenshot");

    const nlohmann::json reply = ReadReply();
    EXPECT_EQ(reply.value("result", nlohmann::json()), capture) << "the client receives the reply whole: " << reply.dump();
    ASSERT_TRUE(FlushUntil([&] { return heard.has_value(); }));
    nlohmann::json expected = reply;
    expected["result"].erase("pngBase64");
    EXPECT_EQ(*heard, expected);
}

// The editor's quit: a request sent while the main thread is inside a long frame (no
// FlushPendingRequests) runs and is answered within the bound, so the loop can stop at that
// frame's end. The gates are main-thread objects and hear nothing of it.
TEST_F(DebugServerRequestGatesTest, ANetworkThreadHandlerAnswersDuringALongFrameWithoutTheGates)
{
    constexpr auto kLongFrame = std::chrono::seconds(2);
    constexpr auto kBound = std::chrono::milliseconds(500);
    int gateCalls = 0;
    Editor::DebugRequestGate gate;
    gate.GateId = "counts";
    gate.Before = [&gateCalls](const Editor::DebugRequestGateContext&) {
        ++gateCalls;
        return Editor::DebugRequestVerdict{};
    };
    m_Gates.Register(std::move(gate));
    std::atomic<bool> quitRequested{false};
    m_Server.RegisterHandler(
        "shutdown",
        [&quitRequested](const EditorDebugServer::RequestContext&) {
            quitRequested = true;
            return nlohmann::json{{"ok", true}};
        },
        EditorDebugServer::HandlerThread::Network);
    StartAndConnect();

    const auto sent = std::chrono::steady_clock::now();
    Send("1", "shutdown");
    std::string line;
    bool answered = false;
    while (!answered && std::chrono::steady_clock::now() - sent < kLongFrame)
    {
        char c = 0;
        while (!answered && recv(m_Client, &c, 1, 0) == 1)
        {
            if (c == '\n')
                answered = true;
            else
                line.push_back(c);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto delay = std::chrono::steady_clock::now() - sent;

    ASSERT_TRUE(answered) << "no answer within the " << kLongFrame.count() << " s frame";
    EXPECT_TRUE(quitRequested);
    EXPECT_LT(delay, kBound) << std::chrono::duration_cast<std::chrono::milliseconds>(delay).count() << " ms";
    const nlohmann::json reply = nlohmann::json::parse(line, nullptr, false);
    EXPECT_EQ(reply.value("ok", false), true) << line;
    EXPECT_EQ(gateCalls, 0);
}

#ifndef _WIN32
// Every file, texture pack and listener of the process takes a descriptor number, so the number of a
// new connection passes FD_SETSIZE in an editor with a large project.
TEST_F(DebugServerRequestGatesTest, AConnectionAboveTheRoomOfAnFdSetIsServed)
{
    rlimit before{};
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &before), 0);
    rlimit raised = before;
    raised.rlim_cur = std::min<rlim_t>(std::max<rlim_t>(before.rlim_cur, FD_SETSIZE * 2), before.rlim_max);
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &raised), 0);

    std::vector<int> held;
    while (held.empty() || held.back() <= FD_SETSIZE)
    {
        const int file = open("/dev/null", O_RDONLY);
        if (file < 0)
            break;
        held.push_back(file);
    }
    const bool passed = !held.empty() && held.back() > FD_SETSIZE;

    m_Server.RegisterHandler("get_log",
                             [](const EditorDebugServer::RequestContext&) { return nlohmann::json{{"lines", 0}}; });
    nlohmann::json reply;
    if (passed)
    {
        StartAndConnect();
        Send("1", "get_log");
        reply = ReadReply();
    }
    m_Server.Stop();
    for (const int file : held)
        ::close(file);
    if (m_Client != kInvalidSocket)
        CloseSocket(std::exchange(m_Client, kInvalidSocket));
    setrlimit(RLIMIT_NOFILE, &before);

    if (!passed)
        GTEST_SKIP() << "the process may not hold " << FD_SETSIZE << " files";
    ASSERT_TRUE(reply.is_object()) << "no reply within the deadline";
    EXPECT_EQ(reply.value("ok", false), true) << reply.dump();
}
#endif
