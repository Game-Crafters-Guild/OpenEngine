#include "MeshBoundsRecords.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"

#include <string>
#include <utility>

namespace GameEngine::Engine::Renderer
{

struct MeshBoundsRecords::Work
{
    std::vector<ModelMeshBounds> Reads;
    std::vector<ModelMeshBounds> Writes;

    void Run(AssetRegistry& registry)
    {
        for (const ModelMeshBounds& model : Writes)
            (void)registry.SetDerivedValue(model.Model, kMeshBoundsDerivedKey, EncodeMeshBounds(model.Meshes));
        std::string text;
        std::size_t missing = 0;
        for (ModelMeshBounds& model : Reads)
        {
            if (registry.TryGetDerivedValue(model.Model, kMeshBoundsDerivedKey, text))
                model.Meshes = DecodeMeshBounds(text);
            missing += model.Meshes.empty();
        }
        if (missing != 0)
            Logger::Log::Info("Mesh bounds: {} of {} models that load now have no recorded size, so a ray tests a 1 m "
                              "box for each of their entities until it is bound. The bind records the size.",
                              missing, Reads.size());
    }
};

MeshBoundsRecords::~MeshBoundsRecords()
{
    m_Job.Wait();
}

bool MeshBoundsRecords::IsReading() const
{
    return !m_ToRead.empty() || (m_Running && !m_Running->Reads.empty());
}

void MeshBoundsRecords::Start()
{
    EngineCore& engine = EngineCore::GetInstance();
    AssetManager* assets = engine.TryGetAssetManager();
    if (m_Running || !assets || (m_ToRead.empty() && m_ToWrite.empty()))
        return;
    m_Running = std::make_shared<Work>();
    for (const GUID& model : m_ToRead)
        m_Running->Reads.push_back({model, {}});
    m_ToRead.clear();
    m_Running->Writes = std::exchange(m_ToWrite, {});
    m_Job = engine.GetJobSystem().Submit([work = m_Running, &registry = assets->GetRegistry()]
                                         { work->Run(registry); });
}

std::vector<ModelMeshBounds> MeshBoundsRecords::Poll()
{
    std::vector<ModelMeshBounds> read;
    if (m_Running)
    {
        if (!m_Job.IsDone())
            return read;
        read = std::move(m_Running->Reads);
        m_Running.reset();
        m_Job = {};
    }
    Start();
    return read;
}

} // namespace GameEngine::Engine::Renderer
