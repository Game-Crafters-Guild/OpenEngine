#include "Rendering/Core/NamedDescriptorWriter.h"

#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <cassert>
#include <cstring>
#include <format>
#include <mutex>
#include <ranges>
#include <string>
#include <vector>

namespace GameEngine::Rendering
{
bool NamedDescriptorWriter::IsFirstReport(const std::source_location& site, const ShaderMeta* shader)
{
    struct Report
    {
        const char* File;
        uint32_t Line;
        uint32_t Column;
        const ShaderMeta* Shader;
    };
    static std::mutex mutex;
    static std::vector<Report> reported;
    std::lock_guard lock(mutex);
    for (const Report& r : reported)
    {
        if (r.Line == site.line() && r.Column == site.column() && r.Shader == shader &&
            std::strcmp(r.File, site.file_name()) == 0)
            return false;
    }
    reported.push_back({site.file_name(), site.line(), site.column(), shader});
    return true;
}

namespace
{

std::string_view ShaderName(const ShaderMeta& meta)
{
    return meta.SourceName.empty() ? std::string_view("<shader built in memory>") : std::string_view(meta.SourceName);
}

std::string_view BindingTypeName(uint32_t type)
{
    switch (type)
    {
    case ShaderMetaBindingType::kUniformBuffer:
        return "uniform buffer";
    case ShaderMetaBindingType::kStorageBuffer:
        return "storage buffer";
    case ShaderMetaBindingType::kSampler:
        return "sampler";
    case ShaderMetaBindingType::kSampledImage:
        return "sampled image";
    case ShaderMetaBindingType::kStorageImage:
        return "storage image";
    case ShaderMetaBindingType::kCombinedImageSampler:
        return "combined image sampler";
    case ShaderMetaBindingType::kAccelerationStructure:
        return "acceleration structure";
    default:
        return "descriptor";
    }
}

// "6 'BonePaletteAtlas' (storage buffer)": the binding number, its name and its type.
std::string DescribeBinding(const DescriptorBindingMeta& binding)
{
    return std::format("{} '{}' ({})", binding.Binding, binding.Name, BindingTypeName(binding.Type));
}

const DescriptorSetMeta* FindSet(const ShaderMeta& meta, uint32_t setIndex)
{
    for (const DescriptorSetMeta& set : meta.Sets)
    {
        if (set.Set == setIndex)
            return &set;
    }
    return nullptr;
}

std::string FileName(const std::source_location& site)
{
    return PathToUtf8(PathFromUtf8(site.file_name()).filename());
}

} // namespace

void NamedDescriptorWriter::ReportUndeclaredName(std::string_view name, const std::source_location& site) const
{
    if (IsFirstReport(site, m_Meta))
    {
        const DescriptorSetMeta* set = FindSet(*m_Meta, m_SetIndex);
        const std::string declared =
            set ? Join(set->Bindings | std::views::transform(&DescriptorBindingMeta::Name), ", ") : std::string();
        Logger::Log::Error("NamedDescriptorWriter: set {} of shader '{}' has no binding '{}' ({}:{}); the binding stays "
                           "unwritten. The set declares: [{}]. Pass the reflected name: the instance name of a block "
                           "that has one, else its block name. For a binding that only some variants declare, call "
                           "TryAdd* and handle false.",
                           m_SetIndex, ShaderName(*m_Meta), name, FileName(site), site.line(), declared);
        Logger::Log::Flush();
    }
    assert(false && "NamedDescriptorWriter: a pass names a binding that the set does not declare");
}

void NamedDescriptorWriter::ReportUnwrittenBindings(uint64_t unwritten, const std::source_location& site) const
{
    if (IsFirstReport(site, m_Meta))
    {
        std::vector<std::string> missing;
        if (const DescriptorSetMeta* set = FindSet(*m_Meta, m_SetIndex))
        {
            for (const DescriptorBindingMeta& b : set->Bindings)
            {
                if (b.Binding < kCheckedBindings && (unwritten & (uint64_t{1} << b.Binding)) != 0)
                    missing.push_back(DescribeBinding(b));
            }
        }
        Logger::Log::Error("NamedDescriptorWriter: set {} of shader '{}' is flushed with these bindings unwritten: {} "
                           "({}:{}). The shader would read a descriptor that nobody wrote. Add each one before Flush. "
                           "If the shader does not read it, remove its declaration.",
                           m_SetIndex, ShaderName(*m_Meta), Join(missing, ", "), FileName(site), site.line());
        Logger::Log::Flush();
    }
    assert(false && "NamedDescriptorWriter: a set is flushed with a declared binding unwritten");
}

void NamedDescriptorWriter::ReportUncheckedBinding(const DescriptorBindingMeta& binding,
                                                   const std::source_location& site) const
{
    if (IsFirstReport(site, m_Meta))
    {
        Logger::Log::Error("NamedDescriptorWriter: set {} of shader '{}' declares binding {}, above {} ({}:{}); the "
                           "writer cannot report it unwritten. Give the shader's bindings numbers below {}.",
                           m_SetIndex, ShaderName(*m_Meta), DescribeBinding(binding), kCheckedBindings - 1,
                           FileName(site), site.line(), kCheckedBindings);
        Logger::Log::Flush();
    }
    assert(false && "NamedDescriptorWriter: a set declares a binding above 63, which the writer does not check");
}

} // namespace GameEngine::Rendering
