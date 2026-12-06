#pragma once

#include "ECS/ModuleRegistration.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace GameEngine
{
class UIElement;

namespace Editor
{
class EditorModuleRegistries;

// Which settings-tree root a registered category hangs under. Only the roots
// the current registrants need; extend on contact.
enum class SettingsCategoryGroup : uint32_t
{
    UserSettings,
    ProjectSettings,
    // Renders inline on the Version Control page itself, above the provider
    // list — no tree child of its own. For settings that are provider-neutral
    // rather than owned by one integration, and therefore apply to all of them.
    VersionControl,
    // Renders inline on the UI > Appearance page, after the hand-built rows —
    // no tree child of its own.
    UIAppearance,
    // Tree child of the hardcoded UI page, composed with Appearance / Font /
    // Trees / … rather than replacing them. Unlike UIAppearance, these get
    // their own settings-tree row.
    UI,
    // Renders inline on the Scene View page, after the hand-built rows — no
    // tree child of its own.
    SceneView,
};

// One settings row, declared as data. Exactly one control alternative is
// active; the SettingsPanel renders it with the same row builders (label
// column, tooltip, double-click-to-reset, undo, preference persistence) used
// by the built-in categories.
struct SettingsFieldDescriptor
{
    std::string Label;          // row label, e.g. "Keep Universal Search Open"
    std::string Tooltip;        // full wording when Label is shortened; optional
    std::string SearchKeywords; // extra lowercase keywords for panel + palette search

    // Optional group break above this row: SectionHeader names the group, SectionDescription
    // explains it in an info card. Leave both empty on a page that is one flat list.
    std::string SectionHeader;
    std::string SectionDescription;
    // Optional. The row and its section break are hidden while this returns
    // false. Polled after layout, so a condition that changes while the page
    // stays open (another row's choice, a panel becoming the active tab) takes effect.
    std::function<bool()> IsVisible;

    // Editor preferences key ("onlineAssets.polyHaven"). When set, the panel
    // loads the initial value from Preferences.json and persists every change
    // (Editor::OpenEditorPreferences). Leave empty when the owning settings
    // singleton persists itself — then Get() supplies the initial value.
    std::string PrefKey;

    struct ToggleField
    {
        bool DefaultValue = false;
        std::function<bool()> Get;     // optional when PrefKey is set
        // Change callback. Also fired once with the initial value when the row
        // is built, so enable/disable reactions apply on page open.
        //
        // That build-time call passes Get()'s own value back, so a Set that
        // persists MUST return without writing when the value it is handed
        // already matches what is stored: opening a page is not an edit, and a
        // write there rewrites the user's project file behind their back.
        std::function<void(bool)> Set;
    };
    struct SliderField
    {
        float DefaultValue = 0.0f;
        // The row seeds itself from Get() clamped to [MinValue, MaxValue], so
        // this range must admit every value the backing store accepts. A
        // narrower widget shows a value the file does not hold, and Set then
        // persists that clamp over the user's setting.
        float MinValue = 0.0f;
        float MaxValue = 1.0f;
        float Step = 0.0f;
        std::function<float()> Get;
        // Fired once at build time with Get()'s own value; see ToggleField::Set
        // for the obligation that puts on a Set that persists.
        std::function<void(float)> Set;
        // Optional. Fired while the handle is dragged, and Set fires on
        // release. Leave empty to fire Set while dragging too.
        std::function<void(float)> Preview;
    };
    struct DropdownField
    {
        struct Option
        {
            std::string Value; // what Get returns and Set is handed
            std::string Label; // what the row shows; Value when empty
        };

        std::vector<std::string> Options; // labels double as stored values
        // Options that are not known until the page opens (asset lists), or
        // whose stored value differs from what the row shows. Wins over
        // Options, and is re-read every time the page is built.
        std::function<std::vector<Option>()> OptionsProvider;
        std::string DefaultValue;
        std::function<std::string()> Get;
        std::function<void(const std::string&)> Set;
    };
    struct ColorField
    {
        uint32_t DefaultArgb = 0xFF000000u;
        std::function<uint32_t()> Get;
        std::function<void(uint32_t)> Set;
    };
    // Toggle that enables a look, with a color swatch on the same row (info-card
    // background / outline). SetColor may be invoked for live preview while the
    // picker is open; SetEnabled follows the ToggleField build-time contract.
    struct ToggleColorField
    {
        bool DefaultEnabled = true;
        uint32_t DefaultArgb = 0xFF000000u;
        std::function<bool()> GetEnabled;
        std::function<void(bool)> SetEnabled;
        std::function<uint32_t()> GetColor;
        // persist=false is live picker preview / cancel restore; true commits.
        std::function<void(uint32_t /*argb*/, bool /*persist*/)> SetColor;
    };
    struct StringField
    {
        std::string DefaultValue;
        std::function<std::string()> Get; // optional when PrefKey is set
        // Fired on Enter and on focus-out with a changed value, never at build
        // time — unlike the toggle and slider rows, a text row has nothing to
        // react to on open.
        std::function<void(const std::string&)> Set;
        // Optional. Returns why a value is refused, or an empty string when it
        // is accepted. The row shows the message under itself while the user
        // types a refused value; a refused commit never reaches Set, and the
        // field goes back to the stored value with the message still shown
        // until an accepted value is typed or the stored value comes back.
        std::function<std::string(const std::string&)> Validate;
        // Optional. Shown faint in the field while its value is empty: what an
        // empty value stands for ("Default").
        std::string Placeholder;
    };
    // A filesystem path: a StringField plus a Browse button that opens the
    // native picker for Kind and writes the chosen path back through Set.
    struct PathField
    {
        enum class Kind : uint8_t
        {
            Directory,
            File,
        };

        Kind PathKind = Kind::Directory;
        std::string DefaultValue;
        std::function<std::string()> Get; // optional when PrefKey is set
        std::function<void(const std::string&)> Set;
    };
    // A row that performs an action instead of holding a value, so it has no
    // Get/Set and no PrefKey.
    struct ButtonField
    {
        std::string ButtonText;
        std::function<void()> OnClick;
    };
    // Escape hatch for a row the declarative controls cannot express: drop
    // targets, editable lists, anything owning its own layout and persistence.
    // The panel hosts what CreateRow returns and touches nothing inside it.
    struct CustomField
    {
        std::function<std::unique_ptr<UIElement>()> CreateRow;
    };

    std::variant<ToggleField, SliderField, DropdownField, ColorField, ToggleColorField,
                 StringField, PathField, ButtonField, CustomField>
        Control = ToggleField{};
};

// What a system or package registers to add a category page to the Settings
// panel: a tree node under Group, a content page built from Fields, and
// search entries for the panel and the universal-search palette.
struct SettingsCategoryDescriptor
{
    // Stable id and replace-forward key, e.g. "tooltips", "onlineAssets".
    // Convention: matches the PrefKey prefix of the category's fields.
    std::string CategoryId;
    std::string Title;       // tree label + content header, e.g. "Tooltips"
    SettingsCategoryGroup Group = SettingsCategoryGroup::UserSettings;
    // CategoryId of a registered category to nest under. Empty means the page
    // sits directly under Group's root. Registration order does not matter: a
    // child that names a parent nobody has registered yet falls back to the
    // group root, and moves under the parent as soon as it appears.
    std::string ParentCategoryId;
    std::string Description; // optional info card at the end of the page
    // Keeps that card on screen when explanatory cards are globally
    // hidden. For the page that owns the switch, or a page whose note is its
    // only content; leave false everywhere else.
    bool DescriptionAlwaysVisible = false;
    std::string TreeRowClass; // optional Settings tree icon/style class
    std::string SearchKeywords; // extra lowercase keywords for category-level search

    std::vector<SettingsFieldDescriptor> Fields;
    // Optional custom page for settings that need richer UI than declarative rows.
    // When present, the SettingsPanel hosts the returned element directly.
    std::function<std::unique_ptr<UIElement>()> CreateContent;
    // Invoked on a working copy each time the SettingsPanel builds the page so
    // live lists (node type colors) can refresh after late registry Ensure.
    std::function<void(SettingsCategoryDescriptor&)> PrepareFields;
};

// Registration is main-thread only (module loads + editor startup), matching
// the other editor registries. Module lifetime is loud no-unload: a module
// rebuild re-registers under the same CategoryId and the NEW descriptor wins
// in place (replace-forward), so snapshot indices — which the SettingsPanel
// maps to tree ids — stay stable for the whole session.
class EditorSettingsRegistry
{
  public:
    static EditorSettingsRegistry& Get();

    void RegisterCategory(SettingsCategoryDescriptor descriptor);

    // Descriptors in registration order (replace-forward preserves position).
    std::vector<SettingsCategoryDescriptor> Snapshot() const;
    bool TryGet(std::string_view categoryId, SettingsCategoryDescriptor& outDescriptor) const;

    // Fired on every registration. Setting the observer replays existing
    // registrations so attach order never matters (the SettingsPanel is
    // constructed before package modules load at project open).
    using RegistrationObserver = std::function<void(const SettingsCategoryDescriptor&)>;
    void SetRegistrationObserver(RegistrationObserver observer);

    // Opens the Settings panel at the registered category `categoryId`, as a notice's
    // "Set up..." action does. Does nothing until the editor sets its opener.
    void ShowCategory(std::string_view categoryId) const;

    // C12 editor-kind unload-refusal diagnostics: append a description of every
    // category attributed to `moduleId` (field closures are module code and pin
    // its images mapped).
    void AppendModulePins(std::string_view moduleId, std::vector<std::string>& outPins) const;

  private:
    friend class EditorModuleRegistries;

    EditorSettingsRegistry() = default;

    /// Drops every settings category stamped with `{moduleId, generation}` before an aborted
    /// module image is unmapped.
    std::size_t PurgeModuleRegistrations(std::string_view moduleId, std::uint64_t generation);

    struct Entry
    {
        SettingsCategoryDescriptor Descriptor;
        ECS::ModuleRegistrationStamp Module;
    };

    std::vector<Entry> m_Categories; // registration order
    RegistrationObserver m_Observer;
};

} // namespace Editor
} // namespace GameEngine
