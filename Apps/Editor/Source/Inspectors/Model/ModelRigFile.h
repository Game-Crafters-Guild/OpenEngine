#pragma once

#include <filesystem>
#include <functional>

namespace GameEngine
{
class AssetManager;
namespace Animation { class HumanoidRig; }
} // namespace GameEngine

namespace GameEngine::Editor
{

class UndoRedoService;

/// What the Model Inspector's Rig tab does with a model's edited rig file: the file that the model's key
/// assets.model.humanoidRig names. A model without the key uses its automatic rig.
struct ModelRigFile
{
    enum class State
    {
        Automatic,         // The key is not set.
        Edited,            // The key names a rig file that the project holds.
        EditedFileMissing, // The key names a rig file that the project does not hold.
    };

    /// Runs after each write of the key, also after its undo and redo, with the model's path at that time.
    using KeyWritten = std::function<void(const std::filesystem::path&)>;

    static State Describe(AssetManager& assets, const std::filesystem::path& modelPath);

    /// The model's edited rig file. With no key, saves `currentRig` to `newFile`, which must not exist, and sets
    /// the key to it as one step of `undo`; an undo keeps the file. Empty, with one error and no new file, on a
    /// failure.
    static std::filesystem::path StartEditing(UndoRedoService* undo, AssetManager& assets,
                                              const std::filesystem::path& modelPath,
                                              const Animation::HumanoidRig* currentRig,
                                              const std::filesystem::path& newFile, KeyWritten written);

    /// Clears the key as one step of `undo` (null: no undo step), so that the model's next load works out its
    /// automatic rig. The rig file stays.
    static void UseAutomaticRig(UndoRedoService* undo, AssetManager& assets, const std::filesystem::path& modelPath,
                                KeyWritten written);
};

} // namespace GameEngine::Editor
