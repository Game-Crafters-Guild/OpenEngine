#pragma once

// A mounted HUD document on a PUBLISHED gameplay host, laid out and rendered so the pointer
// can actually hit its elements. Same shape as GameUIHostTests' session-click arm, which is
// the shape the scripting ABI's live path has.

#include "GameUIHostTestAccess.h"
#include "UIRgTestHarness.h"

#include "Engine/GameUI/GameUIHost.h"
#include "Engine/GameUI/GameplayUI.h"
#include "Rendering/Core/Device.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

// JobSystem types must precede the ECS Query/World templates (Query.h uses
// JobSystem::TaskHandle), mirroring GameUIHost.cpp's own include ordering.
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "ECS/ECS.h"
#include "ECS/World.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/WorldTemplateImplementations.inl"
#include "Assets/AssetManager.h"
#include "FileSystem/FileReadQueue.h"
#include "Components/UI/UIDocument.h"
#include "AssetCore/AssetEvents.h" // AssetEvent/AssetEventType for the hot-reload drive
#include "AssetCore/GUID.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <system_error>

namespace GameEngine::UITesting
{

inline std::filesystem::path WriteUxml(const std::filesystem::path& dir, const char* name, const char* xml)
{
    std::filesystem::create_directories(dir);
    const auto path = dir / name;
    std::ofstream f(path);
    f << xml;
    return path;
}

struct HudFixture
{
    HudFixture(Rendering::IDevice* dev, const char* dirName, const char* uxmlBody)
        : Root(std::filesystem::temp_directory_path() / dirName)
        , Pool(2)
        , Rg(dev)
    {
        std::error_code ec;
        std::filesystem::remove_all(Root, ec);
        if (!Assets.Initialize(Root, &ReadQueue))
            return;

        // Root classes land on the per-entity container (the layout root merges into it),
        // so size the HUD through a class, not the root's id.
        UxmlPath = WriteUxml(Root, "hud.uxml", uxmlBody);
        CssPath = Root / "hud.css";
        {
            std::ofstream f(CssPath);
            f << ".hud-root { position: relative; width: 200px; height: 200px; }\n"
                 ".btn { position: absolute; left: 40px; top: 40px; width: 80px; height: 40px; }\n";
        }
        auto& reg = Assets.GetRegistry();
        if (!reg.RegisterAsset(UxmlPath) || !reg.RegisterAsset(CssPath))
            return;
        LayoutGuid = reg.GetAssetGUID(UxmlPath);
        StyleGuid = reg.GetAssetGUID(CssPath);
        if (LayoutGuid.IsNull() || StyleGuid.IsNull())
            return;
        Assets.LoadAssetAsync(LayoutGuid, AssetLoadPriority::Normal).get();
        Assets.LoadAssetAsync(StyleGuid, AssetLoadPriority::Normal).get();

        Host = std::make_unique<GameUIHost>(dev, &Assets, &Pool);
        GameUI::SetHost(Host.get());

        World = std::make_unique<ECS::World>(&Pool);
        Components::UIDocument doc;
        doc.Layout.Set(LayoutGuid);
        doc.Style.Set(StyleGuid);
        Entity = World->Create<Components::UIDocument>(doc).GetHandle().Bits();
        World->ProcessCommands();
        Sync();
        Ok = true;
    }

    ~HudFixture() { GameUI::SetHost(nullptr); }
    HudFixture(const HudFixture&) = delete;
    HudFixture& operator=(const HudFixture&) = delete;

    void Sync()
    {
        GameUIHostTestAccess::SyncFromWorld(*Host, *World);
        Pump();
    }

    void Pump()
    {
        GameUIHostTestAccess::Update(*Host, 0.0f, 200, 200);
        DriveUiRender(*Host->GetUIManager(), Rg);
    }

    // Rewrite the .uxml and drive the reload through the asset event dispatcher, exactly as
    // a designer's save does. Host Update pumps UIHotReload; no SyncFromWorld runs.
    void HotReload(const char* uxmlBody)
    {
        {
            std::ofstream f(UxmlPath);
            f << uxmlBody;
        }
        Assets.GetEventDispatcher().DispatchEvent(
            AssetEvent(AssetEventType::AssetModified, LayoutGuid, AssetType::UILayout, UxmlPath));
        Pump();
    }

    void Pointer(float x, float y, bool down)
    {
        GameUIHostTestAccess::SetPointer(*Host, x, y, down);
        GameUIHostTestAccess::Update(*Host, 0.0f, 200, 200);
    }

    // Press and release at one point — a click when that point is inside the button.
    void ClickAt(float x, float y)
    {
        Pointer(x, y, true);
        Pointer(x, y, false);
    }

    UIElement* Find(StringId id) { return Host->GetUIManager()->GetRootElement()->FindById(id); }
    UIElement* Resolve(uint64_t instanceId) { return Host->GetUIManager()->FindElementByInstanceId(instanceId); }

    // Button geometry from the fixture stylesheet: 80x40 at (40,40).
    static constexpr float kInsideX = 80.0f;
    static constexpr float kInsideY = 60.0f;
    static constexpr float kOutsideX = 10.0f;
    static constexpr float kOutsideY = 10.0f;

    bool Ok = false;
    std::filesystem::path Root;
    std::filesystem::path UxmlPath;
    std::filesystem::path CssPath;
    ::JobSystem::WorkStealingThreadPool Pool;
    FileSystem::FileReadQueue ReadQueue{Pool};
    AssetManager Assets;
    UiRgHarness Rg;
    GUID LayoutGuid;
    GUID StyleGuid;
    std::unique_ptr<GameUIHost> Host;
    std::unique_ptr<ECS::World> World;
    uint64_t Entity = 0;
};

} // namespace GameEngine::UITesting
