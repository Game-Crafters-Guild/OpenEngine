#include "ECS/ModuleRegistration.h"

#include <atomic>
#include <utility>

namespace GameEngine {
namespace ECS {

namespace {
// Function-local thread_local: registrars run during LoadLibrary static init, so the stamp is
// built on first use. One per thread: a registration on another thread carries the empty stamp,
// not the stamp of a module that loads on the main thread at the same time.
ModuleRegistrationStamp& ActiveStamp()
{
    thread_local ModuleRegistrationStamp s_Stamp;
    return s_Stamp;
}

std::atomic<std::uint64_t> s_ManagedLoad{0};
} // namespace

void SetActiveRegistrationModule(std::string_view moduleId, std::uint64_t generation)
{
    ModuleRegistrationStamp& stamp = ActiveStamp();
    stamp.ModuleId.assign(moduleId);
    stamp.Generation = generation;
}

void ClearActiveRegistrationModule()
{
    ModuleRegistrationStamp& stamp = ActiveStamp();
    stamp.ModuleId.clear();
    stamp.Generation = 0;
}

const ModuleRegistrationStamp& GetActiveRegistrationModule()
{
    return ActiveStamp();
}

void BeginManagedLoad()
{
    s_ManagedLoad.fetch_add(1, std::memory_order_relaxed);
}

void CancelManagedLoad()
{
    s_ManagedLoad.fetch_sub(1, std::memory_order_relaxed);
}

std::uint64_t GetManagedLoad()
{
    return s_ManagedLoad.load(std::memory_order_relaxed);
}

ActiveRegistrationModuleScope::ActiveRegistrationModuleScope(std::string_view moduleId, std::uint64_t generation)
    : m_Enclosing(ActiveStamp())
{
    SetActiveRegistrationModule(moduleId, generation);
}

ActiveRegistrationModuleScope::~ActiveRegistrationModuleScope()
{
    ActiveStamp() = std::move(m_Enclosing);
}

} // namespace ECS
} // namespace GameEngine
