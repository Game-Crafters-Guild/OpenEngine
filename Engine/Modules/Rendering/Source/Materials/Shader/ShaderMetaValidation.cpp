#include "Rendering/Materials/Shader/ShaderMetaValidation.h"
#include "Types/FlatSet.h"
#include "Types/InlineVector.h"
#include <format>
#include <string>

namespace GameEngine { namespace Rendering {

namespace {

// One stage-IO location of one direction and the components claimed in it.
struct ClaimedLocation {
    uint32_t Location = 0;
    uint32_t Components = 0;
};

// The locations that one direction of one stage claims. Up to 16 locations, the Vulkan
// minimum interface, the list asks for no memory; past 16 it moves to the heap.
using ClaimedLocations = InlineVector<ClaimedLocation, 16>;

} // namespace

static void AddIssue(ValidationReport& report, IssueSeverity severity, const char* code, const std::string& message) {
    report.Issues.push_back(ValidationIssue{ severity, code, message });
}

// The 4-bit mask of the components that `io` takes in its location. Packed scalars and
// vectors share a location; a matrix, a struct or an array takes the whole location.
static uint32_t StageIOComponentMask(const StageIO& io) {
    constexpr uint32_t kAllComponents = 0xFu;
    if (!io.Type.ArrayDims.empty())
        return kAllComponents;
    if (io.Type.Kind != TypeKind::Scalar && io.Type.Kind != TypeKind::Vector)
        return kAllComponents;
    const uint32_t width = io.Type.Kind == TypeKind::Vector ? io.Type.VecSize : 1u;
    if (width == 0u || io.Component >= 4u || io.Component + width > 4u)
        return kAllComponents;
    return ((1u << width) - 1u) << io.Component;
}

// The components claimed at `location`, added with none claimed when the
// direction has not claimed it yet.
static uint32_t& ClaimedComponentsAt(ClaimedLocations& claimed, uint32_t location) {
    for (ClaimedLocation& slot : claimed)
        if (slot.Location == location)
            return slot.Components;
    claimed.PushBack(ClaimedLocation{ location, 0u });
    return claimed[claimed.Size() - 1].Components;
}

// Reports every variable whose component span overlaps one already claimed at
// the same location. Returns the issue text, or an empty string when the slot
// is free; `claimed` accumulates across the direction being checked.
static std::string ClaimStageIOSlot(ClaimedLocations& claimed, const StageIO& io) {
    const uint32_t mask = StageIOComponentMask(io);
    uint32_t& occupied = ClaimedComponentsAt(claimed, io.Location);
    if ((occupied & mask) == 0u) {
        occupied |= mask;
        return {};
    }
    return std::format("location {} component {}", io.Location, io.Component);
}

ValidationReport ValidateShaderMeta(const ShaderMeta& meta, uint32_t pushConstantMaxBytes) {
    ValidationReport report{};

    // Push-constant size policy
    uint32_t totalPushConstantBytes = 0;
    for (const auto& pushConstant : meta.PushConstants) totalPushConstantBytes += pushConstant.Size;
    if (pushConstantMaxBytes > 0 && totalPushConstantBytes > pushConstantMaxBytes) {
        AddIssue(report, IssueSeverity::Error, "PushConstantsTotalBytesExceedLimit",
                 std::format("Total push-constant bytes {} exceeds limit {}", totalPushConstantBytes, pushConstantMaxBytes));
    }

    // Spec constants unique ids
    {
        FlatSet<uint32_t> seen;
        for (const auto& specConstant : meta.SpecConstants) {
            if (!seen.Insert(specConstant.Id)) {
                AddIssue(report, IssueSeverity::Error, "DuplicateSpecConstantId",
                         std::format("Duplicate specialization constant id: {}", specConstant.Id));
            }
        }
    }

    // Stage IO: no overlapping (location, component) spans within each direction
    // per stage. Component-packed variables sharing a location are legal.
    for (const auto& [stageName, stage] : meta.Stages) {
        ClaimedLocations inSlots, outSlots;
        for (const auto& input : stage.Inputs) {
            const std::string clash = ClaimStageIOSlot(inSlots, input);
            if (!clash.empty()) {
                AddIssue(report, IssueSeverity::Error, "DuplicateStageIOLocation",
                         std::format("{}: duplicate input {}", stageName, clash));
            }
        }
        for (const auto& output : stage.Outputs) {
            const std::string clash = ClaimStageIOSlot(outSlots, output);
            if (!clash.empty()) {
                AddIssue(report, IssueSeverity::Error, "DuplicateStageIOLocation",
                         std::format("{}: duplicate output {}", stageName, clash));
            }
        }
    }

    // Compute local size sanity
    if (auto it = meta.Stages.find("cs"); it != meta.Stages.end()) {
        const auto& computeStage = it->second;
        if (computeStage.ComputeLocalSize) {
            if (computeStage.ComputeLocalSize->X == 0 || computeStage.ComputeLocalSize->Y == 0 ||
                computeStage.ComputeLocalSize->Z == 0) {
                AddIssue(report, IssueSeverity::Error, "InvalidComputeLocalSize", "Compute local size has zero dimension");
            }
        }
    }

    // Propagate conflicts recorded during merge as errors
    for (const auto& requirement : meta.Requirements) {
        if (requirement.starts_with("conflict:")) {
            AddIssue(report, IssueSeverity::Error, "DescriptorConflict", requirement);
        }
    }

    return report;
}

}} // namespace GameEngine::Rendering

