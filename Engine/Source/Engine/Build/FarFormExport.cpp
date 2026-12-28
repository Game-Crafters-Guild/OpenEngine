#include "Engine/Build/FarFormExport.h"

#include "Engine/Rendering/FarRepresentation/FarMatchCheck.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <format>
#include <string_view>
#include <system_error>

namespace GameEngine
{

namespace
{

using Engine::Renderer::FarMatch;
using Engine::Renderer::FarMatchPreset;

// A preset applies to a stored record and needs no bake, so a far form that matches under any preset can draw.
bool MatchesUnderSomePreset(const FarMatchRecord& record)
{
    for (const FarMatchPreset preset : {FarMatchPreset::Strict, FarMatchPreset::Default, FarMatchPreset::Loose})
        if (Engine::Renderer::EvaluateFarMatch(record, Engine::Renderer::FarMatchThresholdsOf(preset)).Result !=
            FarMatch::Kind::NoSize)
            return true;
    return false;
}

std::string_view WithoutFinalPeriod(std::string_view text)
{
    return text.ends_with('.') ? text.substr(0, text.size() - 1) : text;
}

// Packs one baked far form; adds an error when its file does not read or does not copy.
void PackFarForm(const std::filesystem::path& assetRoot, const FarFormBuildInput& farForm,
                 Vector<FarFormBuildEntry>& entries, FarFormExportResult& result)
{
    const FarFormFileCheck check = CheckFarFormFile(farForm.File, farForm.Model, farForm.Combination, nullptr);
    if (check.Status != FarFormStatus::Hit)
    {
        result.Errors.push_back(std::format("The impostor file of {} does not read: {}. Build again to bake it.",
                                            farForm.Name, FarFormStatusWords(check.Status)));
        return;
    }
    FarFormBuildEntry entry{farForm.Model, farForm.Combination, check.Key, farForm.Placements,
                            FarFormBuildState::Packed};
    if (!MatchesUnderSomePreset(check.Match))
    {
        entry.State = FarFormBuildState::NoMatch;
        entries.push_back(std::move(entry));
        ++result.NoMatch;
        return;
    }
    const std::filesystem::path packed =
        PackagedFarFormFile(assetRoot, farForm.Model, ComputeFarIdentityHash(farForm.Model, farForm.Combination));
    if (!FileSystem::CopyFileContents(farForm.File, packed))
    {
        result.Errors.push_back(std::format("The impostor file of {} does not copy into the build: {}.", farForm.Name,
                                            PathToNativeUtf8(packed.filename())));
        return;
    }
    std::error_code error;
    const std::uintmax_t bytes = std::filesystem::file_size(packed, error);
    result.Bytes += error ? 0u : bytes;
    entries.push_back(std::move(entry));
    ++result.Packed;
}

} // namespace

FarFormExportResult ExportFarForms(const std::filesystem::path& contentRoot, std::span<const FarFormBuildInput> farForms,
                                   const std::atomic<bool>* cancel)
{
    const std::filesystem::path assetRoot = contentRoot / "Assets";
    FarFormExportResult result;
    Vector<FarFormBuildEntry> entries;
    for (const FarFormBuildInput& farForm : farForms)
    {
        if (cancel && cancel->load(std::memory_order_relaxed))
            return result;
        if (farForm.NotFar)
        {
            entries.push_back({farForm.Model, farForm.Combination, {}, farForm.Placements, FarFormBuildState::NotFar});
            ++result.NotFar;
            result.Warnings.push_back(std::format(
                "The impostor of {} is not baked: no placement of it in the built scenes can be seen below its switch "
                "size, so the game draws its mesh levels at every distance. If a camera goes farther from it, put an "
                "object at the farthest place that the camera goes in the scene, or ship the model's prefab by an "
                "Always rule.",
                farForm.Name));
            continue;
        }
        if (!farForm.Failure.empty())
        {
            result.Errors.push_back(std::format(
                "The impostor of {} failed to bake: {}. Fix the cause, or set Impostor off on the model's LOD tab.",
                farForm.Name, WithoutFinalPeriod(farForm.Failure)));
            continue;
        }
        PackFarForm(assetRoot, farForm, entries, result);
    }
    if (!WriteFarFormBuildList(FarFormBuildListFile(assetRoot), entries))
        result.Errors.push_back("The list of built impostors does not write into the build.");
    Logger::Log::Info("Build: Packed {} impostors ({} with no match and {} never seen far, not packed), {} bytes",
                      result.Packed, result.NoMatch, result.NotFar, result.Bytes);
    return result;
}

} // namespace GameEngine
