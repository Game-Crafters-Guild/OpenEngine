// MeshDrawIssuedTally.cpp
#include "MeshDrawIssuedTally.h"

#include "RenderServicesDetail.h"

namespace GameEngine
{
namespace Engine::Renderer
{

MeshDrawIssuedTally::~MeshDrawIssuedTally()
{
    AppendIssuedMeshDrawDiagnostics(m_Pass, m_ViewId, m_Draws.data(), m_Count);
}

} // namespace Engine::Renderer
} // namespace GameEngine
