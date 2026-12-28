#pragma once

#include "ECS/ECS.h"
#include "Events/Event.h"
#include "Terrain/TerrainBrush/TerrainBrushSettings.h"
#include "UI/Controls/Dropdown.h"
#include "UI/UIElement.h"
#include "UI/ViewOverlay/ViewOverlayForms.h"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
class Button;
class FloatField;
class Label;
} // namespace GameEngine

namespace GameEngine::Editor
{

/// The Terrain Brush's bar over the Scene View, which changes the TerrainBrushSettings the brush keys change. Its
/// target list ("Into") says which modifier the next stroke writes: Auto, a pinned modifier, or a new one. Its forms
/// wrap to kMaxLines and drop "Into", the mode keys and the captions; its narrowest forms show the state as one line
/// ("Paint, Dirt, 8 m, 100 %") and drop the size, the material and the strength, then read "Brush".
class TerrainBrushBar final : public UIElement, public ViewOverlayForms
{
public:
    /// The most lines a form may take.
    static constexpr int kMaxLines = 3;

    /// A hand modifier the target list offers: the zone a pick pins, its name in the Hierarchy, and the name of its
    /// terrain when that is not the terrain under the brush (empty on the terrain under the brush).
    struct Modifier
    {
        ECS::EntityHandle Zone;
        std::string Name;
        std::string Terrain;
        bool operator==(const Modifier&) const = default;
    };

    TerrainBrushBar();

    /// Shows the bar for `settings`, which its controls then change; null hides the bar. The bar
    /// never owns the settings, and the caller binds null before they go away.
    void Bind(SceneTools::TerrainBrushSettings* settings);

    /// Shows the bound settings without changing them, and where the next stroke goes: `surface` is what it writes;
    /// on a hand zone `target` is the zone the next stroke writes, named `targetName`, both empty when it makes a new
    /// one; `materialName` names the material a Paint stroke paints. A pin that is not `target` reads as outside
    /// its area, or names its terrain when that is another terrain. On a planet the target list is off and reads
    /// "Planet", and Paint is disabled. On a subscene it reads "Nothing here". Cheap when nothing changed.
    void Refresh(SceneTools::TerrainStrokeSurface surface, ECS::EntityHandle target, std::string_view targetName,
                 std::string_view materialName);

    /// The modifiers the target list offers between Auto and New, in the Hierarchy's order, from the handle run
    /// `run`, which a pick pins with the modifier. Cheap when they are as they were.
    void SetModifiers(std::span<const Modifier> modifiers, ECS::EntityHandleRun run);

    /// The materials Paint can paint, as the terrain's material roles; the chosen one is the brush's
    /// paint layer.
    void SetMaterials(const std::vector<Dropdown::Option>& options);

    int GetFormCount() const override;
    void ShowForm(int form) override;
    int GetFormParts(int form) const override;
    bool CanLeaveColumn(int form) const override;
    void SetRegionWidth(float width) override;
    bool FitsWidth(float width) const override;
    uint64_t GetContentVersion() const override { return m_ContentVersion; }

    /// Sizes a bar form on more than one line to its widest line, so no empty plate covers the view.
    void OnPostLayout() override;

private:
    // The inputs of the state line, so it is built only when one of them changes.
    struct StateInputs
    {
        int Mode = -1;
        float Radius = 0.0f;
        float Strength = 0.0f;
        int Form = -1;

        bool operator==(const StateInputs&) const = default;
    };

    // Writes the tooltips with a key, and lets the next Refresh write those that depend on the brush.
    void ShowKeys();
    void ShowMode();
    void ShowModeNames();
    void ShowStrength();
    // Writes the state line's text and tooltip when the state changed.
    void ShowState();
    void ShowSurface(SceneTools::TerrainStrokeSurface surface);
    // Writes the target list's header, tooltip and the row it marks when the target changed.
    void ShowTarget(SceneTools::TerrainStrokeSurface surface, ECS::EntityHandle target, std::string_view targetName,
                    std::string_view materialName);
    // Builds the target list's rows for modifiers named `kindName` ("Hand Paint (Dirt)") when they changed.
    void ShowTargetRows(const std::string& kindName);
    // The row of the target list for the pinned zone, or -1 when no listed zone is pinned.
    int PinnedRow() const;
    // Writes the header from its parts at the list's width: a name too long for it loses letters before its number,
    // so "Hand Paint (Dirt) (2)" keeps "(2)". Runs again when the list's width or the label's padding changes.
    void FitHeader();
    // The target list's state classes on its header label: pinned (the pin mark) and armed (New picked).
    void ShowHeaderState(bool pinned, bool armed);
    void SelectMode(int modeIndex);
    void StepRadius(int steps);
    void StepStrength(int steps);
    void CommitRadius(float meters);
    void CommitStrength(float shown);
    void ChooseMaterial(const std::string& value);
    // A pick in the target list: Auto ends the pin and New; a modifier pins it.
    void ChooseTarget();
    // The target list's New row: the next stroke makes a new modifier.
    void RequestNewModifier(const std::string& value);

    SceneTools::TerrainBrushSettings* m_Settings = nullptr;
    UIElement* m_Plate = nullptr;
    std::vector<Button*> m_ModeButtons;
    Button* m_Smaller = nullptr;
    Button* m_Larger = nullptr;
    Button* m_Weaker = nullptr;
    Button* m_Stronger = nullptr;
    FloatField* m_Size = nullptr;
    Label* m_StrengthCaption = nullptr;
    FloatField* m_Strength = nullptr;
    Label* m_StrengthUnit = nullptr;
    UIElement* m_MaterialGroup = nullptr;
    Dropdown* m_Material = nullptr;
    Dropdown* m_Target = nullptr;
    Label* m_IntoCaption = nullptr;
    Label* m_State = nullptr; // the state forms' one line
    std::array<Label*, 3> m_Captions{}; // Radius, Strength or Opacity, Material
    // What the controls show, so Refresh writes only what changed.
    int m_ShownMode = -1;
    int m_ShownSurface = -1;
    std::string m_ShownTarget;
    std::string m_ShownMaterial;
    bool m_ShownPending = false;
    ECS::EntityHandle m_ShownPin{};
    ECS::EntityHandle m_ShownTargetZone{};
    bool m_ShownTargetValid = false;
    // The header in three parts, and the list width it was fitted to: "Auto: " + the name + " (outside its area)"
    // or " on " + its terrain.
    std::string m_HeaderPrefix;
    std::string m_HeaderName;
    std::string m_HeaderSuffix;
    float m_HeaderFitWidth = -1.0f;
    float m_HeaderFitInset = -1.0f;
    // The target list's modifiers and their handle run, the kind name its rows were built for, and the row it marks.
    std::vector<Modifier> m_Modifiers;
    ECS::EntityHandleRun m_ModifierRun;
    std::string m_ListedKind;
    bool m_TargetRowsValid = false;
    int m_TargetRow = 0;
    // True while the bar sets the target list's rows, whose rebuild selects a row: the bar's own change, not a pick.
    bool m_ListingTargets = false;
    StateInputs m_StateInputs;
    std::string m_StateMaterial;
    // The width of the region the host lays the bar out in, and the region and the content version at which the plate
    // was sized to its widest line; a new region or new content lets the plate take its full width again.
    float m_RegionWidth = 0.0f;
    float m_FittedRegion = -1.0f;
    uint64_t m_FittedContentVersion = 0;
    int m_Form = 0;
    uint64_t m_ContentVersion = 0;
    EventSubscription m_KeyboardLayoutChanged;
};

} // namespace GameEngine::Editor
