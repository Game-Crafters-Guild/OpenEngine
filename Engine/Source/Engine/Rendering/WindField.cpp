#include "Engine/Rendering/WindField.h"

#include "WindFieldData.h"

namespace GameEngine::Engine::Renderer
{

WindField WindField::Read(const ECS::World& world)
{
    WindField field;
    field.m_Data = WindDetails::PublishedData(world);
    return field;
}

bool WindField::HasGlobalProfile() const
{
    return m_Data && m_Data->FirstOverlay > 0;
}

const Wind::WindQuery& WindField::Profile() const
{
    static const Wind::WindQuery calm;
    if (!m_Data)
        return calm;
    return HasGlobalProfile() ? m_Data->Volumes[m_Data->FirstOverlay - 1].Profile : m_Data->Calm;
}

namespace
{

Wind::WindSample Sample(const WindFieldData* data, const Wind::WindQuery& profile,
                        const Mathematics::WorldPosition& point, WindDetails::Sampling sampling)
{
    const bool gusts = sampling == WindDetails::Sampling::Current;
    Wind::WindSample base = gusts ? Wind::WindSample{profile.SampleNow(point), 0.0f}
                                  : profile.SampleMean(point);
    if (!data || data->Overlays().empty())
    {
        if (base.Velocity.x == 0.0f && base.Velocity.y == 0.0f && base.Velocity.z == 0.0f)
            base.Gustiness = 0.0f;
        return base;
    }
    return WindDetails::Resolve(data->Overlays(), point, base, sampling);
}

} // namespace

Wind::WindSample WindField::SampleGlobalMean(const Mathematics::WorldPosition& point) const
{
    return Sample(m_Data.get(), Profile(), point, WindDetails::Sampling::GlobalMean);
}

Wind::WindSample WindField::SampleGlobalMeanAtHeight(float32 heightMeters) const
{
    if (!m_Data)
        return {};
    return WindDetails::GlobalLocalMeanSample(*m_Data, heightMeters);
}

Mathematics::Vector3F64 WindField::SampleGlobalTravel(const Mathematics::WorldPosition& point) const
{
    if (!m_Data || m_Data->GlobalAirTravel.empty())
        return {};
    const Wind::WindLocalAxes axes = Profile().Frame().AxesAt(point);
    const Mathematics::Vector3F64 local = SampleGlobalTravelAtHeight(axes.HeightMeters);
    return Mathematics::Vector3F64(axes.East) * local.X +
           Mathematics::Vector3F64(axes.Up) * local.Y +
           Mathematics::Vector3F64(axes.North) * local.Z;
}

Mathematics::Vector3F64 WindField::SampleGlobalTravelAtHeight(float32 heightMeters) const
{
    if (!m_Data || m_Data->GlobalAirTravel.empty())
        return {};
    return WindDetails::SampleGlobalTravelLocal(m_Data->GlobalAirTravel, heightMeters);
}

Wind::WindSample WindField::SampleMean(const Mathematics::WorldPosition& point) const
{
    return Sample(m_Data.get(), Profile(), point, WindDetails::Sampling::Mean);
}

Mathematics::Vector3 WindField::SampleNow(const Mathematics::WorldPosition& point) const
{
    return Sample(m_Data.get(), Profile(), point, WindDetails::Sampling::Current).Velocity;
}

void WindField::ExtractOverlays(const Mathematics::WorldPosition& origin, std::vector<Rendering::WindVolumeGPU>& out) const
{
    out.clear();
    if (m_Data)
        WindDetails::Pack(m_Data->Overlays(), origin, out);
}

} // namespace GameEngine::Engine::Renderer
