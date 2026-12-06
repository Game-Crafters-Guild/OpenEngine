#pragma once

// The bake of a build's far forms before the build starts (designs/rendering/far-representation.md, 3f). Loads, surface
// parses and keys run on the job system; the far form service drives the stages from its tick, one step a frame.

#include "Assets/AssetManager.h"
#include "Engine/Build/FarFormExport.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "JobSystem/TaskHandle.h"
#include "Types/Types.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>

namespace GameEngine
{
namespace Engine::Renderer
{
class RenderServices;
}

namespace Editor
{

class FarRepresentationBakeService;
struct FarBuildSceneRead;

/// The jobs of a cancelled FarBuildBake that may still run, with the read that its read job fills. The surface parse
/// jobs read only their own copied inputs.
struct FarBuildRunningJobs
{
    Vector<JobSystem::TaskHandle> Tasks;
    std::shared_ptr<FarBuildSceneRead> Read;

    bool IsDone() const;
};

class FarBuildBake
{
  public:
    /// Starts the read of `scenes` (paths under the project's Assets folder) and of the Always prefabs of the source
    /// `shipSource` by the rule files under `shipRuleRoot`, as the export reads them. Such a prefab that no read
    /// document places counts as one placement (3h).
    FarBuildBake(FarRepresentationBakeService& bake, Engine::Renderer::RenderServices& services, AssetManager& assets,
                 Vector<std::string> scenes, std::string shipSource, std::filesystem::path shipRuleRoot);
    /// Cancels the read, waits for the jobs that Cancel did not hand over, and releases the far forms that the build
    /// asked for.
    ~FarBuildBake();
    FarBuildBake(const FarBuildBake&) = delete;
    FarBuildBake& operator=(const FarBuildBake&) = delete;

    /// Frame thread: cancels the read and hands over the jobs that still run, so the bake ends with no wait. The
    /// owner keeps them until each is done, and waits for them only at shutdown.
    FarBuildRunningJobs Cancel();

    /// Frame thread, once per frame before the bake service declares its frame; waits on nothing. It loads, counts one
    /// read scene, or keys the far forms (AskForBuild), and bakes one only when a placement can get far: below its
    /// switch size in the LOD reference view from a corner of its scene's entity box (an Always prefab always can).
    void Update();

    /// True when every far form of the build baked, failed, or cannot get far.
    bool IsDone() const { return m_Stage == Stage::Done; }

    /// The far forms of the build, each with its current file or the reason its bake failed; whole once IsDone.
    const Vector<FarFormBuildInput>& FarForms() const { return m_FarForms; }

    /// What the preparation does now, for the build's status line.
    std::string Progress() const;

  private:
    enum class Stage : uint8
    {
        Reading,
        LoadingModels,
        Counting,
        LoadingMaterials,
        Baking,
        Done,
    };
    using Clock = std::chrono::steady_clock;
    // One asset that the build loads off the frame thread: its load, then the job that parses its surfaces, then its
    // registration on the frame thread.
    struct AssetLoad
    {
        enum class Step : uint8
        {
            Loading,
            Parsing,
            Ended,
        };
        GUID Guid;
        AssetFuture Future;
        bool IsModel = false;
        Step Now = Step::Loading;
        SharedPtr<Asset> Loaded;
        JobSystem::TaskHandle Parse;
        // The load or the registration failed.
        bool Failed = false;
    };
    // The bake of one far form of m_FarForms: its reach (FarCombinationCount::Reach), whether it is asked, sent and
    // settled, and until when the bake may run.
    struct Pending
    {
        float Reach = 0.0f;
        bool Asked = false;
        bool Sent = false;
        bool Settled = false;
        Clock::time_point BakeEndsBy;
    };

    // Picks the documents to count: the read scenes, and each Always prefab that no read document places. Starts the
    // load of each model with its switch on that the documents place.
    void StartModelLoads();
    // Adds to `models` the models with their switch on that `document` places, and to `placedPrefabs` the prefabs that
    // it places; counts `document`.
    void ReadPlacements(const Scene::SceneDocument& document, Vector<GUID>& models, Vector<GUID>& placedPrefabs);
    // Starts the load of each material of the admitted far forms that the material registry does not hold.
    void StartMaterialLoads();
    // Advances every load one step; true when each has ended.
    bool AdvanceLoads();
    void AdvanceLoad(AssetLoad& load);
    // Counts the placements of one read scene.
    void CountScene(const Scene::SceneDocument& document);
    // The admitted combinations of the counted models whose switch is on, as far forms to bake, and a failed far form
    // for each placed model that did not load.
    void AdmitFarForms();
    // Asks for the key of far form `index`, then for its bake when one of its placements can get far, or follows it;
    // true when it baked, failed or cannot get far.
    bool AdvanceBake(std::size_t index);

    FarRepresentationBakeService& m_Bake;
    Engine::Renderer::RenderServices& m_Services;
    AssetManager& m_Assets;
    Stage m_Stage = Stage::Reading;
    std::shared_ptr<FarBuildSceneRead> m_Read;
    JobSystem::TaskHandle m_ReadTask;
    Vector<AssetLoad> m_Loads;
    // The read scenes and the Always prefabs that no read scene places, in m_Read.
    Vector<const Scene::SceneDocument*> m_CountedDocuments;
    std::size_t m_NextScene = 0;
    Vector<Engine::Renderer::FarCombinationCount> m_Counts;
    Vector<FarFormBuildInput> m_FarForms;
    Vector<Pending> m_Pending;
    std::size_t m_Settled = 0;
};

} // namespace Editor
} // namespace GameEngine
