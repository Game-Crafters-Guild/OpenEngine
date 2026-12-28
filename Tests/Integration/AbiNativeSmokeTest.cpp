#include "Scripting/ScriptingABI.h"
#include "Scripting/ContentFileABI.h"
#include "Scripting/ModelABI.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Logger/Logger.h"
#include "Core/Engine.h"
#include "Engine/GameUI/GameplayUI.h"
#include "Scripting/ScriptManager.h"
#include "ScopedShippedContent.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace GameEngine;

TEST(ScriptingAbi, CanLoadInterfaceAndCallBasics)
{
    const void* table = nullptr;
    uint32_t size = 0;
    ASSERT_EQ(GE_GetInterface(GE_ABI_VERSION_CURRENT, &table, &size), GE_Result_Ok);
    ASSERT_NE(table, nullptr);
    ASSERT_EQ(size, sizeof(GE_Interface_v1));

    auto* iface = reinterpret_cast<const GE_Interface_v1*>(table);
    ASSERT_EQ(iface->abiVersion, GE_ABI_VERSION_CURRENT);

    // Log
    ASSERT_NE(iface->Log, nullptr);
    EXPECT_EQ(iface->Log(GE_Log_Info, "ABI smoke: log", 14), GE_Result_Ok);

    // ECS getters require initialized engine
    auto& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized()) {
        ApplicationConfig cfg; cfg.AssetDirectory = "Assets";

        ScriptsConfig scriptsConfig{};
        scriptsConfig.enableHotReload = false;
        engine.SetScriptsConfig(scriptsConfig);

        ASSERT_TRUE(engine.Initialize(cfg));
    }

    // World handle and entity count
    GE_Handle world = 0;
    ASSERT_NE(iface->ECS_GetWorldHandle, nullptr);
    ASSERT_EQ(iface->ECS_GetWorldHandle(&world), GE_Result_Ok);
    ASSERT_NE(world, 0ull);

    int32_t count = -1;
    ASSERT_NE(iface->ECS_GetEntityCount, nullptr);
    ASSERT_EQ(iface->ECS_GetEntityCount(world, &count), GE_Result_Ok);
    EXPECT_GE(count, 0);
}

// Negative-path guards to ensure ECS helpers fail predictably and do not
// corrupt out parameters on error.

TEST(ScriptingAbi, EcsGetWorldHandle_NullOutParam_ReturnsInvalidArg)
{
	// Passing a null outWorld pointer should be rejected without crashing.
	EXPECT_EQ(GE_ECS_GetWorldHandle(nullptr), GE_Result_InvalidArg);
}

TEST(ScriptingAbi, EcsGetEntityCount_InvalidArgs_ReturnInvalidArg)
{
	int32_t count = 123;
	// world == 0 should be treated as invalid and must not overwrite the out param.
	EXPECT_EQ(GE_ECS_GetEntityCount(0, &count), GE_Result_InvalidArg);
	EXPECT_EQ(count, 123);

	// Null outCount should also be rejected.
	EXPECT_EQ(GE_ECS_GetEntityCount(0, nullptr), GE_Result_InvalidArg);
}

static void GE_CDECL AbiTestNoopEventCb(const GE_UIEventData*, void*) {}

// Game-UI ABI boundary: the document-layer GE_GameUI_FindElement and the element-layer
// GE_UIElement_* exports link, and the safety contract no-ops when no GameUIHost is
// registered — an unresolvable handle must report not-found, never dereference. (The
// positive find + register + drive path is covered at the host level in UITests
// GameUIHostTests, which has the headless device harness; this pins the C ABI surface and
// the null-host safety the managed side relies on.)
TEST(ScriptingAbi, GameUiExportsAreSafeWithNoHost)
{
	auto& engine = EngineCore::GetInstance();
	if (!engine.IsInitialized()) {
		ApplicationConfig cfg; cfg.AssetDirectory = "Assets";
		ScriptsConfig scriptsConfig{};
		scriptsConfig.enableHotReload = false;
		engine.SetScriptsConfig(scriptsConfig);
		ASSERT_TRUE(engine.Initialize(cfg));
	}
	// Guarantee no active gameplay host for this test (#1051's accessor owns the slot).
	GameUI::SetHost(nullptr);

	// Document layer: with no host nothing resolves, and the out-param is zeroed rather than
	// left holding a stale id a caller might then use.
	uint64_t instanceId = 12345;
	EXPECT_EQ(GE_GameUI_FindElement(0, "hp-fill", &instanceId), GE_Result_NotFound);
	EXPECT_EQ(instanceId, 0ull) << "outInstanceId must be zeroed even when nothing resolves";
	EXPECT_EQ(GE_GameUI_FindElement(0, "hp-fill", nullptr), GE_Result_InvalidArg);
	// A null or empty id is a caller error, rejected BEFORE the lookup — an empty id
	// would otherwise match the first element that has no id, i.e. most of a tree, and
	// mint a durable handle to it. Rejected either way, host or no host.
	instanceId = 5;
	EXPECT_EQ(GE_GameUI_FindElement(0, nullptr, &instanceId), GE_Result_InvalidArg);
	EXPECT_EQ(instanceId, 0ull) << "outInstanceId must be zeroed even on the reject path";
	instanceId = 5;
	EXPECT_EQ(GE_GameUI_FindElement(0, "", &instanceId), GE_Result_InvalidArg);
	EXPECT_EQ(instanceId, 0ull);
	// The point query: with no host nothing takes the point; a point that is not a number
	// is a caller error.
	instanceId = 5;
	EXPECT_EQ(GE_GameUI_FindPointerTargetAt(10.0f, 10.0f, &instanceId), GE_Result_NotFound);
	EXPECT_EQ(instanceId, 0ull);
	EXPECT_EQ(GE_GameUI_FindPointerTargetAt(10.0f, 10.0f, nullptr), GE_Result_InvalidArg);
	instanceId = 5;
	EXPECT_EQ(GE_GameUI_FindPointerTargetAt(std::numeric_limits<float>::quiet_NaN(), 10.0f, &instanceId),
	          GE_Result_InvalidArg);
	EXPECT_EQ(instanceId, 0ull);
	// The press query: with no host the press goes to the game; the out-parameter is optional;
	// a point that is not a number is a caller error.
	instanceId = 5;
	EXPECT_EQ(GE_GameUI_TakesPointerPressAt(10.0f, 10.0f, &instanceId), GE_Result_NotFound);
	EXPECT_EQ(instanceId, 0ull);
	EXPECT_EQ(GE_GameUI_TakesPointerPressAt(10.0f, 10.0f, nullptr), GE_Result_NotFound);
	instanceId = 5;
	EXPECT_EQ(GE_GameUI_TakesPointerPressAt(10.0f, std::numeric_limits<float>::quiet_NaN(), &instanceId),
	          GE_Result_InvalidArg);
	EXPECT_EQ(instanceId, 0ull);

	// Element layer: a null callback is rejected up front (before any host lookup) and the
	// out-param is initialized.
	uint64_t token = 12345;
	EXPECT_EQ(GE_UIElement_RegisterEvent(1, "UI.ButtonClick", nullptr, nullptr, &token), GE_Result_InvalidArg);
	EXPECT_EQ(token, 0ull) << "outToken must be zeroed even on the reject path";

	// An unknown or empty event name is a caller error, rejected BEFORE any host lookup —
	// a name nothing dispatches would otherwise mint a subscription that can never fire.
	token = 7;
	EXPECT_EQ(GE_UIElement_RegisterEvent(1, "UI.NotAnEvent", &AbiTestNoopEventCb, nullptr, &token),
	          GE_Result_InvalidArg);
	EXPECT_EQ(token, 0ull);
	EXPECT_EQ(GE_UIElement_RegisterEvent(1, nullptr, &AbiTestNoopEventCb, nullptr, &token), GE_Result_InvalidArg);
	EXPECT_EQ(GE_UIElement_RegisterEvent(1, "", &AbiTestNoopEventCb, nullptr, &token), GE_Result_InvalidArg);
	EXPECT_EQ(GE_UIElement_UnregisterEvent(1, "UI.NotAnEvent", 1), GE_Result_InvalidArg);

	// With no host, no instance id resolves — including one that was live in an earlier
	// session, since ids are never reused.
	EXPECT_EQ(GE_UIElement_SetWidthPercent(1, 50.0f), GE_Result_NotFound);
	EXPECT_EQ(GE_UIElement_SetOffset(1, 10.0f, 20.0f), GE_Result_NotFound);
	EXPECT_EQ(GE_UIElement_CapturePointer(1), GE_Result_NotFound);
	EXPECT_EQ(GE_UIElement_ReleasePointer(0), GE_Result_NotFound);
	EXPECT_EQ(GE_UIElement_SetLabelText(1, "100 / 100"), GE_Result_NotFound);
	EXPECT_EQ(GE_UIElement_SetClass(1, "low-health", 1), GE_Result_NotFound);

	// 0 is never a live element, on any export.
	EXPECT_EQ(GE_UIElement_SetWidthPercent(0, 50.0f), GE_Result_NotFound);
	EXPECT_EQ(GE_UIElement_SetLabelText(0, nullptr), GE_Result_NotFound);

	// An empty/null class name is a caller error, not a lookup failure — and it is rejected
	// before the lookup, so the result does not depend on whether a host exists.
	EXPECT_EQ(GE_UIElement_SetClass(1, nullptr, 1), GE_Result_InvalidArg);
	EXPECT_EQ(GE_UIElement_SetClass(1, "", 0), GE_Result_InvalidArg);

	// A real callback still resolves to not-found (no host) and is never invoked; token stays 0.
	token = 7;
	EXPECT_EQ(GE_UIElement_RegisterEvent(1, "UI.ButtonClick", &AbiTestNoopEventCb, nullptr, &token),
	          GE_Result_NotFound);
	EXPECT_EQ(token, 0ull) << "outToken stays 0 when nothing was registered";

	// Unregister with no host is a safe no-op (element already gone), not a failure.
	EXPECT_EQ(GE_UIElement_UnregisterEvent(1, "UI.ButtonClick", 123), GE_Result_Ok);
	EXPECT_EQ(GE_UIElement_UnregisterEvent(0, "UI.MouseMove", 0), GE_Result_Ok);

	// Liveness is a QUERY: with nothing resolvable the answer is Ok/false, not an error —
	// a binding must be able to tell "dead" from "the engine is not up".
	int32_t alive = 42;
	EXPECT_EQ(GE_UIElement_IsAlive(1, &alive), GE_Result_Ok);
	EXPECT_EQ(alive, 0) << "an unresolvable id must report not-alive, not alive";
	EXPECT_EQ(GE_UIElement_IsAlive(0, &alive), GE_Result_Ok);
	EXPECT_EQ(alive, 0);
	EXPECT_EQ(GE_UIElement_IsAlive(1, nullptr), GE_Result_InvalidArg);

	// The element-scoped tag id is an operation on an element, so an unresolvable id is
	// not-found — the asymmetry with IsAlive above is deliberate.
	uint64_t tagId = 99;
	EXPECT_EQ(GE_UIElement_GetTagId(1, &tagId), GE_Result_NotFound);
	EXPECT_EQ(tagId, 0ull) << "outTagId must be zeroed even when nothing resolves";
	EXPECT_EQ(GE_UIElement_GetTagId(1, nullptr), GE_Result_InvalidArg);

	// Tag NAME -> id needs no host at all: the factory registry is process-wide. That the
	// answer AGREES with the registry's own type->id cache is asserted in UITests, which
	// links the UI module; here the C surface's contract is what is pinned.
	EXPECT_EQ(GE_UI_GetTagId("button", &tagId), GE_Result_Ok);
	EXPECT_NE(tagId, 0ull) << "built-in controls must be registered by the time the ABI is callable";
	EXPECT_EQ(GE_UI_GetTagId("not-a-registered-tag", &tagId), GE_Result_Ok);
	EXPECT_EQ(tagId, 0ull) << "an unknown tag answers 0, it does not fail";
	EXPECT_EQ(GE_UI_GetTagId(nullptr, &tagId), GE_Result_InvalidArg);
	EXPECT_EQ(GE_UI_GetTagId("", &tagId), GE_Result_InvalidArg);
	EXPECT_EQ(GE_UI_GetTagId("button", nullptr), GE_Result_InvalidArg);

	// The event allowlist, reconciled against the REAL export rather than against a copy of
	// itself. Each name a binding may send must be KNOWN here — with no host the answer is
	// not-found (the element did not resolve), which is exactly what distinguishes it from
	// the InvalidArg an unknown name gets before any lookup. The managed binding and the
	// test double both carry hand-mirrored copies of this list; this is the only place that
	// can catch either of them drifting from the engine.
	for (const char* eventName : {"UI.ButtonClick", "UI.MouseEnter", "UI.MouseMove", "UI.FocusIn",
	                              "UI.ValueChanging", "UI.ValueChanged", "UI.ScrollOffsetChanged",
	                              "UI.AttachedToPanel", "UI.DetachedFromPanel"}) {
		token = 7;
		EXPECT_EQ(GE_UIElement_RegisterEvent(1, eventName, &AbiTestNoopEventCb, nullptr, &token),
		          GE_Result_NotFound)
		    << "event name '" << eventName << "' is not on the ABI's allowlist, so a binding that "
		       "sends it would get InvalidArg — one of the three copies of this list has drifted";
		EXPECT_EQ(token, 0ull);
		EXPECT_EQ(GE_UIElement_UnregisterEvent(1, eventName, 1), GE_Result_Ok);
	}

	// The typed value accessors: same safety contract as every element export — a handle that
	// does not resolve is not-found with the out-param zeroed, a null out-param is a caller
	// error caught before any lookup. The type rules and delivery need a live tree and are
	// pinned in UITests (GameUIElementHandleTests).
	float floatValue = 99.0f;
	EXPECT_EQ(GE_UIElement_GetValueFloat(1, &floatValue), GE_Result_NotFound);
	EXPECT_EQ(floatValue, 0.0f) << "out-params must be zeroed even when nothing resolves";
	EXPECT_EQ(GE_UIElement_GetValueFloat(1, nullptr), GE_Result_InvalidArg);
	EXPECT_EQ(GE_UIElement_SetValueFloat(1, 1.0f, 1), GE_Result_NotFound);
	int32_t boolValue = 99;
	EXPECT_EQ(GE_UIElement_GetValueBool(1, &boolValue), GE_Result_NotFound);
	EXPECT_EQ(boolValue, 0);
	EXPECT_EQ(GE_UIElement_SetValueBool(1, 1, 0), GE_Result_NotFound);
	char textBuf[8] = {};
	int32_t textLen = 99;
	EXPECT_EQ(GE_UIElement_GetValueText(1, textBuf, sizeof(textBuf), &textLen), GE_Result_NotFound);
	EXPECT_EQ(textLen, 0);
	EXPECT_EQ(GE_UIElement_SetValueText(1, "x", 1), GE_Result_NotFound);
	float scrollX = 99.0f;
	float scrollY = 99.0f;
	EXPECT_EQ(GE_UIElement_GetScrollOffset(1, &scrollX, &scrollY), GE_Result_NotFound);
	EXPECT_EQ(scrollX, 0.0f);
	EXPECT_EQ(scrollY, 0.0f);
	EXPECT_EQ(GE_UIElement_GetScrollOffset(1, nullptr, &scrollY), GE_Result_InvalidArg);
	EXPECT_EQ(GE_UIElement_SetScrollX(1, 1.0f), GE_Result_NotFound);
	EXPECT_EQ(GE_UIElement_SetScrollY(1, 1.0f), GE_Result_NotFound);
	int32_t index = 99;
	EXPECT_EQ(GE_UIElement_GetDropdownSelectedIndex(1, &index), GE_Result_NotFound);
	EXPECT_EQ(GE_UIElement_SetDropdownSelectedIndex(1, 0, 1), GE_Result_NotFound);
	EXPECT_EQ(GE_UIElement_GetDropdownSelectedLabel(1, textBuf, sizeof(textBuf), &textLen),
	          GE_Result_NotFound);

	// Paint order: a dead handle is NotFound rather than a silent write.
	EXPECT_EQ(GE_UIElement_SetZIndex(1, 10), GE_Result_NotFound);

	// The rect: a dead handle is NotFound, and a null out-parameter is InvalidArg rather than a crash.
	float rectX = 0.0f, rectY = 0.0f, rectWidth = 0.0f, rectHeight = 0.0f;
	EXPECT_EQ(GE_UIElement_GetRect(1, &rectX, &rectY, &rectWidth, &rectHeight), GE_Result_NotFound);
	EXPECT_EQ(GE_UIElement_GetRect(1, nullptr, &rectY, &rectWidth, &rectHeight), GE_Result_InvalidArg);
}


// A triangle whose node "Socket" carries extras.
constexpr std::string_view kSocketExtras = R"({"offset": [0, 1.5, 0]})";
constexpr std::string_view kTriangleWithSocketExtras = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}],
  "nodes": [{"name": "Socket", "mesh": 0, "extras": {"offset": [0, 1.5, 0]}}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

namespace
{
// The engine this file's model tests run in: initialized here unless a test before them did.
void EnsureEngineForModelTests()
{
    auto& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized()) {
        ApplicationConfig cfg; cfg.AssetDirectory = "Assets";
        ScriptsConfig scriptsConfig{};
        scriptsConfig.enableHotReload = false;
        engine.SetScriptsConfig(scriptsConfig);
        ASSERT_TRUE(engine.Initialize(cfg));
    }
}

// Registers a loaded triangle whose node "Socket" carries kSocketExtras.
void RegisterSocketModel(const GUID& modelGuid)
{
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    ASSERT_NE(assetManager, nullptr);
    auto model = std::make_shared<ModelAsset>(modelGuid, std::filesystem::path("abi_socket_extras.gltf"));
    ASSERT_TRUE(model->LoadFromData(Vector<uint8>(kTriangleWithSocketExtras.begin(), kTriangleWithSocketExtras.end())));
    assetManager->RegisterLoadedAsset(modelGuid, model);
}
} // namespace

// GE_Model_GetExtras reads what a loaded model kept, under the text-out contract ModelApi.GetExtras
// relies on: a length query, a full read, a short buffer that still reports the whole length. It refuses
// bad buffer arguments before it looks the model up.
TEST(ScriptingAbi, ModelGetExtrasReadsWhatTheLoadedModelKept)
{
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    auto& engine = EngineCore::GetInstance();
    AssetManager* assetManager = engine.TryGetAssetManager();
    const GUID modelGuid = GUID::Generate();
    ASSERT_NO_FATAL_FAILURE(RegisterSocketModel(modelGuid));
    uint8 guidBytes[GUID::kSize];
    modelGuid.WriteBytes(guidBytes);
    const std::string_view socket = "Socket";
    const auto socketLength = static_cast<uint32_t>(socket.size());

    int32_t length = -1;
    ASSERT_EQ(GE_Model_GetExtras(guidBytes, GE_ModelObjectKind_Node, socket.data(), socketLength, nullptr, 0, &length),
              GE_Result_Ok);
    ASSERT_EQ(length, static_cast<int32_t>(kSocketExtras.size()));
    std::string text(static_cast<size_t>(length), '\0');
    int32_t written = -1;
    EXPECT_EQ(GE_Model_GetExtras(guidBytes, GE_ModelObjectKind_Node, socket.data(), socketLength, text.data(), length,
                                 &written),
              GE_Result_Ok);
    EXPECT_EQ(written, length);
    EXPECT_EQ(text, kSocketExtras);
    char shortBuffer[4] = {};
    EXPECT_EQ(GE_Model_GetExtras(guidBytes, GE_ModelObjectKind_Node, socket.data(), socketLength, shortBuffer,
                                 sizeof(shortBuffer), &written),
              GE_Result_Ok);
    EXPECT_EQ(written, length) << "a short buffer still reports the whole length";
    EXPECT_EQ(std::string_view(shortBuffer, sizeof(shortBuffer)), kSocketExtras.substr(0, sizeof(shortBuffer)));

    length = -1;
    EXPECT_EQ(GE_Model_GetExtras(guidBytes, GE_ModelObjectKind_Mesh, socket.data(), socketLength, nullptr, 0, &length),
              GE_Result_Ok);
    EXPECT_EQ(length, 0) << "an object with no extras reads back empty";
    EXPECT_EQ(GE_Model_GetExtras(guidBytes, GE_ModelObjectKind_Animation + 1u, socket.data(), socketLength, nullptr, 0,
                                 &length),
              GE_Result_InvalidArg);

    assetManager->UnregisterLoadedAsset(modelGuid);
    length = -1;
    EXPECT_EQ(GE_Model_GetExtras(guidBytes, GE_ModelObjectKind_Node, socket.data(), socketLength, nullptr, 0, &length),
              GE_Result_NotFound);
    EXPECT_EQ(length, 0);
    EXPECT_EQ(GE_Model_GetExtras(guidBytes, GE_ModelObjectKind_Node, socket.data(), socketLength, nullptr, 5, &length),
              GE_Result_InvalidArg)
        << "a null buffer with a nonzero length is refused before the model is looked up";
}


// GE_Model_GetExtras answers on any thread, a thread of the caller's own included: the extras are an immutable
// snapshot a reload replaces whole, so a reader never needs the main thread.
TEST(ScriptingAbi, GetExtrasFromAWorkerIsAdmitted)
{
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    ASSERT_TRUE(EngineCore::GetInstance().IsMainThread());
    const GUID modelGuid = GUID::Generate();
    ASSERT_NO_FATAL_FAILURE(RegisterSocketModel(modelGuid));
    uint8 guidBytes[GUID::kSize];
    modelGuid.WriteBytes(guidBytes);
    const std::string_view socket = "Socket";

    GE_Result workerResult = GE_Result_Fail;
    std::string text(kSocketExtras.size(), '\0');
    int32_t workerLength = -1;
    std::thread worker([&] {
        workerResult = GE_Model_GetExtras(guidBytes, GE_ModelObjectKind_Node, socket.data(),
                                          static_cast<uint32_t>(socket.size()), text.data(),
                                          static_cast<int32_t>(text.size()), &workerLength);
    });
    worker.join();
    EXPECT_EQ(workerResult, GE_Result_Ok) << "a read off the main thread is admitted";
    EXPECT_EQ(workerLength, static_cast<int32_t>(kSocketExtras.size()));
    EXPECT_EQ(text, kSocketExtras);
    EngineCore::GetInstance().TryGetAssetManager()->UnregisterLoadedAsset(modelGuid);
}

namespace
{
// The file at `path` by GE_Content_ReadFile's two calls, a size query and a read; `result` is the last call's.
std::string ReadContentFileByAbi(std::string_view path, GE_Result& result)
{
    int32_t length = -1;
    result = GE_Content_ReadFile(path.data(), static_cast<int32_t>(path.size()), nullptr, 0, &length);
    if (result != GE_Result_Ok)
        return std::string();
    std::string bytes(static_cast<std::size_t>(length), '\0');
    result = GE_Content_ReadFile(path.data(), static_cast<int32_t>(path.size()),
                                 reinterpret_cast<uint8_t*>(bytes.data()), length, &length);
    return bytes;
}
} // namespace

// GE_Content_ReadFile, the export of GameContent.ReadFile, reads a file that only the mounted packed file holds, by
// a path under the asset root, under the buffer contract of GE_Model_GetExtras. A missing file is NotFound.
TEST(ScriptingAbi, ContentReadFileReadsAFileOnlyThePackedFileHolds)
{
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    const std::filesystem::path assetRoot = EngineCore::GetInstance().TryGetAssetManager()->GetAssetRoot();
    TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("content-read-file"));
    const std::string packedText = "{\"waves\": [3, 5, 8]}";
    const std::string_view packedPath = "Data/ContentReadFilePackedOnly.json";
    ASSERT_FALSE(std::filesystem::exists(assetRoot / packedPath)) << "the file must exist only in the packed file";
    FileSystem::ScopedShippedContent shipped(temp.Path() / "Content.gepak", assetRoot,
                                             {{std::string(packedPath), {packedText.begin(), packedText.end()}}});

    GE_Result result = GE_Result_Fail;
    EXPECT_EQ(ReadContentFileByAbi(packedPath, result), packedText);
    EXPECT_EQ(result, GE_Result_Ok);

    uint8_t shortBuffer[4] = {};
    int32_t length = -1;
    EXPECT_EQ(GE_Content_ReadFile(packedPath.data(), static_cast<int32_t>(packedPath.size()), shortBuffer, 4, &length),
              GE_Result_Ok);
    EXPECT_EQ(length, static_cast<int32_t>(packedText.size())) << "a short buffer still reports the whole size";
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(shortBuffer), 4), packedText.substr(0, 4));

    EXPECT_EQ(ReadContentFileByAbi("Data/ContentReadFileNoSuchFile.json", result), "");
    EXPECT_EQ(result, GE_Result_NotFound);
}

namespace
{
// The last script error of this thread.
std::string LastScriptError()
{
    char error[2048] = {};
    int32_t length = 0;
    if (GE_GetLastScriptError(error, sizeof(error), &length) != GE_Result_Ok)
        return std::string();
    return std::string(error, static_cast<std::size_t>(std::min<int32_t>(length, sizeof(error))));
}
} // namespace

// GameContent.ReadFile asks the size first and then reads once: the size of a packed file comes from its index with
// no read, so a damaged entry gives its size, and only the read fails, with a last error that names the file.
TEST(ScriptingAbi, ContentReadFileAsksTheSizeWithNoReadAndFailsAFileThatDoesNotRead)
{
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    const std::filesystem::path assetRoot = EngineCore::GetInstance().TryGetAssetManager()->GetAssetRoot();
    TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("content-read-file-damaged"));
    const std::string_view packedPath = "Data/ContentReadFileDamaged.json";
    const std::vector<uint8_t> packedBytes(64 * 1024, 'x');
    const std::filesystem::path archive = temp.Path() / "Content.gepak";
    FileSystem::ScopedShippedContent shipped(archive, assetRoot, {{std::string(packedPath), packedBytes}});
    {
        // Zeros in place of the archive's bytes: its index is read at the mount, and its compressed part no longer
        // decodes.
        const std::string zeros(static_cast<std::size_t>(std::filesystem::file_size(archive)), '\0');
        std::fstream out(archive, std::ios::in | std::ios::out | std::ios::binary);
        out.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
        ASSERT_TRUE(out.good());
    }

    int32_t length = -1;
    EXPECT_EQ(GE_Content_ReadFile(packedPath.data(), static_cast<int32_t>(packedPath.size()), nullptr, 0, &length),
              GE_Result_Ok) << LastScriptError();
    EXPECT_EQ(length, static_cast<int32_t>(packedBytes.size())) << "the size comes from the index";
    std::vector<uint8_t> buffer(packedBytes.size());
    EXPECT_EQ(GE_Content_ReadFile(packedPath.data(), static_cast<int32_t>(packedPath.size()), buffer.data(),
                                  static_cast<int32_t>(buffer.size()), &length),
              GE_Result_Fail);
    EXPECT_NE(LastScriptError().find("ContentReadFileDamaged.json"), std::string::npos) << LastScriptError();
}

namespace
{
// The listing of `path` by GE_Content_ListFolder's two calls, a size query and a copy; `result` is the last call's.
std::string ListContentFolderByAbi(std::string_view path, GE_Result& result)
{
    int32_t length = -1;
    result = GE_Content_ListFolder(path.data(), static_cast<int32_t>(path.size()), nullptr, 0, &length);
    if (result != GE_Result_Ok)
        return std::string();
    std::string text(static_cast<std::size_t>(length), '\0');
    result = GE_Content_ListFolder(path.data(), static_cast<int32_t>(path.size()), text.data(), length, &length);
    return text;
}
} // namespace

// GE_Content_ListFolder, the export of GameContent.ListFolder, lists a folder that only the mounted packed file holds:
// its files, then its folders with a '/' at the end, each name followed by a NUL. A folder that the game does not have
// gives no names.
TEST(ScriptingAbi, ContentListFolderListsAFolderOnlyThePackedFileHolds)
{
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    const std::filesystem::path assetRoot = EngineCore::GetInstance().TryGetAssetManager()->GetAssetRoot();
    TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("content-list-folder"));
    const std::string_view folder = "Data/ContentListFolderPackedOnly";
    ASSERT_FALSE(std::filesystem::exists(assetRoot / folder)) << "the folder must exist only in the packed file";
    FileSystem::ScopedShippedContent shipped(temp.Path() / "Content.gepak", assetRoot,
                                             {{std::string(folder) + "/b.json", {'b'}},
                                              {std::string(folder) + "/A.json", {'a'}},
                                              {std::string(folder) + "/Maps/first.map", {'m'}}});

    GE_Result result = GE_Result_Fail;
    EXPECT_EQ(ListContentFolderByAbi(folder, result), std::string("A.json\0b.json\0Maps/\0", 20));
    EXPECT_EQ(result, GE_Result_Ok);
    EXPECT_EQ(ListContentFolderByAbi(std::string(folder) + "/Maps", result), std::string("first.map\0", 10));
    EXPECT_EQ(result, GE_Result_Ok);
    EXPECT_EQ(ReadContentFileByAbi(std::string(folder) + "/Maps/first.map", result), "m")
        << "a listed name, joined to its folder, reads";
    EXPECT_EQ(ListContentFolderByAbi("Data/ContentListFolderNoSuchFolder", result), "");
    EXPECT_EQ(result, GE_Result_Ok);
    int32_t length = -1;
    EXPECT_EQ(GE_Content_ListFolder(folder.data(), 0, nullptr, 0, &length), GE_Result_InvalidArg);
}

namespace
{
// Removes a folder that a test made under the asset root, also when the test stops early.
struct ScopedAssetFolder
{
    std::filesystem::path Path;
    ~ScopedAssetFolder()
    {
        std::error_code ec;
        std::filesystem::remove_all(Path, ec);
    }
};
} // namespace

// A folder that the disk and the packed file both hold lists a shared name once, in the disk's letter case, and orders
// names with ASCII letter case ignored. A file's path lists as no names. An empty packed file reads as 0 bytes.
TEST(ScriptingAbi, ContentListFolderMergesTheDiskAndThePackedFile)
{
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    const std::filesystem::path assetRoot = EngineCore::GetInstance().TryGetAssetManager()->GetAssetRoot();
    TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("content-list-merged"));
    const std::string folder = "Data/ContentListFolderMerged";
    ASSERT_FALSE(std::filesystem::exists(assetRoot / folder));
    ScopedAssetFolder diskFolder{assetRoot / folder};
    std::filesystem::create_directories(diskFolder.Path);
    std::ofstream(diskFolder.Path / "Shared.json", std::ios::binary) << "disk";
    FileSystem::ScopedShippedContent shipped(temp.Path() / "Content.gepak", assetRoot,
                                             {{folder + "/shared.json", {'p'}},
                                              {folder + "/B.json", {'b'}},
                                              {folder + "/a.json", {'a'}},
                                              {folder + "/empty.json", {}}});

    GE_Result result = GE_Result_Fail;
    EXPECT_EQ(ListContentFolderByAbi(folder, result), std::string("a.json\0B.json\0empty.json\0Shared.json\0", 37));
    EXPECT_EQ(result, GE_Result_Ok);
    EXPECT_EQ(ListContentFolderByAbi(folder + "/a.json", result), "") << "a file's path is no folder";
    EXPECT_EQ(result, GE_Result_Ok);
    EXPECT_EQ(ReadContentFileByAbi(folder + "/empty.json", result), "");
    EXPECT_EQ(result, GE_Result_Ok);
}

// A content path is the asset root, or a package's alias and a colon with one '/' after it or none, then names that
// Windows, macOS and Linux all take; "." names the root as the whole path or right after the colon, and a folder's
// path may end in one '/'. The paths of the first tables read and list, with an alias and without. Each refused path
// is InvalidArg for the read, the size ask and the list, with a last error that names the path and the reason, with
// control characters written as \xNN. A Windows device name is refused, and a name near one is not.
TEST(ScriptingAbi, ContentCallsTakeAPathOfPlainNamesOnly)
{
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("content-paths"));
    FileSystem::ScopedShippedContent shipped(temp.Path() / "Content.gepak", assets->GetAssetRoot(),
                                             {{"Data/ContentPaths/a.json", {'a'}},
                                              {"Data/ContentPaths/.b c..d.json", {'b'}},
                                              {"Data/ContentPaths/\xC3\x89toile/\xC3\xA9.json", {'e'}}});
    std::filesystem::create_directories(temp.Path() / "Package" / "Data");
    std::ofstream(temp.Path() / "Package" / "Data" / "pkg.json", std::ios::binary) << "package";
    AssetSourceDesc source;
    source.Alias = "contentpathtest";
    source.Root = temp.Path() / "Package";
    source.RequiresScan = false;
    ASSERT_TRUE(assets->RegisterSource(source));

    const std::pair<std::string_view, std::string_view> reads[] = {
        {"Data/ContentPaths/a.json", "a"},
        {"Assets/Data/ContentPaths/a.json", "a"},
        {"Data/ContentPaths/.b c..d.json", "b"},
        {"Data/ContentPaths/\xC3\x89toile/\xC3\xA9.json", "e"},
        {"contentpathtest:Data/pkg.json", "package"},
        {"contentpathtest:/Data/pkg.json", "package"}};
    for (const auto& [path, text] : reads)
    {
        GE_Result result = GE_Result_Fail;
        EXPECT_EQ(ReadContentFileByAbi(path, result), text) << path;
        EXPECT_EQ(result, GE_Result_Ok) << path << ": " << LastScriptError();
    }
    const std::string folderNames(".b c..d.json\0a.json\0\xC3\x89toile/\0", 29);
    const std::string packageRootNames("Data/\0", 6);
    const std::pair<std::string_view, std::string_view> lists[] = {
        {"Data/ContentPaths", folderNames},       {"Data/ContentPaths/", folderNames},
        {"contentpathtest:.", packageRootNames}, {"contentpathtest:./", packageRootNames},
        {"contentpathtest:Data/", std::string_view("pkg.json\0", 9)}};
    for (const auto& [path, names] : lists)
    {
        GE_Result result = GE_Result_Fail;
        EXPECT_EQ(ListContentFolderByAbi(path, result), names) << path;
        EXPECT_EQ(result, GE_Result_Ok) << path << ": " << LastScriptError();
    }
    // "Assets" lists the asset root, as "Assets/x" names root/x.
    for (const std::string_view root :
         {std::string_view("."), std::string_view("./"), std::string_view("Assets"), std::string_view("Assets/")})
    {
        GE_Result result = GE_Result_Fail;
        EXPECT_NE(ListContentFolderByAbi(root, result).find(std::string("Data/\0", 6)), std::string::npos) << root;
        EXPECT_EQ(result, GE_Result_Ok) << root << ": " << LastScriptError();
    }
    // Names near a Windows device name are plain names: no file is there, so each reads as NotFound.
    for (const std::string_view plainName : {"Data/Console.json", "Data/COM10.json", "Data/COM.json", "Data/.con",
                                             "Data/a.CON", "Data/LPTX.txt"})
    {
        GE_Result result = GE_Result_Fail;
        EXPECT_EQ(ReadContentFileByAbi(plainName, result), "") << plainName;
        EXPECT_EQ(result, GE_Result_NotFound) << plainName << ": " << LastScriptError();
    }
    // A '/' at the end names a folder: the read and the size ask refuse it, and the list takes it.
    const std::string fileAsFolder = "Data/ContentPaths/a.json/";
    int32_t fileAsFolderLength = -1;
    uint8_t fileAsFolderBytes[4] = {};
    EXPECT_EQ(GE_Content_ReadFile(fileAsFolder.data(), static_cast<int32_t>(fileAsFolder.size()), nullptr, 0,
                                  &fileAsFolderLength),
              GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("ends in '/', which names a folder"), std::string::npos) << LastScriptError();
    EXPECT_EQ(GE_Content_ReadFile(fileAsFolder.data(), static_cast<int32_t>(fileAsFolder.size()), fileAsFolderBytes,
                                  4, &fileAsFolderLength),
              GE_Result_InvalidArg);
    GE_Result listedFileAsFolder = GE_Result_Fail;
    EXPECT_EQ(ListContentFolderByAbi(fileAsFolder, listedFileAsFolder), "") << "a file's path is no folder";
    EXPECT_EQ(listedFileAsFolder, GE_Result_Ok) << LastScriptError();

    constexpr std::string_view kEmpty = "has an empty name";
    constexpr std::string_view kDevice = "which Windows opens as a device";
    constexpr std::string_view kDot = "ends in a dot or a space";
    constexpr std::string_view kCharacter = "which no Windows file name holds";
    constexpr std::string_view kTwoDots = "which starts with '..'";
    constexpr std::string_view kNoAlias = "no package alias";
    const std::string diskFile = PathToUtf8(temp.Path() / "Content.gepak");
    // {path, the path as the last error writes it (empty: as it is), the reason}
    const std::tuple<std::string, std::string, std::string_view> refused[] = {
        {diskFile, "", diskFile.starts_with('/') ? kEmpty : std::string_view("drive letter")},
        {"/Data/ContentPaths/a.json", "", kEmpty},
        {"Data//ContentPaths/a.json", "", kEmpty},
        {"Data/ContentPaths//", "", kEmpty},
        {"\\Data\\ContentPaths\\a.json", "", "separate folders with '/'"},
        {"Data\\ContentPaths\\a.json", "", "separate folders with '/'"},
        {"C:/Data/a.json", "", "drive letter"},
        {"C:", "", "drive letter"},
        {"c:a.json", "", "drive letter"},
        {"../a.json", "", kDot},
        {"./../a.json", "", kDot},
        {"./Data/ContentPaths/a.json", "", kDot},
        {"Data/../../a.json", "", kDot},
        {"Assets/../a.json", "", kDot},
        {"Data/ContentPaths/../ContentPaths/a.json", "", kDot},
        {"Data/.", "", kDot},
        {"Data/ContentPaths/a.json.", "", kDot},
        {"Data/ContentPaths/a.json ", "", kDot},
        {"Data/ContentPaths:colon.json", "", kCharacter},
        {"Data/a:b.json", "", kCharacter},
        {"Data/C:/a.json", "", kCharacter},
        {"Assets/C:../a.json", "", kDot},
        {"Data/a<b.json", "", kCharacter},
        {"Data/a>b.json", "", kCharacter},
        {"Data/a\"b.json", "", kCharacter},
        {"Data/a|b.json", "", kCharacter},
        {"Data/a?b.json", "", kCharacter},
        {"Data/a*b.json", "", kCharacter},
        {"Data/a\tb.json", "Data/a\\x09b.json", kCharacter},
        {"Data/CON", "", kDevice},
        {"Data/con.json", "", kDevice},
        {"Data/Nul .txt", "", kDevice},
        {"PRN/a.json", "", kDevice},
        {"Data/aux.tar.gz", "", kDevice},
        {"Data/COM1.log", "", kDevice},
        {"Data/lpt9", "", kDevice},
        {"Data/CONIN$", "", kDevice},
        {"Data/conout$.json", "", kDevice},
        {"Data/COM\xC2\xB9.txt", "", "COM or LPT with a superscript 1, 2 or 3"},
        {"Data/ContentPaths/a.json/..namedfork/rsrc", "", kTwoDots},
        {"..a.json", "", kTwoDots},
        {" contentpathtest:Data/pkg.json", "", kNoAlias},
        {"contentpathtest :Data/pkg.json", "", kNoAlias},
        {"\tcontentpathtest:Data/pkg.json", "\\x09contentpathtest:Data/pkg.json", kNoAlias},
        {"contentpathtest:Data/NUL.json", "", kDevice},
        {"contentpathtest:/.", "", "write the root as 'contentpathtest:.'"},
        {"contentpathtest:/./", "", "write the root as 'contentpathtest:.'"},
        {std::string("..\0x", 4), "..\\x00x", kCharacter},
        {std::string("Data/ContentPaths/a.json\0", 25), "Data/ContentPaths/a.json\\x00", kCharacter},
        {"contentpathtest:../Data/pkg.json", "", kDot},
        {"contentpathtest:Data/./pkg.json", "", kDot},
        {"contentpathtest:C:../a.json", "", kDot},
        {"contentpathtest:C:/a.json", "", kCharacter},
        {"contentpathtest://server/x/../../a.json", "", kEmpty},
        {"contentpathtest://?/x/../../a.json", "", kEmpty},
        {"contentpathtest:/?" "?/x/../../a.json", "", kCharacter}, // Two literals: "??/" reads as a trigraph.
        {"contentpathtest://s/..", "", kEmpty},
        {"contentpathtest:\\Data\\pkg.json", "", "separate folders with '/'"},
        {"project:", "", "nothing after it"},
        {"project:/", "", "nothing after it"},
        {"a.b:Data/x.json", "", "no package alias"},
        {":Data/x.json", "", "no package alias"}};
    for (const auto& [path, written, reason] : refused)
    {
        const std::string shown = "'" + (written.empty() ? path : written) + "'";
        int32_t length = -1;
        EXPECT_EQ(GE_Content_ReadFile(path.data(), static_cast<int32_t>(path.size()), nullptr, 0, &length),
                  GE_Result_InvalidArg)
            << shown;
        EXPECT_NE(LastScriptError().find(shown), std::string::npos) << LastScriptError();
        EXPECT_NE(LastScriptError().find(reason), std::string::npos) << LastScriptError();
        EXPECT_NE(LastScriptError().find("System.IO"), std::string::npos) << LastScriptError();
        uint8_t bytes[4] = {};
        EXPECT_EQ(GE_Content_ReadFile(path.data(), static_cast<int32_t>(path.size()), bytes, 4, &length),
                  GE_Result_InvalidArg)
            << shown;
        EXPECT_NE(LastScriptError().find(reason), std::string::npos) << LastScriptError();
        EXPECT_EQ(GE_Content_ListFolder(path.data(), static_cast<int32_t>(path.size()), nullptr, 0, &length),
                  GE_Result_InvalidArg)
            << shown;
        EXPECT_NE(LastScriptError().find(shown), std::string::npos) << LastScriptError();
        EXPECT_NE(LastScriptError().find(reason), std::string::npos) << LastScriptError();
        EXPECT_NE(LastScriptError().find("GE_Content_ListFolder"), std::string::npos) << LastScriptError();
    }
    EXPECT_TRUE(assets->BeginUnregisterSource("contentpathtest"));
}

// Each export refuses a null outLen, a pathLength under 1, a null buffer with a bufferLen and a negative bufferLen,
// with a last error that names the argument.
TEST(ScriptingAbi, ContentCallsRefuseBadArguments)
{
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    const std::string_view path = "Data/ContentRefused/a.json";
    int32_t length = -1;
    EXPECT_EQ(GE_Content_ReadFile(path.data(), static_cast<int32_t>(path.size()), nullptr, 0, nullptr),
              GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("outLen"), std::string::npos) << LastScriptError();
    EXPECT_EQ(GE_Content_ReadFile(path.data(), 0, nullptr, 0, &length), GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("pathLength"), std::string::npos) << LastScriptError();
    EXPECT_EQ(GE_Content_ReadFile(path.data(), static_cast<int32_t>(path.size()), nullptr, 4, &length),
              GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("buffer"), std::string::npos) << LastScriptError();
    EXPECT_EQ(GE_Content_ListFolder(path.data(), static_cast<int32_t>(path.size()), nullptr, -1, &length),
              GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("bufferLen"), std::string::npos) << LastScriptError();
}

// A path with a package's alias reads and lists under the package's root, in both spellings of the alias. An alias
// that no package has is InvalidArg with a last error that names it, never a read of the asset root.
TEST(ScriptingAbi, ContentCallsReadAPackagesFileByItsAlias)
{
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    TestUtils::ScopedTempDir package(TestUtils::MakeUniqueTempDirectory("content-alias"));
    std::filesystem::create_directories(package.Path() / "Data");
    std::ofstream(package.Path() / "Data" / "pkg.json", std::ios::binary) << "package";
    AssetSourceDesc source;
    source.Alias = "contentabitest";
    source.Root = package.Path();
    source.RequiresScan = false;
    ASSERT_TRUE(assets->RegisterSource(source));

    GE_Result result = GE_Result_Fail;
    EXPECT_EQ(ReadContentFileByAbi("contentabitest:Data/pkg.json", result), "package");
    EXPECT_EQ(result, GE_Result_Ok);
    EXPECT_EQ(ReadContentFileByAbi("contentabitest:/Data/pkg.json", result), "package");
    EXPECT_EQ(result, GE_Result_Ok);
    EXPECT_EQ(ListContentFolderByAbi("contentabitest:Data", result), std::string("pkg.json\0", 9));
    EXPECT_EQ(result, GE_Result_Ok);
    EXPECT_EQ(ListContentFolderByAbi("contentabitest:.", result), std::string("Data/\0", 6)) << "the package's root";
    EXPECT_EQ(result, GE_Result_Ok);

    for (const std::string_view path : {std::string_view("nosuchpackage:Data/pkg.json"),
                                        std::string_view("nosuchpackage:Data")})
    {
        int32_t length = -1;
        EXPECT_EQ(GE_Content_ReadFile(path.data(), static_cast<int32_t>(path.size()), nullptr, 0, &length),
                  GE_Result_InvalidArg);
        EXPECT_NE(LastScriptError().find("'nosuchpackage'"), std::string::npos) << LastScriptError();
        EXPECT_EQ(GE_Content_ListFolder(path.data(), static_cast<int32_t>(path.size()), nullptr, 0, &length),
                  GE_Result_InvalidArg);
        EXPECT_NE(LastScriptError().find("'nosuchpackage'"), std::string::npos) << LastScriptError();
    }
    EXPECT_TRUE(assets->BeginUnregisterSource("contentabitest"));
}

// A path with a package alias reads and lists on a thread that is not the main thread, as a plain path does.
TEST(ScriptingAbi, ContentCallsReadAnAliasPathOffTheMainThread)
{
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    ASSERT_TRUE(EngineCore::GetInstance().IsMainThread());
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("content-thread"));
    std::filesystem::create_directories(temp.Path() / "Package");
    std::ofstream(temp.Path() / "Package" / "pkg.json", std::ios::binary) << "package";
    FileSystem::ScopedShippedContent shipped(temp.Path() / "Content.gepak", assets->GetAssetRoot(),
                                             {{"Data/ContentThread/a.json", {'a'}}});
    AssetSourceDesc source;
    source.Alias = "contentthreadtest";
    source.Root = temp.Path() / "Package";
    source.RequiresScan = false;
    ASSERT_TRUE(assets->RegisterSource(source));

    GE_Result readResult = GE_Result_Fail;
    GE_Result listResult = GE_Result_Fail;
    GE_Result plainResult = GE_Result_Fail;
    std::string readText;
    std::string listText;
    std::string readError;
    std::string plainText;
    std::thread worker([&] {
        readText = ReadContentFileByAbi("contentthreadtest:pkg.json", readResult);
        readError = LastScriptError();
        listText = ListContentFolderByAbi("contentthreadtest:.", listResult);
        plainText = ReadContentFileByAbi("Data/ContentThread/a.json", plainResult);
    });
    worker.join();
    EXPECT_EQ(readResult, GE_Result_Ok) << readError;
    EXPECT_EQ(readText, "package") << "the worker reads the alias path";
    EXPECT_EQ(listResult, GE_Result_Ok);
    EXPECT_EQ(listText, std::string("pkg.json\0", 9)) << "the worker lists the package's root";
    EXPECT_EQ(plainResult, GE_Result_Ok);
    EXPECT_EQ(plainText, "a") << "a plain path reads off the main thread";
    EXPECT_TRUE(assets->BeginUnregisterSource("contentthreadtest"));
}

// A worker reads two packages' files by their aliases while the main thread mounts and removes the second one
// kCycles times. The first gives its bytes each time; the second gives its bytes or InvalidArg (no such package).
// Under the thread sanitizer, a read of the package list without its lock is reported when the two threads overlap.
TEST(ScriptingAbi, ContentCallsReadAnAliasPathWhileTheMainThreadChangesThePackages)
{
    constexpr int kCycles = 100;
    ASSERT_NO_FATAL_FAILURE(EnsureEngineForModelTests());
    ASSERT_TRUE(EngineCore::GetInstance().IsMainThread());
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("content-thread-churn"));
    std::filesystem::create_directories(temp.Path() / "Stable");
    std::filesystem::create_directories(temp.Path() / "Churn");
    std::ofstream(temp.Path() / "Stable" / "pkg.json", std::ios::binary) << "package";
    std::ofstream(temp.Path() / "Churn" / "churn.json", std::ios::binary) << "churn";
    AssetSourceDesc stable;
    stable.Alias = "contentstabletest";
    stable.Root = temp.Path() / "Stable";
    stable.RequiresScan = false;
    ASSERT_TRUE(assets->RegisterSource(stable));
    AssetSourceDesc churn;
    churn.Alias = "contentchurntest";
    churn.Root = temp.Path() / "Churn";
    churn.RequiresScan = false;
    churn.RegisterFileWatcher = false;

    std::atomic<bool> stop{false};
    std::atomic<bool> firstPassDone{false};
    std::atomic<int> wrongStable{0};
    std::atomic<int> wrongChurn{0};
    std::thread worker([&] {
        do
        {
            GE_Result result = GE_Result_Fail;
            if (ReadContentFileByAbi("contentstabletest:pkg.json", result) != "package" || result != GE_Result_Ok)
                wrongStable.fetch_add(1, std::memory_order_relaxed);
            const std::string churnText = ReadContentFileByAbi("contentchurntest:churn.json", result);
            if (!(result == GE_Result_Ok && churnText == "churn") && result != GE_Result_InvalidArg)
                wrongChurn.fetch_add(1, std::memory_order_relaxed);
            firstPassDone.store(true, std::memory_order_release);
        } while (!stop.load(std::memory_order_acquire));
    });
    while (!firstPassDone.load(std::memory_order_acquire))
        std::this_thread::yield();

    int completedCycles = 0;
    for (int cycle = 0; cycle < kCycles; ++cycle)
    {
        if (!assets->RegisterSource(churn))
            break;
        bool removed = false;
        if (!assets->BeginUnregisterSource("contentchurntest", [&removed](bool ok) { removed = ok; }) || !removed)
            break;
        ++completedCycles;
    }
    stop.store(true, std::memory_order_release);
    worker.join();

    EXPECT_EQ(completedCycles, kCycles);
    EXPECT_EQ(wrongStable.load(), 0) << "a read of the package that stays mounted";
    EXPECT_EQ(wrongChurn.load(), 0) << "a read of the package that the main thread mounts and removes";
    EXPECT_TRUE(assets->BeginUnregisterSource("contentstabletest"));
}

// A process that has run the engine owns it for good. A GE_* export reached after this
// harness's Shutdown() — a managed finalizer, a stale callback — must find no engine, not
// start a second one under the bootstrap's own ApplicationConfig (GE_NATIVE_DIR or a bare
// "Assets", plus a changed working directory).
TEST(ScriptingAbi, ExportAfterHostShutdownDoesNotStartAnotherEngine)
{
	auto& engine = EngineCore::GetInstance();
	if (!engine.IsInitialized()) {
		ApplicationConfig cfg; cfg.AssetDirectory = "Assets";
		ScriptsConfig scriptsConfig{};
		scriptsConfig.enableHotReload = false;
		engine.SetScriptsConfig(scriptsConfig);
		ASSERT_TRUE(engine.Initialize(cfg));
	}
	engine.Shutdown();
	ASSERT_FALSE(engine.IsInitialized());

	// An export that needs the engine must be refused by the bootstrap — GE_Result_Fail, the
	// export's mapping of that refusal; a bootstrapped engine would answer the asset count
	// instead — and the engine must stay down.
	int32_t count = 42;
	EXPECT_EQ(GE_GetAssetCount(&count), GE_Result_Fail);
	// The content calls pass the bootstrap's answer through.
	const std::string_view path = "Data/levels.json";
	EXPECT_EQ(GE_Content_ReadFile(path.data(), static_cast<int32_t>(path.size()), nullptr, 0, &count),
	          GE_Result_NotInitialized);
	EXPECT_EQ(GE_Content_ListFolder(path.data(), static_cast<int32_t>(path.size()), nullptr, 0, &count),
	          GE_Result_NotInitialized);
	EXPECT_FALSE(engine.IsInitialized()) << "the ABI started an engine this process had already shut down";
}
