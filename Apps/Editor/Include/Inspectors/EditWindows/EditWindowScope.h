#pragma once

#include "InspectorRegistry.h" // ColorPickerCallbacks

#include <functional>
#include <memory>
#include <vector>

namespace GameEngine
{
namespace Editor
{

/// Closes the windows opened under it, such as color pickers. An opener whose window callbacks
/// capture state that is torn down while a window can still be open (a settings
/// page and its rows) owns a scope, sets ColorPickerCallbacks::scope when it
/// opens a picker, and calls CloseAll when that state goes. Destroying the scope
/// closes its windows too. A window closed this way calls none of its callbacks.
class EditWindowScope
{
  public:
    EditWindowScope() = default;
    /// `isTargetThere` says whether the windows still have the object that they write into. When it is
    /// gone, no callback runs, also before CloseAll.
    explicit EditWindowScope(std::function<bool()> isTargetThere);
    ~EditWindowScope();
    EditWindowScope(const EditWindowScope&) = delete;
    EditWindowScope& operator=(const EditWindowScope&) = delete;

    void CloseAll();

    /// True until the next CloseAll, the scope's destruction or the end of the target. A callback that a
    /// window leaves in a queue asks it before it writes.
    std::function<bool()> OpenCheck() const;

    /// Called by the presenter that opens the picker: callbacks that run only
    /// while OpenCheck is true.
    ColorPickerCallbacks Bind(ColorPickerCallbacks callbacks) const;
    /// Called by the presenter that opens the picker: closes that picker. It
    /// must do nothing when the picker has already closed.
    void AddCloseAction(std::function<void()> close);

  private:
    struct Generation
    {
        std::function<bool()> IsTargetThere; // absent for an owner that calls CloseAll in time
    };

    void RunCloseActions();

    // Replaced on every CloseAll, so callbacks bound before it hold an expired
    // reference and do nothing.
    std::shared_ptr<Generation> m_Generation = std::make_shared<Generation>();
    std::vector<std::function<void()>> m_CloseActions;
};

} // namespace Editor
} // namespace GameEngine
