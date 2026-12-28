#include "Physics/PhysicsWorld.h"

#include "Physics/Backend/IPhysicsBackend.h"
#include "Physics/Backend/JoltPhysicsBackend.h"

#include "Logger/Logger.h"

#include <algorithm>
#include <cassert>

namespace GameEngine::Physics
{
namespace
{
// The heightfield builder of a world that builds no shapes: every build fails.
std::shared_ptr<const PreparedHeightFieldShape> BuildNoHeightFieldShape(const HeightFieldShapeDef&)
{
    return nullptr;
}

class NullPhysicsBackend final : public IPhysicsBackend
{
public:
    bool Initialize(const PhysicsWorldSettings&, JobSystem::WorkStealingThreadPool*) override { return true; }
    void Shutdown() override {}

    void Step(float32, int32) override {}
    void OptimizeBroadphase() override {}

    ShapeHandle CreateShape(const ShapeDefinition&, const Vector3&) override { return {}; }
    HeightFieldShapeBuilder GetHeightFieldShapeBuilder() const override { return &BuildNoHeightFieldShape; }
    void DestroyShape(ShapeHandle) override {}
    bool IsShapeValid(ShapeHandle shape) const override { return shape.IsValid(); }

    // No-op success: a physics-free build must not force callers onto the
    // (equally no-op but more expensive to orchestrate) rebuild path.
    bool UpdateHeightFieldRegion(BodyHandle, ShapeHandle, const float32*, uint32, uint32, uint32, uint32, uint32) override { return true; }
    void ActivateBodiesInAABB(const WorldBox&) override {}
    void GetDynamicBodiesInAABB(const WorldBox&, std::vector<BodyBounds>& outBodies) const override { outBodies.clear(); }
    uint32 GetMovingBodyPoses(std::vector<BodyPose>& outBodies, MovedBodyRecord) override
    {
        outBodies.clear();
        return 0;
    }
    float32 GetContactDistance() const override { return 0.0f; }

    BodyHandle CreateBody(const BodySettings&) override { return {}; }
    void DestroyBody(BodyHandle) override {}
    bool IsBodyValid(BodyHandle body) const override { return body.IsValid(); }

    Transform GetBodyTransform(BodyHandle) const override { return {}; }
    WorldBox GetBodyBounds(BodyHandle) const override { return {}; }
    void SetBodyTransform(BodyHandle, const Transform&, ActivationMode) override {}
    void MoveKinematic(BodyHandle, const Transform&, float32) override {}

    Vector3 GetLinearVelocity(BodyHandle) const override { return {}; }
    void SetLinearVelocity(BodyHandle, const Vector3&) override {}
    void GetLinearVelocities(std::span<const BodyHandle>, std::span<Vector3> outVelocities) const override
    {
        std::fill(outVelocities.begin(), outVelocities.end(), Vector3{});
    }

    Vector3 GetAngularVelocity(BodyHandle) const override { return {}; }
    void SetAngularVelocity(BodyHandle, const Vector3&) override {}
    void AddForce(BodyHandle, const Vector3&) override {}
    void AddForceAtPosition(BodyHandle, const Vector3&, const WorldPosition&) override {}
    void AddTorque(BodyHandle, const Vector3&) override {}
    void AddImpulse(BodyHandle, const Vector3&) override {}
    void AddImpulseAtPosition(BodyHandle, const Vector3&, const WorldPosition&) override {}

    CharacterHandle CreateCharacter(const CharacterSettings&) override { return {}; }
    void DestroyCharacter(CharacterHandle) override {}
    bool IsCharacterValid(CharacterHandle character) const override { return character.IsValid(); }

    Transform GetCharacterTransform(CharacterHandle) const override { return {}; }
    void SetCharacterPosition(CharacterHandle, const WorldPosition&) override {}
    void SetCharacterRotation(CharacterHandle, const Quaternion&) override {}

    Vector3 GetCharacterLinearVelocity(CharacterHandle) const override { return {}; }
    void SetCharacterLinearVelocity(CharacterHandle, const Vector3&) override {}

    bool IsCharacterGrounded(CharacterHandle) const override { return false; }
    Vector3 GetCharacterGroundNormal(CharacterHandle) const override { return Vector3(0.0f, 1.0f, 0.0f); }
    Vector3 GetCharacterGroundVelocity(CharacterHandle) const override { return {}; }
    uint64 GetCharacterGroundUserData(CharacterHandle) const override { return 0u; }

    bool RayCast(const RayCastQuery&, RayCastResult&) const override { return false; }
    bool RayCastAll(const RayCastQuery&, std::vector<RayCastResult>& outResults, uint32) const override
    {
        outResults.clear();
        return false;
    }
    bool BoxOverlap(const BoxOverlapQuery&, std::vector<OverlapResult>& outResults, uint32) const override
    {
        outResults.clear();
        return false;
    }

    void SetContactCallback(IPhysicsBackend::ContactCallback) override {}
    void SetTriggerCallback(IPhysicsBackend::TriggerCallback) override {}
    void ProcessEvents() override {}
};

static std::unique_ptr<IPhysicsBackend> CreateDefaultBackend()
{
#if GE_PHYSICS_BACKEND_JOLT
    return std::make_unique<JoltPhysicsBackend>();
#else
    return std::make_unique<NullPhysicsBackend>();
#endif
}
} // namespace

PhysicsWorld::PhysicsWorld(const PhysicsWorldSettings& settings, JobSystem::WorkStealingThreadPool* pool)
{
    m_Backend = CreateDefaultBackend();
    if (!m_Backend->Initialize(settings, pool))
    {
        Logger::Log::Error("[Physics] Backend init failed; physics disabled");
        m_Backend = std::make_unique<NullPhysicsBackend>();
        (void)m_Backend->Initialize(settings, pool);
    }

    UpdateBackendEventCallbacks();
}

PhysicsWorld::~PhysicsWorld()
{
    if (m_Backend)
    {
        m_Backend->Shutdown();
    }
}

PhysicsWorld::PhysicsWorld(PhysicsWorld&&) noexcept = default;
PhysicsWorld& PhysicsWorld::operator=(PhysicsWorld&&) noexcept = default;

void PhysicsWorld::Step(float32 deltaTime, int32 collisionSteps)
{
    if (m_Backend)
    {
        m_AccumContactPairs = 0;
        m_Backend->Step(deltaTime, collisionSteps);
        m_Backend->ProcessEvents();
        m_LastContactPairCount = m_AccumContactPairs;
    }
}

void PhysicsWorld::OptimizeBroadphase()
{
    if (m_Backend)
        m_Backend->OptimizeBroadphase();
}

ShapeHandle PhysicsWorld::CreateShape(const ShapeDefinition& definition, const Vector3& bakedScale)
{
    return m_Backend ? m_Backend->CreateShape(definition, bakedScale) : ShapeHandle{};
}

HeightFieldShapeBuilder PhysicsWorld::GetHeightFieldShapeBuilder() const
{
    return m_Backend ? m_Backend->GetHeightFieldShapeBuilder() : &BuildNoHeightFieldShape;
}

void PhysicsWorld::DestroyShape(ShapeHandle shape)
{
    if (m_Backend)
        m_Backend->DestroyShape(shape);
}

bool PhysicsWorld::IsShapeValid(ShapeHandle shape) const
{
    return m_Backend ? m_Backend->IsShapeValid(shape) : false;
}

bool PhysicsWorld::UpdateHeightFieldRegion(BodyHandle body, ShapeHandle shape,
                                           const float32* allSamples, uint32 gridN,
                                           uint32 x, uint32 z,
                                           uint32 sizeX, uint32 sizeZ)
{
    return m_Backend ? m_Backend->UpdateHeightFieldRegion(body, shape, allSamples, gridN, x, z, sizeX, sizeZ) : false;
}

void PhysicsWorld::ActivateBodiesInAABB(const WorldBox& worldBox)
{
    if (m_Backend)
        m_Backend->ActivateBodiesInAABB(worldBox);
}

void PhysicsWorld::GetDynamicBodiesInAABB(const WorldBox& worldBox, std::vector<BodyBounds>& outBodies) const
{
    if (m_Backend)
        m_Backend->GetDynamicBodiesInAABB(worldBox, outBodies);
    else
        outBodies.clear();
}

uint32 PhysicsWorld::GetMovingBodyPoses(std::vector<BodyPose>& outBodies, MovedBodyRecord record)
{
    if (m_Backend)
        return m_Backend->GetMovingBodyPoses(outBodies, record);
    outBodies.clear();
    return 0;
}

float32 PhysicsWorld::GetContactDistance() const
{
    return m_Backend ? m_Backend->GetContactDistance() : 0.0f;
}

BodyHandle PhysicsWorld::CreateBody(const BodySettings& settings)
{
    if (!m_Backend)
        return BodyHandle{};
    BodyHandle h = m_Backend->CreateBody(settings);
    if (h.IsValid())
        ++m_BodyCount;
    return h;
}

void PhysicsWorld::DestroyBody(BodyHandle body)
{
    if (!m_Backend)
        return;
    if (body.IsValid() && m_Backend->IsBodyValid(body) && m_BodyCount > 0)
        --m_BodyCount;
    m_Backend->DestroyBody(body);
}

bool PhysicsWorld::IsBodyValid(BodyHandle body) const
{
    return m_Backend ? m_Backend->IsBodyValid(body) : false;
}

Transform PhysicsWorld::GetBodyTransform(BodyHandle body) const
{
    return m_Backend ? m_Backend->GetBodyTransform(body) : Transform{};
}

WorldBox PhysicsWorld::GetBodyBounds(BodyHandle body) const
{
    return m_Backend ? m_Backend->GetBodyBounds(body) : WorldBox{};
}

void PhysicsWorld::SetBodyTransform(BodyHandle body, const Transform& transform, ActivationMode activation)
{
    if (m_Backend)
        m_Backend->SetBodyTransform(body, transform, activation);
}

void PhysicsWorld::MoveKinematic(BodyHandle body, const Transform& target, float32 deltaTime)
{
    if (m_Backend)
        m_Backend->MoveKinematic(body, target, deltaTime);
}

Vector3 PhysicsWorld::GetLinearVelocity(BodyHandle body) const
{
    return m_Backend ? m_Backend->GetLinearVelocity(body) : Vector3{};
}

void PhysicsWorld::SetLinearVelocity(BodyHandle body, const Vector3& velocity)
{
    if (m_Backend)
        m_Backend->SetLinearVelocity(body, velocity);
}

void PhysicsWorld::GetLinearVelocities(std::span<const BodyHandle> bodies, std::span<Vector3> outVelocities) const
{
    assert(outVelocities.size() == bodies.size() && "GetLinearVelocities takes one output per body");
    if (m_Backend)
        m_Backend->GetLinearVelocities(bodies, outVelocities);
    else
        std::fill(outVelocities.begin(), outVelocities.end(), Vector3{});
}

Vector3 PhysicsWorld::GetAngularVelocity(BodyHandle body) const
{
    return m_Backend ? m_Backend->GetAngularVelocity(body) : Vector3{};
}

void PhysicsWorld::SetAngularVelocity(BodyHandle body, const Vector3& velocity)
{
    if (m_Backend)
        m_Backend->SetAngularVelocity(body, velocity);
}

void PhysicsWorld::AddForce(BodyHandle body, const Vector3& force)
{
    if (m_Backend)
        m_Backend->AddForce(body, force);
}

void PhysicsWorld::AddForceAtPosition(BodyHandle body, const Vector3& force, const WorldPosition& worldPosition)
{
    if (m_Backend)
        m_Backend->AddForceAtPosition(body, force, worldPosition);
}

void PhysicsWorld::AddTorque(BodyHandle body, const Vector3& torque)
{
    if (m_Backend)
        m_Backend->AddTorque(body, torque);
}

void PhysicsWorld::AddImpulse(BodyHandle body, const Vector3& impulse)
{
    if (m_Backend)
        m_Backend->AddImpulse(body, impulse);
}

void PhysicsWorld::AddImpulseAtPosition(BodyHandle body, const Vector3& impulse, const WorldPosition& worldPosition)
{
    if (m_Backend)
        m_Backend->AddImpulseAtPosition(body, impulse, worldPosition);
}

CharacterHandle PhysicsWorld::CreateCharacter(const CharacterSettings& settings)
{
    return m_Backend ? m_Backend->CreateCharacter(settings) : CharacterHandle{};
}

void PhysicsWorld::DestroyCharacter(CharacterHandle character)
{
    if (m_Backend)
        m_Backend->DestroyCharacter(character);
}

bool PhysicsWorld::IsCharacterValid(CharacterHandle character) const
{
    return m_Backend ? m_Backend->IsCharacterValid(character) : false;
}

Transform PhysicsWorld::GetCharacterTransform(CharacterHandle character) const
{
    return m_Backend ? m_Backend->GetCharacterTransform(character) : Transform{};
}

void PhysicsWorld::SetCharacterPosition(CharacterHandle character, const WorldPosition& position)
{
    if (m_Backend)
        m_Backend->SetCharacterPosition(character, position);
}

void PhysicsWorld::SetCharacterRotation(CharacterHandle character, const Quaternion& rotation)
{
    if (m_Backend)
        m_Backend->SetCharacterRotation(character, rotation);
}

Vector3 PhysicsWorld::GetCharacterLinearVelocity(CharacterHandle character) const
{
    return m_Backend ? m_Backend->GetCharacterLinearVelocity(character) : Vector3{};
}

void PhysicsWorld::SetCharacterLinearVelocity(CharacterHandle character, const Vector3& velocity)
{
    if (m_Backend)
        m_Backend->SetCharacterLinearVelocity(character, velocity);
}

bool PhysicsWorld::IsCharacterGrounded(CharacterHandle character) const
{
    return m_Backend ? m_Backend->IsCharacterGrounded(character) : false;
}

Vector3 PhysicsWorld::GetCharacterGroundNormal(CharacterHandle character) const
{
    return m_Backend ? m_Backend->GetCharacterGroundNormal(character) : Vector3(0.0f, 1.0f, 0.0f);
}

Vector3 PhysicsWorld::GetCharacterGroundVelocity(CharacterHandle character) const
{
    return m_Backend ? m_Backend->GetCharacterGroundVelocity(character) : Vector3{};
}

uint64 PhysicsWorld::GetCharacterGroundUserData(CharacterHandle character) const
{
    return m_Backend ? m_Backend->GetCharacterGroundUserData(character) : 0u;
}

bool PhysicsWorld::RayCast(const RayCastQuery& query, RayCastResult& outResult) const
{
    return m_Backend ? m_Backend->RayCast(query, outResult) : false;
}

bool PhysicsWorld::RayCastAll(const RayCastQuery& query, std::vector<RayCastResult>& outResults, uint32 maxResults) const
{
    if (!m_Backend)
    {
        outResults.clear();
        return false;
    }
    return m_Backend->RayCastAll(query, outResults, maxResults);
}

bool PhysicsWorld::BoxOverlap(const BoxOverlapQuery& query, std::vector<OverlapResult>& outResults, uint32 maxResults) const
{
    if (!m_Backend)
    {
        outResults.clear();
        return false;
    }
    return m_Backend->BoxOverlap(query, outResults, maxResults);
}

void PhysicsWorld::SetContactCallback(ContactCallback callback)
{
    ClearContactListeners();
    if (callback)
        (void)AddContactListener(std::move(callback));
}

void PhysicsWorld::SetTriggerCallback(TriggerCallback callback)
{
    ClearTriggerListeners();
    if (callback)
        (void)AddTriggerListener(std::move(callback));
}

void PhysicsWorld::ProcessEvents()
{
    if (m_Backend)
        m_Backend->ProcessEvents();
}

PhysicsWorld::ListenerId PhysicsWorld::AddContactListener(ContactCallback callback)
{
    if (!callback)
        return 0;

    const ListenerId id = m_NextListenerId++;
    m_ContactListeners.emplace_back(id, std::move(callback));
    UpdateBackendEventCallbacks();
    return id;
}

PhysicsWorld::ListenerId PhysicsWorld::AddTriggerListener(TriggerCallback callback)
{
    if (!callback)
        return 0;

    const ListenerId id = m_NextListenerId++;
    m_TriggerListeners.emplace_back(id, std::move(callback));
    UpdateBackendEventCallbacks();
    return id;
}

void PhysicsWorld::RemoveContactListener(ListenerId id)
{
    if (id == 0)
        return;
    const auto it = std::remove_if(m_ContactListeners.begin(),
                                   m_ContactListeners.end(),
                                   [&](const auto& p)
                                   {
                                       return p.first == id;
                                   });
    if (it != m_ContactListeners.end())
    {
        m_ContactListeners.erase(it, m_ContactListeners.end());
        UpdateBackendEventCallbacks();
    }
}

void PhysicsWorld::RemoveTriggerListener(ListenerId id)
{
    if (id == 0)
        return;
    const auto it = std::remove_if(m_TriggerListeners.begin(),
                                   m_TriggerListeners.end(),
                                   [&](const auto& p)
                                   {
                                       return p.first == id;
                                   });
    if (it != m_TriggerListeners.end())
    {
        m_TriggerListeners.erase(it, m_TriggerListeners.end());
        UpdateBackendEventCallbacks();
    }
}

void PhysicsWorld::ClearContactListeners()
{
    if (!m_ContactListeners.empty())
    {
        m_ContactListeners.clear();
        UpdateBackendEventCallbacks();
    }
}

void PhysicsWorld::ClearTriggerListeners()
{
    if (!m_TriggerListeners.empty())
    {
        m_TriggerListeners.clear();
        UpdateBackendEventCallbacks();
    }
}

void PhysicsWorld::UpdateBackendEventCallbacks()
{
    if (!m_Backend)
        return;

    // Always install a contact callback so we can count contact pairs per step,
    // even when no user listener is registered.
    m_Backend->SetContactCallback([this](const ContactEvent& e)
                                  {
                                      ++m_AccumContactPairs;
                                      for (auto& it : m_ContactListeners)
                                          it.second(e);
                                  });

    if (m_TriggerListeners.empty())
    {
        m_Backend->SetTriggerCallback({});
    }
    else
    {
        m_Backend->SetTriggerCallback([this](const TriggerEvent& e)
                                      {
                                          for (auto& it : m_TriggerListeners)
                                              it.second(e);
                                      });
    }
}

} // namespace GameEngine::Physics

