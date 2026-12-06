// Stub SettingsPanel / shortcut-catalog symbols for EditorTests.
//
// The real SettingsPanel at Apps/Editor/Source/Panels/SettingsPanel.cpp is
// thousands of lines and transitively depends on dropdown/tree/color-picker
// controls we don't want to pull into the test target. Compiled EditorTests
// TUs reach:
//   - SettingsPanel::NotifyActivePipelineChanged (RenderPipelineInspector)
//   - Editor::MatchesCatalogShortcut (SceneViewTransformTool, the Scribe outline's Remove State)
//   - Editor::CatalogShortcutLabel (the Hierarchy's and the folder tree's menu rows, the Scribe hint)
//   - Editor::ShouldSuppressEditorShortcutActions (SceneEditorController)
//   - Editor::ItemResizeGestureBindings, ItemResizeGestureCatalogEntry,
//     ShortcutBindingsSaved and FormatShortcutBinding (ItemSizeSlider's tooltip)
// Catalog lookup needs SettingsStore. The stub catalog matches no key and
// gives no label, which keeps TransformTool tests off the catalog path; a
// test binds one entry with TestStubs::ScopedCatalogShortcut.

#include "SettingsPanelStub.h"

#include "Editor/Shortcuts/EditorShortcuts.h"
#include "Panels/SettingsPanel.h"

#include <cassert>
#include <optional>
#include <utility>

namespace GameEngine
{
    void SettingsPanel::NotifyActivePipelineChanged(const std::string&) {}

    namespace Editor
    {
        namespace
        {
            struct BoundShortcut
            {
                std::string GroupLabel;
                std::string DisplayName;
                int Key = 0;
                int Mods = 0;
                std::string Label;
            };

            // The entry that a live ScopedCatalogShortcut binds; empty with none.
            std::optional<BoundShortcut>& Bound()
            {
                static std::optional<BoundShortcut> bound;
                return bound;
            }

            bool IsBound(const char* groupLabel, const char* displayName)
            {
                const std::optional<BoundShortcut>& bound = Bound();
                return bound && bound->GroupLabel == groupLabel && bound->DisplayName == displayName;
            }
        } // namespace

        TestStubs::ScopedCatalogShortcut::ScopedCatalogShortcut(std::string groupLabel, std::string displayName,
                                                                int key, int mods, std::string label)
        {
            assert(!Bound() && "one ScopedCatalogShortcut lives at a time");
            Bound() = BoundShortcut{std::move(groupLabel), std::move(displayName), key, mods, std::move(label)};
        }

        TestStubs::ScopedCatalogShortcut::~ScopedCatalogShortcut()
        {
            Bound().reset();
        }

        bool MatchesCatalogShortcut(const char* groupLabel, const char* displayName, int key, int mods)
        {
            return IsBound(groupLabel, displayName) && Bound()->Key == key && Bound()->Mods == mods;
        }

        // With no bound entry, menu rows show no key.
        std::string CatalogShortcutLabel(const char* groupLabel, const char* displayName)
        {
            return IsBound(groupLabel, displayName) ? Bound()->Label : std::string();
        }

        bool ShouldSuppressEditorShortcutActions()
        {
            return false;
        }

        // No catalog: Resize Items has no bindings, so the size slider shows its unbound tooltip.
        const ShortcutCatalogEntry& ItemResizeGestureCatalogEntry()
        {
            static const ShortcutCatalogEntry entry{};
            return entry;
        }

        const std::vector<ShortcutBinding>& ItemResizeGestureBindings()
        {
            static const std::vector<ShortcutBinding> none;
            return none;
        }

        Event<const ShortcutCatalogEntry&, const std::vector<ShortcutBinding>&>& ShortcutBindingsSaved()
        {
            static Event<const ShortcutCatalogEntry&, const std::vector<ShortcutBinding>&> saved;
            return saved;
        }

        std::string FormatShortcutBinding(int, int)
        {
            return {};
        }
    } // namespace Editor
}
