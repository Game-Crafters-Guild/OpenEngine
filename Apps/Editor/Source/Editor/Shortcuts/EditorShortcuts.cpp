#include "Editor/Shortcuts/EditorShortcuts.h"

#include "EditorInputActions.h"
#include "Editor/Settings/SettingsStore.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Platform/Capabilities.h"
#include "Platform/KeyStroke.h"
#include "SceneView/SceneViewport/SceneViewCameraGesture.h"
#include "UI/Interaction/ItemResizeGesture.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine::Editor
{
namespace
{
std::string KeyCodeDisplayName(int keyCode)
{
    using namespace Input;
    // The code of a letter, a digit or a sign is its ASCII code.
    if (keyCode > kKeyCode_Space && keyCode <= kKeyCode_GraveAccent)
        return std::string(1, static_cast<char>(keyCode));
    if (keyCode >= kKeyCode_NumPad0 && keyCode <= kKeyCode_NumPad9)
        return "Num " + std::to_string(keyCode - kKeyCode_NumPad0);
    switch (keyCode)
    {
        case kKeyCode_Space:      return "Space";
        case kKeyCode_Enter:      return "Enter";
        case kKeyCode_Escape:     return "Esc";
        case kKeyCode_Tab:        return "Tab";
        case kKeyCode_Backspace:  return "Backspace";
        case kKeyCode_Delete:     return "Del";
        case kKeyCode_Insert:     return "Insert";
        case kKeyCode_Home:       return "Home";
        case kKeyCode_End:        return "End";
        case kKeyCode_PageUp:     return "PageUp";
        case kKeyCode_PageDown:   return "PageDown";
        case kKeyCode_Left:       return "Left";
        case kKeyCode_Right:      return "Right";
        case kKeyCode_Up:         return "Up";
        case kKeyCode_Down:       return "Down";
        case kKeyCode_F1:         return "F1";
        case kKeyCode_F2:         return "F2";
        case kKeyCode_F3:         return "F3";
        case kKeyCode_F4:         return "F4";
        case kKeyCode_F5:         return "F5";
        case kKeyCode_F6:         return "F6";
        case kKeyCode_F7:         return "F7";
        case kKeyCode_F8:         return "F8";
        case kKeyCode_F9:         return "F9";
        case kKeyCode_F10:        return "F10";
        case kKeyCode_F11:        return "F11";
        case kKeyCode_F12:        return "F12";
        case kKeyCode_NumPadDecimal:  return "Num .";
        case kKeyCode_NumPadDivide:   return "Num /";
        case kKeyCode_NumPadMultiply: return "Num *";
        case kKeyCode_NumPadSubtract: return "Num -";
        case kKeyCode_NumPadAdd:      return "Num +";
        case kKeyCode_NumPadEnter:    return "Num Enter";
        case kKeyCode_LeftShift:
        case kKeyCode_RightShift:   return "Shift";
        case kKeyCode_LeftControl:
        case kKeyCode_RightControl: return "Ctrl";
        case kKeyCode_LeftAlt:
        case kKeyCode_RightAlt:     return "Alt";
        case kKeyCode_LeftSuper:
        case kKeyCode_RightSuper:
#ifdef __APPLE__
            return "Cmd";
#else
            return "Super";
#endif
        // Display-only sentinel for mouse-wheel bindings in the Shortcuts catalog.
        case kShortcutKeyMouseScroll: return "Scroll";
        default: break;
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "Key%d", keyCode);
    return buf;
}

std::string ShortcutStoreKey(const ShortcutCatalogEntry& entry)
{
    // InputSystem-backed entries key by context+action. Hardcoded / panel-
    // consumed entries (context and action both 0) must key by group+name or
    // they would all share one preferences slot.
    if (entry.context != 0 || entry.action != 0)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "shortcuts.%016llx.%016llx",
                 static_cast<unsigned long long>(entry.context),
                 static_cast<unsigned long long>(entry.action));
        return buf;
    }
    char buf[160];
    snprintf(buf, sizeof(buf), "shortcuts.manual.%s.%s",
             entry.groupLabel ? entry.groupLabel : "",
             entry.displayName ? entry.displayName : "");
    return buf;
}

std::atomic<int> g_ShortcutCaptureArmed{0};
std::atomic<bool> g_ShortcutCaptureConsumedKey{false};

// The bindings of each catalog entry.
using CatalogBindings = std::vector<std::vector<ShortcutBinding>>;

CatalogBindings LoadCatalogBindings(const SettingsStore& store)
{
    const auto& catalog = GetShortcutCatalog();
    CatalogBindings bindings;
    bindings.reserve(catalog.size());
    for (const auto& entry : catalog)
        bindings.push_back(LoadShortcutBindings(store, entry));
    return bindings;
}

// Kept so per-event lookups (key handlers, scroll) do not read Preferences.json. Main thread only, like the UI event
// dispatch that asks. SaveShortcutBindings fills it from its store; an edit by another editor process counts from this
// process's next save or start.
std::optional<CatalogBindings> g_CachedBindings;

const CatalogBindings& CachedCatalogBindings()
{
    if (!g_CachedBindings)
    {
        auto store = OpenEditorPreferences();
        store.Load(nullptr);
        g_CachedBindings = LoadCatalogBindings(store);
    }
    return *g_CachedBindings;
}

bool IsDefaultShortcut(const ShortcutCatalogEntry& entry, const ShortcutBinding& binding)
{
    const std::vector<ShortcutBinding> defaults = DefaultShortcutBindings(entry);
    return std::find(defaults.begin(), defaults.end(), binding) != defaults.end();
}

// Keeps the first of equal bindings, in the order of the slots.
void RemoveRepeatedBindings(std::vector<ShortcutBinding>& bindings)
{
    auto kept = bindings.begin();
    for (const ShortcutBinding& binding : bindings)
    {
        if (std::find(bindings.begin(), kept, binding) == kept)
            *kept++ = binding;
    }
    bindings.erase(kept, bindings.end());
}

constexpr const char* kItemResizeGroupLabel = "View Navigation";
constexpr const char* kItemResizeDisplayName = "Resize Items";

size_t ItemResizeGestureCatalogIndex()
{
    static const size_t index = []
    {
        const auto& catalog = GetShortcutCatalog();
        for (size_t i = 0; i < catalog.size(); ++i)
        {
            if (std::strcmp(catalog[i].groupLabel, kItemResizeGroupLabel) == 0 &&
                std::strcmp(catalog[i].displayName, kItemResizeDisplayName) == 0)
                return i;
        }
        assert(false && "the shortcut catalog has no Resize Items entry");
        return size_t{0};
    }();
    return index;
}
} // namespace

bool IsModifierKey(int keyCode)
{
    using namespace Input;
    return keyCode == kKeyCode_LeftShift || keyCode == kKeyCode_RightShift ||
           keyCode == kKeyCode_LeftControl || keyCode == kKeyCode_RightControl ||
           keyCode == kKeyCode_LeftAlt || keyCode == kKeyCode_RightAlt ||
           keyCode == kKeyCode_LeftSuper || keyCode == kKeyCode_RightSuper;
}

int CountShortcutModifiers(int mods)
{
    int count = 0;
    if (mods & Input::kModControl) ++count;
    if (mods & Input::kModAlt)     ++count;
    if (mods & Input::kModShift)   ++count;
    if (mods & Input::kModSuper)   ++count;
    return count;
}

std::string FormatShortcutBinding(int keyCode, int mods)
{
    if (keyCode == 0)
        return "Unbound";
    std::string out;
    auto add = [&](const char* s)
    {
        if (!out.empty()) out += "+";
        out += s;
    };
    if (mods & Input::kModControl) add("Ctrl");
    if (mods & Input::kModAlt)     add("Alt");
    if (mods & Input::kModShift)   add("Shift");
    if (mods & Input::kModSuper)
    {
#ifdef __APPLE__
        add("Cmd");
#else
        add("Super");
#endif
    }
    if (!out.empty()) out += "+";
    // The code is what Input::ShortcutKey gives for these modifiers: the printed key or a place.
    out += ShortcutKeyName(keyCode, Input::IsPrimaryShortcutModifier(mods) ? Platform::PrintedKeyText(keyCode)
                                                                           : Platform::PrintedText(keyCode));
    return out;
}

std::string ShortcutKeyName(int keyCode, std::string_view printed)
{
    if (printed.empty())
        return KeyCodeDisplayName(keyCode);
    // An umlaut or a sign shows as it is, and a letter as its capital, which is what stands on the key.
    std::string name(printed);
    if (name.size() == 1 && name.front() >= 'a' && name.front() <= 'z')
        name.front() = static_cast<char>(name.front() - 'a' + 'A');
    return name;
}

const std::vector<ShortcutCatalogEntry>& GetShortcutCatalog()
{
    using namespace EditorInput;
    using namespace Input;
    // A build-time __APPLE__ check gives the wrong answer on wasm, where one
    // binary reaches every host OS: Platform::PrimaryShortcutModifierIsCommand
    // asks the browser at runtime there, and falls back to the same __APPLE__
    // check natively, where the binary IS the OS it is compiled for.
    const bool isApple = Platform::PrimaryShortcutModifierIsCommand();
    const int kDefaultPrimaryShortcutModifier = isApple ? kModSuper : kModControl;
    const int kAlternatePrimaryShortcutModifier = isApple ? kModControl : kModSuper;
    // Finder renames on Return, so the Assets panel and the Hierarchy do too.
    // F2 stays the cross-platform binding; elsewhere Return keeps its open
    // behavior, which is what Explorer and the Linux file managers do.
    const int kRenameAlternateKey = isApple ? kKeyCode_Enter : 0;
    static const std::vector<ShortcutCatalogEntry> kCatalog = {
        // --- Global (editable; consumed via MatchesCatalogShortcut / InputSystem) ---
        {"Global", "Save Scene",         kEditorGlobalContext, kEditorSaveScene,      kKeyCode_S,      kDefaultPrimaryShortcutModifier, false,
                                         kKeyCode_S,      kAlternatePrimaryShortcutModifier},
        {"Global", "Save Scene As",      kEditorGlobalContext, kEditorSaveSceneAs,    kKeyCode_S,      kDefaultPrimaryShortcutModifier | kModShift, false,
                                         kKeyCode_S,      kAlternatePrimaryShortcutModifier | kModShift},
        {"Global", "Universal Search",   kEditorGlobalContext, kEditorUniversalSearch, kKeyCode_K,     kUniversalSearchDefaultMods, false},
        {"Global", "Toggle Play Mode",   kEditorGlobalContext, kEditorTogglePlayMode, kKeyCode_P,      kModControl, false,
                                         kKeyCode_P,      kModSuper},
        {"Global", "Discard Play Review", kEditorGlobalContext, kEditorDiscardPlayReview, kKeyCode_Escape, 0,        false},
        {"Global", "Toggle Gizmos",      kEditorGlobalContext, kEditorToggleGizmos,   kKeyCode_G,      0,           false},
        {"Global", "Frame Selection",    kEditorGlobalContext, kEditorFrameSelection, kKeyCode_F,      0,           false},
        {"Global", "Frame All",          kEditorGlobalContext, kEditorFrameAll,       kKeyCode_F,      kModAlt,     false},
        {"Global", "Toggle Fullscreen",  kEditorGlobalContext, kEditorToggleWindowFullscreen, kKeyCode_F, kModControl, false,
                                         kKeyCode_F,      kModSuper},
        {"Global", "Undo",               0, 0, kKeyCode_Z, kDefaultPrimaryShortcutModifier, false,
                                         kKeyCode_Z,      kAlternatePrimaryShortcutModifier},
        {"Global", "Redo",               0, 0, kKeyCode_Z, kDefaultPrimaryShortcutModifier | kModShift, false,
                                         kKeyCode_Z,      kAlternatePrimaryShortcutModifier | kModShift},
        {"Global", "Redo (alt)",         0, 0, kKeyCode_Y, kDefaultPrimaryShortcutModifier, false,
                                         kKeyCode_Y,      kAlternatePrimaryShortcutModifier},
        {"Global", "Close Tab",          0, 0, kKeyCode_W, kDefaultPrimaryShortcutModifier, false,
                                         kKeyCode_W,      kAlternatePrimaryShortcutModifier},
        {"Global", "CSS Inspector",      0, 0, kKeyCode_I, kModControl, false},

        // --- Diagnostics (editable; consumed by Editor::DiagnosticShortcuts) ---
#if GE_ENABLE_CPU_PROFILING
        {"Diagnostics", "CPU Profiler",     kEditorGlobalContext, kEditorCpuProfiler,    kKeyCode_F2, 0,         false},
        {"Diagnostics", "CPU Profiler Off", kEditorGlobalContext, kEditorCpuProfilerOff, kKeyCode_F2, kModShift, false},
#endif
        {"Diagnostics", "UI Demo",          kEditorGlobalContext, kEditorShowUIDemo,     kKeyCode_F3, 0,         false},

        // --- Scene View ---------------------------------------------------
        {"Scene View", "Move Forward",   kSceneViewContext, kSceneViewMoveForward,  kKeyCode_W, 0, false},
        {"Scene View", "Move Backward",  kSceneViewContext, kSceneViewMoveBackward, kKeyCode_S, 0, false},
        {"Scene View", "Move Left",      kSceneViewContext, kSceneViewMoveLeft,     kKeyCode_A, 0, false},
        {"Scene View", "Move Right",     kSceneViewContext, kSceneViewMoveRight,    kKeyCode_D, 0, false},
        {"Scene View", "Move Faster",    kSceneViewContext, kSceneViewMoveFaster,   kKeyCode_LeftShift, 0, false},
        {"Scene View", "Delete Entity",  0, 0, kKeyCode_Delete, 0, false},
        {"Scene View", "Duplicate",      0, 0, kKeyCode_D, kDefaultPrimaryShortcutModifier, false,
                                         kKeyCode_D,      kAlternatePrimaryShortcutModifier},
        {"Scene View", "Pan Hold (2D)",  0, 0, kKeyCode_Space,  0, false},
        // Read only: SceneViewport's camera keys. The active tool sees a key first (the Terrain Brush takes [ and ]).
        {"Scene View", "Previous Camera View", 0, 0, SceneViewCameraGesture::kPreviousViewKey, 0, true},
        {"Scene View", "Next Camera View",     0, 0, SceneViewCameraGesture::kNextViewKey,     0, true},
        {kItemResizeGroupLabel, kItemResizeDisplayName, 0, 0, kShortcutKeyMouseScroll, kDefaultPrimaryShortcutModifier, false,
                                         kShortcutKeyMouseScroll, kAlternatePrimaryShortcutModifier, true},

        // --- Transform Tool (viewport QWER + extras) ----------------------
        {"Transform Tool", "Select Mode",        0, 0, kKeyCode_Q, 0, false},
        {"Transform Tool", "Translate Mode",     0, 0, kKeyCode_W, 0, false},
        {"Transform Tool", "Rotate Mode",        0, 0, kKeyCode_E, 0, false},
        {"Transform Tool", "Scale Mode",         0, 0, kKeyCode_R, 0, false},
        {"Transform Tool", "Toggle World/Local", 0, 0, kKeyCode_X, 0, false},

        // --- Terrain Brush (read only: TerrainBrushSettings' keys, while the brush is the active tool)
        {"Terrain Brush", "Raise",          0, 0, kKeyCode_1,            0, true},
        {"Terrain Brush", "Lower",          0, 0, kKeyCode_2,            0, true},
        {"Terrain Brush", "Paint",          0, 0, kKeyCode_3,            0, true},
        {"Terrain Brush", "Smaller Radius", 0, 0, kKeyCode_LeftBracket,  0, true},
        {"Terrain Brush", "Larger Radius",  0, 0, kKeyCode_RightBracket, 0, true},
        {"Terrain Brush", "Weaker",         0, 0, kKeyCode_Minus,        0, true},
        {"Terrain Brush", "Stronger",       0, 0, kKeyCode_Equal,        0, true},

        // --- Hierarchy Panel (hardcoded) ----------------------------------
        {"Hierarchy", "Duplicate", 0, 0, kKeyCode_D,      kDefaultPrimaryShortcutModifier, false,
                                         kKeyCode_D,      kAlternatePrimaryShortcutModifier},
        {"Hierarchy", "Delete",    0, 0, kKeyCode_Delete, 0, false},
        {"Hierarchy", "Rename",    0, 0, kKeyCode_F2,     0, false,
                                   kRenameAlternateKey, 0},
        {"Hierarchy", "Create Prefab", 0, 0, kKeyCode_P, kDefaultPrimaryShortcutModifier | kModShift, false,
                                       kKeyCode_P, kAlternatePrimaryShortcutModifier | kModShift},

        // --- Scribe Panel (hardcoded; consumed by ScribePanel while its outline has the focus)
        {"Scribe", "Remove State", 0, 0, kKeyCode_Delete, 0, false},

        // --- Assets Panel (hardcoded) -------------------------------------
        {"Assets", "Toggle Preview", 0, 0, kKeyCode_F, kModShift, false},
        {"Assets", "Rename",         0, 0, kKeyCode_F2, 0, false,
                                     kRenameAlternateKey, 0},

        // --- Asset Preview (editable wheel bindings; consumed by AssetViewPanel)
        {"Asset Preview", "Dolly In/Out",      0, 0, kShortcutKeyMouseScroll, 0,           false},
        {"Asset Preview", "Cycle Animation",   0, 0, kShortcutKeyMouseScroll, kModControl, false},

        // --- Script Editor (hardcoded; consumed by ScriptEditorPanel) -----
        {"Script Editor", "Save", 0, 0, kKeyCode_S, kDefaultPrimaryShortcutModifier, false,
                                   kKeyCode_S, kAlternatePrimaryShortcutModifier},

        // --- Animation Window (hardcoded) ---------------------------------
        {"Animation", "Save Clip",        0, 0, kKeyCode_S,      kDefaultPrimaryShortcutModifier | kModShift, false,
                                         kKeyCode_S,      kAlternatePrimaryShortcutModifier | kModShift},
        {"Animation", "Play/Pause",       0, 0, kKeyCode_Space,  0, false},
        {"Animation", "Frame Selected",   0, 0, kKeyCode_F,      0, false},
        {"Animation", "Frame All",        0, 0, kKeyCode_A,      0, false},
        {"Animation", "Previous Frame",   0, 0, kKeyCode_Left,   0, false},
        {"Animation", "Next Frame",       0, 0, kKeyCode_Right,  0, false},
        {"Animation", "Add Marker",       0, 0, kKeyCode_M,      0, false},
        {"Animation", "Insert Key",       0, 0, kKeyCode_I,      0, false},
        {"Animation", "Duplicate",        0, 0, kKeyCode_D,      0, false},
        {"Animation", "Delete Selected",  0, 0, kKeyCode_Delete, 0, false},

        // --- Node Graph (hardcoded) ---------------------------------------
        {"Node Graph", "Delete Nodes", 0, 0, kKeyCode_Delete, 0, false},
        {"Node Graph", "Copy Nodes",   0, 0, kKeyCode_C,      kDefaultPrimaryShortcutModifier, false,
                                         kKeyCode_C,      kAlternatePrimaryShortcutModifier},
        {"Node Graph", "Paste Nodes",  0, 0, kKeyCode_V,      kDefaultPrimaryShortcutModifier, false,
                                         kKeyCode_V,      kAlternatePrimaryShortcutModifier},
    };
    return kCatalog;
}

std::vector<ShortcutBinding> DefaultShortcutBindings(const ShortcutCatalogEntry& entry)
{
    std::vector<ShortcutBinding> out;
    if (entry.defaultKey != 0)
        out.push_back({entry.defaultKey, entry.defaultMods});
    if (entry.defaultKey2 != 0)
        out.push_back({entry.defaultKey2, entry.defaultMods2});
    return out;
}

std::vector<ShortcutBinding> LoadShortcutBindings(const SettingsStore& store,
                                              const ShortcutCatalogEntry& entry)
{
    std::vector<ShortcutBinding> out;
    const std::string key = ShortcutStoreKey(entry);
    const auto& j = store.Json();
    auto it = j.find(key);
    if (it == j.end())
        return DefaultShortcutBindings(entry);
    auto readOne = [&entry](const nlohmann::json& obj, ShortcutBinding& c) -> bool
    {
        if (!obj.is_object())
            return false;
        auto k = obj.find("key");
        auto m = obj.find("mods");
        if (k == obj.end() || !k->is_number_integer())
            return false;
        c.key = k->get<int>();
        c.mods = (m != obj.end() && m->is_number_integer()) ? m->get<int>() : 0;
        if (entry.scrollRequiresModifier &&
            c.key == kShortcutKeyMouseScroll && (c.mods & Input::kModShortcutMask) == 0)
            return false;
        return true;
    };
    if (it->is_array())
    {
        if (it->empty())
            return out;
        for (const auto& el : *it)
        {
            ShortcutBinding c;
            if (readOne(el, c))
                out.push_back(c);
        }
    }
    else if (it->is_object())
    {
        ShortcutBinding c;
        if (readOne(*it, c))
            out.push_back(c);
    }
    if (out.empty())
        return DefaultShortcutBindings(entry);
    return out;
}

void SaveShortcutBindings(SettingsStore& store,
                        const ShortcutCatalogEntry& entry,
                        const std::vector<ShortcutBinding>& bindings)
{
    const std::string key = ShortcutStoreKey(entry);
    if (bindings == DefaultShortcutBindings(entry))
    {
        store.Remove(key);
    }
    else
    {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& c : bindings)
        {
            nlohmann::json v;
            v["key"] = c.key;
            v["mods"] = c.mods;
            arr.push_back(std::move(v));
        }
        store.SetJson(key, arr);
    }
    // The caller writes the file later, so the lookups take the bindings from the store.
    g_CachedBindings = LoadCatalogBindings(store);
    ShortcutBindingsSaved().Invoke(entry, LoadShortcutBindings(store, entry));
}

std::vector<ShortcutBinding> WithShortcutInSlot(std::vector<ShortcutBinding> bindings, size_t slot,
                                                const ShortcutBinding& wanted)
{
    if (slot < bindings.size())
        bindings[slot] = wanted;
    else
        bindings.push_back(wanted);
    RemoveRepeatedBindings(bindings);
    return bindings;
}

void TakeShortcut(SettingsStore& store, const ShortcutCatalogEntry& taker, size_t slot, const ShortcutBinding& wanted,
                  std::span<const ShortcutCatalogEntry* const> givers, const std::optional<ShortcutBinding>& inReturn)
{
    for (const ShortcutCatalogEntry* giver : givers)
    {
        std::vector<ShortcutBinding> left = LoadShortcutBindings(store, *giver);
        if (inReturn)
            std::replace(left.begin(), left.end(), wanted, *inReturn);
        else
            std::erase(left, wanted);
        RemoveRepeatedBindings(left);
        SaveShortcutBindings(store, *giver, left);
    }
    SaveShortcutBindings(store, taker, WithShortcutInSlot(LoadShortcutBindings(store, taker), slot, wanted));
}

Event<const ShortcutCatalogEntry&, const std::vector<ShortcutBinding>&>& ShortcutBindingsSaved()
{
    static Event<const ShortcutCatalogEntry&, const std::vector<ShortcutBinding>&> saved;
    return saved;
}

void ApplyShortcutBindings(Input::InputSystem& input,
                         const ShortcutCatalogEntry& entry,
                         const std::vector<ShortcutBinding>& bindings)
{
    if (entry.context == 0 && entry.action == 0)
        return; // Panel-consumed / not yet wired through InputSystem.

    input.ClearBindings(entry.context, entry.action);
    for (const auto& c : bindings)
    {
        if (c.key == 0 || c.key == kShortcutKeyMouseScroll)
            continue;
        Input::ActionBinding b{};
        b.device = Input::DeviceType::Keyboard;
        b.code = c.key;
        b.scale = 1.0f;
        b.requiredMods = static_cast<Input::ModifierFlags>(c.mods);
        b.forbiddenMods = Input::kShortcutModifiers & ~b.requiredMods;
        input.BindKey(entry.context, entry.action, b);
    }
}

std::vector<const ShortcutCatalogEntry*> FindShortcutConflicts(const ShortcutCatalogEntry& self, int key, int mods)
{
    std::vector<const ShortcutCatalogEntry*> conflicts;
    if (key == 0)
        return conflicts;
    const ShortcutBinding wanted{key, mods};
    const bool isOwnDefault = IsDefaultShortcut(self, wanted);
    const auto& catalog = GetShortcutCatalog();
    const auto& cached = CachedCatalogBindings();
    for (size_t i = 0; i < catalog.size(); ++i)
    {
        const auto& e = catalog[i];
        if (&e == &self)
            continue;
        if (key == kShortcutKeyMouseScroll && std::strcmp(e.groupLabel, self.groupLabel) != 0)
            continue;
        if (isOwnDefault && IsDefaultShortcut(e, wanted))
            continue;
        if (e.readOnly)
        {
            if ((e.defaultKey == key && e.defaultMods == mods) ||
                (e.defaultKey2 == key && e.defaultKey2 != 0 && e.defaultMods2 == mods))
                conflicts.push_back(&e);
            continue;
        }
        if (std::find(cached[i].begin(), cached[i].end(), wanted) != cached[i].end())
            conflicts.push_back(&e);
    }
    return conflicts;
}

std::string NameShortcutActions(std::span<const ShortcutCatalogEntry* const> entries)
{
    std::string names;
    for (const ShortcutCatalogEntry* entry : entries)
    {
        if (!names.empty())
            names += "\n";
        names += std::string("\"") + entry->displayName + "\" in " + entry->groupLabel;
    }
    return names;
}

void ApplyShortcutOverridesFromPreferences(Input::InputSystem& input)
{
    UI::SetItemResizeGestureMatcher(&MatchesItemResizeGesture);
    auto store = OpenEditorPreferences();
    std::string err;
    store.Load(&err);
    for (const auto& entry : GetShortcutCatalog())
    {
        if (entry.readOnly)
            continue;
        const auto bindings = LoadShortcutBindings(store, entry);
        if (bindings == DefaultShortcutBindings(entry))
            continue; // defaults already registered during RegisterAction
        ApplyShortcutBindings(input, entry, bindings);
    }
}

namespace
{
bool AssetPreviewScrollMatchesNamedBinding(const char* displayName, int mods)
{
    const int normalizedMods = mods & Input::kModShortcutMask;
    const auto& catalog = GetShortcutCatalog();
    const auto& cached = CachedCatalogBindings();
    for (size_t i = 0; i < catalog.size(); ++i)
    {
        const auto& entry = catalog[i];
        if (std::strcmp(entry.groupLabel, "Asset Preview") != 0)
            continue;
        if (std::strcmp(entry.displayName, displayName) != 0)
            continue;
        for (const auto& binding : cached[i])
        {
            if (binding.key == kShortcutKeyMouseScroll &&
                (binding.mods & Input::kModShortcutMask) == normalizedMods)
                return true;
        }
        return false;
    }
    return false;
}
} // namespace

bool AssetPreviewScrollMatchesDolly(int mods)
{
    return AssetPreviewScrollMatchesNamedBinding("Dolly In/Out", mods);
}

bool AssetPreviewScrollMatchesCycleAnimation(int mods)
{
    return AssetPreviewScrollMatchesNamedBinding("Cycle Animation", mods);
}

bool MatchesCatalogShortcut(const char* groupLabel, const char* displayName,
                            int key, int mods)
{
    if (!groupLabel || !displayName || key == 0)
        return false;
    if (ShouldSuppressEditorShortcutActions())
        return false;

    const int normalizedMods = mods & Input::kModShortcutMask;
    const auto& catalog = GetShortcutCatalog();
    const auto& cached = CachedCatalogBindings();
    for (size_t i = 0; i < catalog.size(); ++i)
    {
        const auto& entry = catalog[i];
        if (std::strcmp(entry.groupLabel, groupLabel) != 0)
            continue;
        if (std::strcmp(entry.displayName, displayName) != 0)
            continue;
        for (const auto& binding : cached[i])
        {
            if (binding.key == key &&
                (binding.mods & Input::kModShortcutMask) == normalizedMods)
                return true;
        }
        return false;
    }
    return false;
}

std::string CatalogShortcutLabel(const char* groupLabel, const char* displayName)
{
    if (!groupLabel || !displayName)
        return {};
    const auto& catalog = GetShortcutCatalog();
    const auto& cached = CachedCatalogBindings();
    for (size_t i = 0; i < catalog.size(); ++i)
    {
        if (std::strcmp(catalog[i].groupLabel, groupLabel) != 0 ||
            std::strcmp(catalog[i].displayName, displayName) != 0)
            continue;
        if (cached[i].empty())
            return {};
        return FormatShortcutBinding(cached[i].front().key, cached[i].front().mods);
    }
    return {};
}

bool MatchesItemResizeGesture(int mods)
{
    return MatchesCatalogShortcut(kItemResizeGroupLabel, kItemResizeDisplayName,
                                  kShortcutKeyMouseScroll, mods);
}

const ShortcutCatalogEntry& ItemResizeGestureCatalogEntry()
{
    return GetShortcutCatalog()[ItemResizeGestureCatalogIndex()];
}

const std::vector<ShortcutBinding>& ItemResizeGestureBindings()
{
    return CachedCatalogBindings()[ItemResizeGestureCatalogIndex()];
}

bool MatchesCatalogShortcutKeyOnly(const char* groupLabel, const char* displayName, int key)
{
    if (!groupLabel || !displayName || key == 0)
        return false;

    const auto& catalog = GetShortcutCatalog();
    const auto& cached = CachedCatalogBindings();
    for (size_t i = 0; i < catalog.size(); ++i)
    {
        const auto& entry = catalog[i];
        if (std::strcmp(entry.groupLabel, groupLabel) != 0)
            continue;
        if (std::strcmp(entry.displayName, displayName) != 0)
            continue;
        for (const auto& binding : cached[i])
        {
            if (binding.key == key)
                return true;
        }
        return false;
    }
    return false;
}

void SetShortcutCaptureActive(bool active)
{
    if (active)
        g_ShortcutCaptureArmed.fetch_add(1);
    else
    {
        int prev = g_ShortcutCaptureArmed.load();
        while (prev > 0 &&
               !g_ShortcutCaptureArmed.compare_exchange_weak(prev, prev - 1))
        {
        }
    }
}

void NoteShortcutCaptureConsumedKey()
{
    g_ShortcutCaptureConsumedKey.store(true);
}

bool ShouldSuppressEditorShortcutActions()
{
    return g_ShortcutCaptureArmed.load() > 0 || g_ShortcutCaptureConsumedKey.load();
}

void ClearShortcutCaptureConsumedKey()
{
    g_ShortcutCaptureConsumedKey.store(false);
}

bool AllowShortcutActionsThisFrame()
{
    const bool suppress = ShouldSuppressEditorShortcutActions();
    ClearShortcutCaptureConsumedKey();
    return !suppress;
}
} // namespace GameEngine::Editor
