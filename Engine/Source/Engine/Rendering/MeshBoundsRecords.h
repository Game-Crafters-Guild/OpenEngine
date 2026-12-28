#pragma once

#include "AssetCore/GUID.h"
#include "Assets/RecordedMeshBounds.h"
#include "JobSystem/TaskHandle.h"

#include <memory>
#include <vector>

namespace GameEngine::Engine::Renderer
{

// The boxes of one model's meshes; none when the model has no record.
struct ModelMeshBounds
{
    GUID Model;
    std::vector<RecordedMeshBounds> Meshes;
};

// Reads the recorded mesh boxes of models that wait for their file, and records those of models that registered. One
// job at a time does all the reads and writes that wait, because a write can hold the database for milliseconds.
class MeshBoundsRecords
{
  public:
    MeshBoundsRecords() = default;
    // Waits for the job, which uses the asset manager's registry.
    ~MeshBoundsRecords();
    MeshBoundsRecords(const MeshBoundsRecords&) = delete;
    MeshBoundsRecords& operator=(const MeshBoundsRecords&) = delete;

    void Read(const GUID& model) { m_ToRead.push_back(model); }
    // Whether Poll still owes the boxes of a model asked for.
    bool IsReading() const;
    void Record(ModelMeshBounds bounds) { m_ToWrite.push_back(std::move(bounds)); }

    // Starts the job when work waits and none runs.
    void Start();
    // Once per step: returns what a job that ended has read, one entry for each model asked for, and starts the next.
    std::vector<ModelMeshBounds> Poll();

  private:
    struct Work;

    std::vector<GUID> m_ToRead;
    std::vector<ModelMeshBounds> m_ToWrite;
    std::shared_ptr<Work> m_Running;
    JobSystem::TaskHandle m_Job;
};

} // namespace GameEngine::Engine::Renderer
