#include "WebGpuSpirvRewriter.h"

#include "../Materials/Shader/SpirvInstructions.h"

#include <cstddef>
#include <utility>

namespace GameEngine::Rendering
{

namespace
{

struct InstructionSpan
{
    size_t Start = 0;
    uint32_t WordCount = 0;
    uint32_t Opcode = 0;
};

uint32_t MakeInstructionWord(uint32_t wordCount, uint32_t opcode)
{
    return (wordCount << Spirv::kWordCountShift) | opcode;
}

bool CollectInstructions(std::span<const uint32_t> words, std::vector<InstructionSpan>& out)
{
    out.clear();
    return ForEachSpirvInstruction(words, [words, &out](uint32_t opcode, std::span<const uint32_t> operands) {
        const size_t start = static_cast<size_t>(operands.data() - words.data()) - 1u;
        const uint32_t wordCount = static_cast<uint32_t>(operands.size() + 1u);
        out.push_back({start, wordCount, opcode});
        return true;
    });
}

bool IsAnnotationOpcode(uint32_t opcode)
{
    return opcode == Spirv::kOpDecorate || opcode == Spirv::kOpMemberDecorate ||
           opcode == Spirv::kOpDecorationGroup || opcode == Spirv::kOpGroupDecorate ||
           opcode == Spirv::kOpGroupMemberDecorate || opcode == Spirv::kOpDecorateId ||
           opcode == Spirv::kOpDecorateString || opcode == Spirv::kOpMemberDecorateString;
}

bool IsGlobalTypesSectionOpcode(uint32_t opcode)
{
    return (opcode >= Spirv::kOpTypeVoid && opcode <= Spirv::kOpTypeLast) ||
           (opcode >= Spirv::kOpConstantTrue && opcode <= Spirv::kOpSpecConstantOp) ||
           opcode == Spirv::kOpVariable || opcode == Spirv::kOpUndef;
}

bool IsConstantOpcode(uint32_t opcode)
{
    return opcode == Spirv::kOpUndef ||
           (opcode >= Spirv::kOpConstantTrue && opcode <= Spirv::kOpConstantNull) ||
           (opcode >= Spirv::kOpSpecConstantTrue && opcode <= Spirv::kOpSpecConstantOp);
}

// Word offsets of atomic value operands (each carries the atomic's result type).
std::pair<uint32_t, uint32_t> AtomicValueOperandOffsets(uint32_t opcode)
{
    switch (opcode)
    {
    case Spirv::kOpAtomicExchange:
    case Spirv::kOpAtomicIAdd:
    case Spirv::kOpAtomicISub:
    case Spirv::kOpAtomicSMin:
    case Spirv::kOpAtomicUMin:
    case Spirv::kOpAtomicSMax:
    case Spirv::kOpAtomicUMax:
    case Spirv::kOpAtomicAnd:
    case Spirv::kOpAtomicOr:
    case Spirv::kOpAtomicXor:
        return {6u, 0u};
    case Spirv::kOpAtomicCompareExchange:
    case Spirv::kOpAtomicCompareExchangeWeak:
        return {7u, 8u};
    default:
        return {0u, 0u};
    }
}

// Word offset past the instruction header where an image SSA value sits, or 0 otherwise.
uint32_t ImageOperandWordOffset(uint32_t opcode)
{
    switch (opcode)
    {
    case Spirv::kOpSampledImage:
    case Spirv::kOpImageFetch:
    case Spirv::kOpImageRead:
    case Spirv::kOpImageQueryFormat:
    case Spirv::kOpImageQueryOrder:
    case Spirv::kOpImageQuerySizeLod:
    case Spirv::kOpImageQuerySize:
    case Spirv::kOpImageQueryLevels:
    case Spirv::kOpImageQuerySamples:
    case Spirv::kOpImageSparseFetch:
    case Spirv::kOpImageSparseRead:
    case Spirv::kOpCopyObject:
        return 3u;
    case Spirv::kOpImageWrite:
        return 1u;
    default:
        return 0u;
    }
}

// Word offset inside an OpEntryPoint instruction where its interface variable list starts.
uint32_t EntryPointInterfaceOffset(std::span<const uint32_t> words, const InstructionSpan& instruction)
{
    for (uint32_t offset = 3u; offset < instruction.WordCount; ++offset)
    {
        const uint32_t word = words[instruction.Start + offset];
        if ((word & 0x000000FFu) == 0u || (word & 0x0000FF00u) == 0u ||
            (word & 0x00FF0000u) == 0u || (word & 0xFF000000u) == 0u)
        {
            return offset + 1u;
        }
    }
    return instruction.WordCount;
}

void AppendInstruction(std::vector<uint32_t>& out, std::span<const uint32_t> words, const InstructionSpan& instruction)
{
    out.insert(out.end(), words.begin() + static_cast<std::ptrdiff_t>(instruction.Start),
               words.begin() + static_cast<std::ptrdiff_t>(instruction.Start + instruction.WordCount));
}

struct ImageTypeInfo
{
    bool Valid = false;
    bool IsMultisampled = false;
};

struct PointerTypeInfo
{
    bool Valid = false;
    uint32_t StorageClass = 0;
    uint32_t Pointee = 0;
};

struct VariableDecorations
{
    bool HasSet = false;
    uint32_t Set = 0;
    bool HasBinding = false;
    uint32_t Binding = 0;
};

struct SplitPointerInfo
{
    bool Active = false;
    uint32_t SampledImageType = 0;
    uint32_t ImageType = 0;
    bool IsMultisampled = false;
    uint32_t SamplerPointerId = 0;
};

struct SampledImageLoadInfo
{
    bool Active = false;
    uint32_t SourcePointer = 0;
    uint32_t SampledImageType = 0;
    uint32_t ImageType = 0;
    bool IsMultisampled = false;
    bool UsedByOpImage = false;
    bool UsedAsSampledImage = false;
    uint32_t SynthImageId = 0;
    uint32_t SynthSamplerId = 0;
};

struct RewrittenFunctionType
{
    uint32_t Id = 0;
    std::vector<uint32_t> Signature;
};

enum class RewritePassStatus : uint8_t
{
    Unchanged,
    Rewritten,
    Refused
};

enum class SplitAnalysisStatus : uint8_t
{
    Ready,
    Unsupported,
    Malformed
};

struct RewritePassResult
{
    RewritePassStatus Status = RewritePassStatus::Unchanged;
    std::vector<uint32_t> Words;
};

struct SplitModulePlan
{
    std::span<const uint32_t> Words;
    std::vector<InstructionSpan> Instructions;
    uint32_t InitialBound = 0;
    uint32_t Bound = 0;

    std::vector<ImageTypeInfo> ImageTypes;
    std::vector<uint32_t> SampledImageToImage;
    std::vector<PointerTypeInfo> PointerTypes;
    std::vector<uint32_t> ExistingImagePointerType;
    std::vector<VariableDecorations> Decorations;
    std::vector<SplitPointerInfo> SplitPointers;
    std::vector<uint32_t> SplitGlobalVariables;
    std::vector<uint32_t> FunctionTypeOfFunction;
    std::vector<size_t> FunctionTypeInstructionIndex;

    std::vector<SampledImageLoadInfo> SampledImageLoads;
    std::vector<uint32_t> OpImageSourceLoad;
    std::vector<uint32_t> ImageReplacement;

    uint32_t ExistingSamplerTypeId = 0;
    uint32_t ExistingSamplerPointerTypeId = 0;
    uint32_t SamplerTypeId = 0;
    uint32_t SamplerPointerTypeId = 0;
    bool NeedSamplerType = false;
    bool EmitNewSamplerType = false;
    bool EmitNewSamplerPointerType = false;

    std::vector<uint32_t> ImagePointerTypeForImage;
    std::vector<bool> EmitNewImagePointerType;
    std::vector<bool> HoistImagePointerType;

    std::vector<uint32_t> FunctionTypeRemap;
    std::vector<std::vector<uint32_t>> RewrittenFunctionTypeWords;

    bool IsSplitSampledImagePointerType(uint32_t typeId, uint32_t& outSampledImageType, uint32_t& outImageType,
                                        bool& outIsMultisampled) const;
    uint32_t EnsureImagePointerType(uint32_t imageType);
    bool CollectDeclarations();
    bool CollectSplitPointers();
    SplitAnalysisStatus ClassifyLoadsAndImages();
    bool PrepareTypesAndSignatures();
    std::vector<uint32_t> Emit(uint32_t samplerBindingOffset) const;
};

bool SplitModulePlan::IsSplitSampledImagePointerType(uint32_t typeId, uint32_t& outSampledImageType,
                                                     uint32_t& outImageType, bool& outIsMultisampled) const
{
    if (typeId >= InitialBound || !PointerTypes[typeId].Valid ||
        PointerTypes[typeId].StorageClass != Spirv::kStorageClassUniformConstant)
    {
        return false;
    }
    const uint32_t sampledImageType = PointerTypes[typeId].Pointee;
    if (sampledImageType >= InitialBound || SampledImageToImage[sampledImageType] == 0u)
    {
        return false;
    }
    const uint32_t imageType = SampledImageToImage[sampledImageType];
    if (imageType >= InitialBound || !ImageTypes[imageType].Valid)
    {
        return false;
    }
    outSampledImageType = sampledImageType;
    outImageType = imageType;
    outIsMultisampled = ImageTypes[imageType].IsMultisampled;
    return true;
}

uint32_t SplitModulePlan::EnsureImagePointerType(uint32_t imageType)
{
    if (imageType >= InitialBound)
    {
        return 0u;
    }
    if (ImagePointerTypeForImage[imageType] != 0u)
    {
        return ImagePointerTypeForImage[imageType];
    }
    const uint32_t existingPointerType = ExistingImagePointerType[imageType];
    if (existingPointerType != 0u && existingPointerType < HoistImagePointerType.size())
    {
        ImagePointerTypeForImage[imageType] = existingPointerType;
        HoistImagePointerType[existingPointerType] = true;
    }
    else
    {
        ImagePointerTypeForImage[imageType] = Bound++;
        EmitNewImagePointerType[imageType] = true;
    }
    return ImagePointerTypeForImage[imageType];
}

bool SplitModulePlan::CollectDeclarations()
{
    if (!CollectInstructions(Words, Instructions))
    {
        return false;
    }
    InitialBound = Words[Spirv::kBoundWordIndex];
    if (InitialBound == 0u)
    {
        return false;
    }
    Bound = InitialBound;

    ImageTypes.resize(InitialBound);
    SampledImageToImage.assign(InitialBound, 0u);
    PointerTypes.resize(InitialBound);
    ExistingImagePointerType.assign(InitialBound, 0u);
    Decorations.resize(InitialBound);
    SplitPointers.resize(InitialBound);
    FunctionTypeOfFunction.assign(InitialBound, 0u);
    FunctionTypeInstructionIndex.assign(InitialBound, SIZE_MAX);

    for (size_t instructionIndex = 0; instructionIndex < Instructions.size(); ++instructionIndex)
    {
        const InstructionSpan& instruction = Instructions[instructionIndex];
        const uint32_t* instructionWords = Words.data() + instruction.Start;
        if (instruction.Opcode == Spirv::kOpTypeImage && instruction.WordCount >= 8u &&
            instructionWords[1] < InitialBound)
        {
            ImageTypes[instructionWords[1]] = {true, instructionWords[6] == 1u};
        }
        else if (instruction.Opcode == Spirv::kOpTypeSampler && instruction.WordCount >= 2u &&
                 instructionWords[1] < InitialBound)
        {
            ExistingSamplerTypeId = instructionWords[1];
        }
        else if (instruction.Opcode == Spirv::kOpTypeSampledImage && instruction.WordCount >= 3u &&
                 instructionWords[1] < InitialBound && instructionWords[2] < InitialBound)
        {
            SampledImageToImage[instructionWords[1]] = instructionWords[2];
        }
        else if (instruction.Opcode == Spirv::kOpTypePointer && instruction.WordCount >= 4u &&
                 instructionWords[1] < InitialBound && instructionWords[3] < InitialBound)
        {
            PointerTypes[instructionWords[1]] = {true, instructionWords[2], instructionWords[3]};
            if (instructionWords[2] == Spirv::kStorageClassUniformConstant)
            {
                if (ImageTypes[instructionWords[3]].Valid && ExistingImagePointerType[instructionWords[3]] == 0u)
                {
                    ExistingImagePointerType[instructionWords[3]] = instructionWords[1];
                }
                if (ExistingSamplerTypeId != 0u && instructionWords[3] == ExistingSamplerTypeId &&
                    ExistingSamplerPointerTypeId == 0u)
                {
                    ExistingSamplerPointerTypeId = instructionWords[1];
                }
            }
        }
        else if (instruction.Opcode == Spirv::kOpTypeFunction && instruction.WordCount >= 3u &&
                 instructionWords[1] < InitialBound)
        {
            FunctionTypeInstructionIndex[instructionWords[1]] = instructionIndex;
        }
        else if (instruction.Opcode == Spirv::kOpDecorate && instruction.WordCount >= 4u &&
                 instructionWords[1] < InitialBound)
        {
            if (instructionWords[2] == Spirv::kDecorationDescriptorSet)
            {
                Decorations[instructionWords[1]].HasSet = true;
                Decorations[instructionWords[1]].Set = instructionWords[3];
            }
            else if (instructionWords[2] == Spirv::kDecorationBinding)
            {
                Decorations[instructionWords[1]].HasBinding = true;
                Decorations[instructionWords[1]].Binding = instructionWords[3];
            }
        }
        else if (instruction.Opcode == Spirv::kOpFunction && instruction.WordCount >= 5u &&
                 instructionWords[2] < InitialBound && instructionWords[4] < InitialBound)
        {
            FunctionTypeOfFunction[instructionWords[2]] = instructionWords[4];
        }
    }

    if (ExistingSamplerTypeId != 0u && ExistingSamplerPointerTypeId == 0u)
    {
        for (uint32_t id = 0u; id < InitialBound; ++id)
        {
            if (PointerTypes[id].Valid && PointerTypes[id].StorageClass == Spirv::kStorageClassUniformConstant &&
                PointerTypes[id].Pointee == ExistingSamplerTypeId)
            {
                ExistingSamplerPointerTypeId = id;
                break;
            }
        }
    }
    return true;
}

bool SplitModulePlan::CollectSplitPointers()
{
    for (const InstructionSpan& instruction : Instructions)
    {
        const uint32_t* instructionWords = Words.data() + instruction.Start;
        if (instruction.Opcode == Spirv::kOpVariable && instruction.WordCount >= 4u &&
            instructionWords[3] == Spirv::kStorageClassUniformConstant && instructionWords[2] < InitialBound)
        {
            uint32_t sampledImageType = 0u;
            uint32_t imageType = 0u;
            bool isMultisampled = false;
            if (IsSplitSampledImagePointerType(instructionWords[1], sampledImageType, imageType, isMultisampled))
            {
                const uint32_t samplerVariableId = isMultisampled ? 0u : Bound++;
                if (!isMultisampled)
                {
                    NeedSamplerType = true;
                }
                SplitPointers[instructionWords[2]] = {true, sampledImageType, imageType, isMultisampled,
                                                      samplerVariableId};
                SplitGlobalVariables.push_back(instructionWords[2]);
            }
        }
        else if (instruction.Opcode == Spirv::kOpFunctionParameter && instruction.WordCount >= 3u &&
                 instructionWords[2] < InitialBound)
        {
            uint32_t sampledImageType = 0u;
            uint32_t imageType = 0u;
            bool isMultisampled = false;
            if (IsSplitSampledImagePointerType(instructionWords[1], sampledImageType, imageType, isMultisampled))
            {
                const uint32_t samplerParameterId = isMultisampled ? 0u : Bound++;
                if (!isMultisampled)
                {
                    NeedSamplerType = true;
                }
                SplitPointers[instructionWords[2]] = {true, sampledImageType, imageType, isMultisampled,
                                                      samplerParameterId};
            }
        }
    }

    if (SplitGlobalVariables.empty())
    {
        return false;
    }

    for (const InstructionSpan& instruction : Instructions)
    {
        if (instruction.Opcode != Spirv::kOpTypeFunction || instruction.WordCount < 3u)
        {
            continue;
        }
        for (uint32_t offset = 3u; offset < instruction.WordCount; ++offset)
        {
            uint32_t sampledImageType = 0u;
            uint32_t imageType = 0u;
            bool isMultisampled = false;
            if (IsSplitSampledImagePointerType(Words[instruction.Start + offset], sampledImageType, imageType,
                                               isMultisampled) &&
                !isMultisampled)
            {
                NeedSamplerType = true;
            }
        }
    }
    return true;
}

SplitAnalysisStatus SplitModulePlan::ClassifyLoadsAndImages()
{
    SampledImageLoads.resize(InitialBound);
    OpImageSourceLoad.assign(InitialBound, 0u);

    bool inFunction = false;
    bool unsupportedShape = false;
    for (const InstructionSpan& instruction : Instructions)
    {
        if (instruction.Opcode == Spirv::kOpFunction)
        {
            inFunction = true;
            continue;
        }
        if (instruction.Opcode == Spirv::kOpFunctionEnd)
        {
            inFunction = false;
            continue;
        }
        if (!inFunction)
        {
            continue;
        }
        const uint32_t* instructionWords = Words.data() + instruction.Start;
        if (instruction.Opcode == Spirv::kOpLoad && instruction.WordCount >= 4u && instructionWords[2] != 0u &&
            instructionWords[2] < InitialBound && instructionWords[3] < InitialBound &&
            SplitPointers[instructionWords[3]].Active)
        {
            const SplitPointerInfo& splitPointer = SplitPointers[instructionWords[3]];
            if (instructionWords[1] != splitPointer.SampledImageType)
            {
                return SplitAnalysisStatus::Malformed;
            }
            SampledImageLoads[instructionWords[2]] = {true,
                                                      instructionWords[3],
                                                      splitPointer.SampledImageType,
                                                      splitPointer.ImageType,
                                                      splitPointer.IsMultisampled,
                                                      false,
                                                      false,
                                                      0u,
                                                      0u};
        }
        else if (instruction.Opcode == Spirv::kOpImage && instruction.WordCount >= 4u &&
                 instructionWords[2] < InitialBound && instructionWords[3] < InitialBound &&
                 SampledImageLoads[instructionWords[3]].Active)
        {
            SampledImageLoads[instructionWords[3]].UsedByOpImage = true;
            OpImageSourceLoad[instructionWords[2]] = instructionWords[3];
        }
        else if (instruction.Opcode == Spirv::kOpFunctionCall)
        {
            if (instruction.WordCount < 4u || instructionWords[3] >= InitialBound)
            {
                return SplitAnalysisStatus::Malformed;
            }
            const uint32_t calleeFunctionType = FunctionTypeOfFunction[instructionWords[3]];
            const size_t functionTypeIndex =
                calleeFunctionType < InitialBound ? FunctionTypeInstructionIndex[calleeFunctionType] : SIZE_MAX;
            if (functionTypeIndex >= Instructions.size())
            {
                return SplitAnalysisStatus::Malformed;
            }
            const InstructionSpan& functionTypeInstruction = Instructions[functionTypeIndex];
            const uint32_t argumentCount = instruction.WordCount - 4u;
            if (3u + argumentCount > functionTypeInstruction.WordCount)
            {
                return SplitAnalysisStatus::Malformed;
            }
            for (uint32_t argument = 0u; argument < argumentCount; ++argument)
            {
                const uint32_t parameterType = Words[functionTypeInstruction.Start + 3u + argument];
                const uint32_t argumentId = instructionWords[4u + argument];
                uint32_t sampledImageType = 0u;
                uint32_t imageType = 0u;
                bool isMultisampled = false;
                if (IsSplitSampledImagePointerType(parameterType, sampledImageType, imageType, isMultisampled))
                {
                    if (argumentId == 0u || argumentId >= InitialBound)
                    {
                        return SplitAnalysisStatus::Malformed;
                    }
                    if (!SplitPointers[argumentId].Active)
                    {
                        unsupportedShape = true;
                    }
                }
                else if (argumentId < InitialBound && SampledImageLoads[argumentId].Active)
                {
                    SampledImageLoads[argumentId].UsedAsSampledImage = true;
                }
            }
        }
        else
        {
            for (uint32_t offset = 1u; offset < instruction.WordCount; ++offset)
            {
                const uint32_t operand = instructionWords[offset];
                if (operand < InitialBound && SampledImageLoads[operand].Active)
                {
                    SampledImageLoads[operand].UsedAsSampledImage = true;
                }
            }
        }
    }
    if (unsupportedShape)
    {
        return SplitAnalysisStatus::Unsupported;
    }

    // Confirm every function-body use of a deleted OpImage result sits at a known image operand slot.
    inFunction = false;
    for (const InstructionSpan& instruction : Instructions)
    {
        if (instruction.Opcode == Spirv::kOpFunction)
        {
            inFunction = true;
            continue;
        }
        if (instruction.Opcode == Spirv::kOpFunctionEnd)
        {
            inFunction = false;
            continue;
        }
        if (!inFunction || instruction.Opcode == Spirv::kOpImage)
        {
            continue;
        }
        const uint32_t imageOffset = ImageOperandWordOffset(instruction.Opcode);
        for (uint32_t offset = 1u; offset < instruction.WordCount; ++offset)
        {
            const uint32_t operand = Words[instruction.Start + offset];
            if (operand >= InitialBound || OpImageSourceLoad[operand] == 0u)
            {
                continue;
            }
            const bool handledBySlot = imageOffset != 0u && offset == imageOffset;
            const bool handledByCall = instruction.Opcode == Spirv::kOpFunctionCall && offset >= 4u;
            if (!handledBySlot && !handledByCall)
            {
                return SplitAnalysisStatus::Unsupported;
            }
        }
    }

    ImageReplacement.assign(InitialBound, 0u);
    for (uint32_t loadId = 0u; loadId < InitialBound; ++loadId)
    {
        SampledImageLoadInfo& load = SampledImageLoads[loadId];
        if (!load.Active || !load.UsedAsSampledImage)
        {
            continue;
        }
        if (load.IsMultisampled || SplitPointers[load.SourcePointer].SamplerPointerId == 0u)
        {
            return SplitAnalysisStatus::Unsupported;
        }
        load.SynthImageId = Bound++;
        load.SynthSamplerId = Bound++;
    }
    for (uint32_t imageId = 0u; imageId < InitialBound; ++imageId)
    {
        const uint32_t sourceLoad = OpImageSourceLoad[imageId];
        if (sourceLoad != 0u)
        {
            ImageReplacement[imageId] =
                SampledImageLoads[sourceLoad].UsedAsSampledImage ? SampledImageLoads[sourceLoad].SynthImageId
                                                                 : sourceLoad;
        }
    }
    return SplitAnalysisStatus::Ready;
}

bool SplitModulePlan::PrepareTypesAndSignatures()
{
    SamplerTypeId = ExistingSamplerTypeId;
    SamplerPointerTypeId = ExistingSamplerPointerTypeId;
    if (NeedSamplerType)
    {
        if (SamplerTypeId == 0u)
        {
            SamplerTypeId = Bound++;
            EmitNewSamplerType = true;
        }
        if (SamplerPointerTypeId == 0u)
        {
            SamplerPointerTypeId = Bound++;
            EmitNewSamplerPointerType = true;
        }
    }

    ImagePointerTypeForImage.assign(InitialBound, 0u);
    EmitNewImagePointerType.assign(InitialBound, false);
    HoistImagePointerType.assign(InitialBound, false);
    for (uint32_t id = 0u; id < InitialBound; ++id)
    {
        if (SplitPointers[id].Active)
        {
            (void)EnsureImagePointerType(SplitPointers[id].ImageType);
        }
    }
    for (const InstructionSpan& instruction : Instructions)
    {
        if (instruction.Opcode != Spirv::kOpTypeFunction)
        {
            continue;
        }
        if (instruction.WordCount < 3u)
        {
            return false;
        }
        for (uint32_t offset = 3u; offset < instruction.WordCount; ++offset)
        {
            uint32_t sampledImageType = 0u;
            uint32_t imageType = 0u;
            bool isMultisampled = false;
            if (IsSplitSampledImagePointerType(Words[instruction.Start + offset], sampledImageType, imageType,
                                               isMultisampled))
            {
                (void)EnsureImagePointerType(imageType);
            }
        }
    }

    // Deduplicate OpTypeFunction after parameter expansion so no two declarations share a signature.
    std::vector<RewrittenFunctionType> seenFunctionTypes;
    FunctionTypeRemap.assign(InitialBound, 0u);
    RewrittenFunctionTypeWords.resize(InitialBound);
    for (const InstructionSpan& instruction : Instructions)
    {
        if (instruction.Opcode != Spirv::kOpTypeFunction)
        {
            continue;
        }
        if (instruction.WordCount < 3u)
        {
            return false;
        }
        const uint32_t functionTypeId = Words[instruction.Start + 1u];
        if (functionTypeId == 0u || functionTypeId >= InitialBound)
        {
            return false;
        }
        if (FunctionTypeRemap[functionTypeId] != 0u || !RewrittenFunctionTypeWords[functionTypeId].empty())
        {
            return false;
        }
        std::vector<uint32_t> signature;
        signature.push_back(Words[instruction.Start + 2u]);
        for (uint32_t offset = 3u; offset < instruction.WordCount; ++offset)
        {
            const uint32_t parameterType = Words[instruction.Start + offset];
            uint32_t sampledImageType = 0u;
            uint32_t imageType = 0u;
            bool isMultisampled = false;
            if (IsSplitSampledImagePointerType(parameterType, sampledImageType, imageType, isMultisampled))
            {
                signature.push_back(ImagePointerTypeForImage[imageType]);
                if (!isMultisampled)
                {
                    signature.push_back(SamplerPointerTypeId);
                }
            }
            else
            {
                signature.push_back(parameterType);
            }
        }

        uint32_t existingCanonical = 0u;
        for (const RewrittenFunctionType& seen : seenFunctionTypes)
        {
            if (seen.Signature == signature)
            {
                existingCanonical = seen.Id;
                break;
            }
        }
        if (existingCanonical != 0u)
        {
            FunctionTypeRemap[functionTypeId] = existingCanonical;
        }
        else
        {
            seenFunctionTypes.push_back({functionTypeId, signature});
            std::vector<uint32_t> encoded;
            encoded.reserve(2u + signature.size());
            encoded.push_back(MakeInstructionWord(static_cast<uint32_t>(2u + signature.size()),
                                                  Spirv::kOpTypeFunction));
            encoded.push_back(functionTypeId);
            encoded.insert(encoded.end(), signature.begin(), signature.end());
            RewrittenFunctionTypeWords[functionTypeId] = std::move(encoded);
        }
    }
    return true;
}

std::vector<uint32_t> SplitModulePlan::Emit(uint32_t samplerBindingOffset) const
{
    size_t typesStartIndex = Instructions.size();
    for (size_t instructionIndex = 0; instructionIndex < Instructions.size(); ++instructionIndex)
    {
        if (IsGlobalTypesSectionOpcode(Instructions[instructionIndex].Opcode) ||
            Instructions[instructionIndex].Opcode == Spirv::kOpFunction)
        {
            typesStartIndex = instructionIndex;
            break;
        }
    }

    std::vector<uint32_t> out;
    out.reserve(Words.size() + SplitGlobalVariables.size() * 16u);
    out.insert(out.end(), Words.begin(), Words.begin() + Spirv::kHeaderWords);

    bool emittedHeaderAdditions = false;
    bool emittingFunction = false;
    for (size_t instructionIndex = 0; instructionIndex < Instructions.size(); ++instructionIndex)
    {
        const InstructionSpan& instruction = Instructions[instructionIndex];
        const uint32_t* instructionWords = Words.data() + instruction.Start;

        if (instructionIndex == typesStartIndex && !emittedHeaderAdditions)
        {
            emittedHeaderAdditions = true;
            for (const uint32_t variableId : SplitGlobalVariables)
            {
                const uint32_t samplerVariableId = SplitPointers[variableId].SamplerPointerId;
                if (samplerVariableId == 0u)
                {
                    continue;
                }
                const VariableDecorations& decoration = Decorations[variableId];
                if (decoration.HasSet)
                {
                    out.push_back(MakeInstructionWord(4u, Spirv::kOpDecorate));
                    out.push_back(samplerVariableId);
                    out.push_back(Spirv::kDecorationDescriptorSet);
                    out.push_back(decoration.Set);
                }
                if (decoration.HasBinding)
                {
                    out.push_back(MakeInstructionWord(4u, Spirv::kOpDecorate));
                    out.push_back(samplerVariableId);
                    out.push_back(Spirv::kDecorationBinding);
                    out.push_back(decoration.Binding + samplerBindingOffset);
                }
            }
            if (NeedSamplerType)
            {
                out.push_back(MakeInstructionWord(2u, Spirv::kOpTypeSampler));
                out.push_back(SamplerTypeId);
                out.push_back(MakeInstructionWord(4u, Spirv::kOpTypePointer));
                out.push_back(SamplerPointerTypeId);
                out.push_back(Spirv::kStorageClassUniformConstant);
                out.push_back(SamplerTypeId);
            }
        }

        if ((instruction.Opcode == Spirv::kOpName || IsAnnotationOpcode(instruction.Opcode)) &&
            instruction.WordCount >= 2u && instructionWords[1] < InitialBound &&
            ImageReplacement[instructionWords[1]] != 0u)
        {
            continue;
        }

        if (instruction.Opcode == Spirv::kOpEntryPoint && instruction.WordCount >= 4u)
        {
            const uint32_t interfaceStart = EntryPointInterfaceOffset(Words, instruction);
            std::vector<uint32_t> extraSamplers;
            for (uint32_t offset = interfaceStart; offset < instruction.WordCount; ++offset)
            {
                const uint32_t interfaceId = instructionWords[offset];
                if (interfaceId < InitialBound && SplitPointers[interfaceId].Active &&
                    SplitPointers[interfaceId].SamplerPointerId != 0u)
                {
                    extraSamplers.push_back(SplitPointers[interfaceId].SamplerPointerId);
                }
            }
            if (extraSamplers.empty())
            {
                AppendInstruction(out, Words, instruction);
            }
            else
            {
                out.push_back(MakeInstructionWord(instruction.WordCount + static_cast<uint32_t>(extraSamplers.size()),
                                                  Spirv::kOpEntryPoint));
                out.insert(out.end(), instructionWords + 1u, instructionWords + instruction.WordCount);
                out.insert(out.end(), extraSamplers.begin(), extraSamplers.end());
            }
            continue;
        }

        if (instruction.Opcode == Spirv::kOpTypeSampler)
        {
            if (instruction.WordCount < 2u || instructionWords[1] == 0u || instructionWords[1] >= InitialBound)
            {
                return {};
            }
            if (NeedSamplerType && !EmitNewSamplerType && instructionWords[1] == SamplerTypeId)
            {
                continue;
            }
        }
        if (instruction.Opcode == Spirv::kOpTypePointer)
        {
            if (instruction.WordCount < 4u || instructionWords[1] == 0u || instructionWords[1] >= InitialBound ||
                instructionWords[3] == 0u || instructionWords[3] >= InitialBound)
            {
                return {};
            }
            if (NeedSamplerType && !EmitNewSamplerPointerType && instructionWords[1] == SamplerPointerTypeId)
            {
                continue;
            }
            if (HoistImagePointerType[instructionWords[1]])
            {
                continue;
            }
        }

        if (instruction.Opcode == Spirv::kOpTypeImage)
        {
            if (instruction.WordCount < 8u || instructionWords[1] == 0u || instructionWords[1] >= InitialBound)
            {
                return {};
            }
            AppendInstruction(out, Words, instruction);
            const uint32_t imageType = instructionWords[1];
            const uint32_t imagePointerType = ImagePointerTypeForImage[imageType];
            if (imagePointerType != 0u &&
                (EmitNewImagePointerType[imageType] ||
                 (imagePointerType < HoistImagePointerType.size() && HoistImagePointerType[imagePointerType])))
            {
                out.push_back(MakeInstructionWord(4u, Spirv::kOpTypePointer));
                out.push_back(imagePointerType);
                out.push_back(Spirv::kStorageClassUniformConstant);
                out.push_back(imageType);
            }
            continue;
        }

        if (instruction.Opcode == Spirv::kOpTypeFunction)
        {
            if (instruction.WordCount < 3u || instructionWords[1] == 0u || instructionWords[1] >= InitialBound)
            {
                return {};
            }
            if (FunctionTypeRemap[instructionWords[1]] == 0u)
            {
                out.insert(out.end(), RewrittenFunctionTypeWords[instructionWords[1]].begin(),
                           RewrittenFunctionTypeWords[instructionWords[1]].end());
            }
            continue;
        }

        if (!emittingFunction && instruction.Opcode == Spirv::kOpVariable && instruction.WordCount >= 4u &&
            instructionWords[2] < InitialBound && SplitPointers[instructionWords[2]].Active)
        {
            const SplitPointerInfo& splitPointer = SplitPointers[instructionWords[2]];
            out.push_back(MakeInstructionWord(4u, Spirv::kOpVariable));
            out.push_back(ImagePointerTypeForImage[splitPointer.ImageType]);
            out.push_back(instructionWords[2]);
            out.push_back(Spirv::kStorageClassUniformConstant);
            if (splitPointer.SamplerPointerId != 0u)
            {
                out.push_back(MakeInstructionWord(4u, Spirv::kOpVariable));
                out.push_back(SamplerPointerTypeId);
                out.push_back(splitPointer.SamplerPointerId);
                out.push_back(Spirv::kStorageClassUniformConstant);
            }
            continue;
        }

        if (instruction.Opcode == Spirv::kOpFunction && instruction.WordCount >= 5u)
        {
            emittingFunction = true;
            const uint32_t canonicalFunctionType =
                (instructionWords[4] < InitialBound && FunctionTypeRemap[instructionWords[4]] != 0u)
                    ? FunctionTypeRemap[instructionWords[4]]
                    : instructionWords[4];
            out.insert(out.end(), instructionWords, instructionWords + 4u);
            out.push_back(canonicalFunctionType);
            continue;
        }

        if (instruction.Opcode == Spirv::kOpFunctionEnd)
        {
            emittingFunction = false;
            AppendInstruction(out, Words, instruction);
            continue;
        }

        if (!emittingFunction)
        {
            AppendInstruction(out, Words, instruction);
            continue;
        }

        if (instruction.Opcode == Spirv::kOpFunctionParameter && instruction.WordCount >= 3u &&
            instructionWords[2] < InitialBound && SplitPointers[instructionWords[2]].Active)
        {
            const SplitPointerInfo& splitPointer = SplitPointers[instructionWords[2]];
            out.push_back(MakeInstructionWord(3u, Spirv::kOpFunctionParameter));
            out.push_back(ImagePointerTypeForImage[splitPointer.ImageType]);
            out.push_back(instructionWords[2]);
            if (splitPointer.SamplerPointerId != 0u)
            {
                out.push_back(MakeInstructionWord(3u, Spirv::kOpFunctionParameter));
                out.push_back(SamplerPointerTypeId);
                out.push_back(splitPointer.SamplerPointerId);
            }
            continue;
        }

        if (instruction.Opcode == Spirv::kOpLoad && instruction.WordCount >= 4u && instructionWords[2] < InitialBound &&
            SampledImageLoads[instructionWords[2]].Active)
        {
            const SampledImageLoadInfo& load = SampledImageLoads[instructionWords[2]];
            if (!load.UsedAsSampledImage)
            {
                out.push_back(instructionWords[0]);
                out.push_back(load.ImageType);
                out.push_back(instructionWords[2]);
                out.insert(out.end(), instructionWords + 3u, instructionWords + instruction.WordCount);
            }
            else
            {
                out.push_back(instructionWords[0]);
                out.push_back(load.ImageType);
                out.push_back(load.SynthImageId);
                out.push_back(load.SourcePointer);
                out.insert(out.end(), instructionWords + 4u, instructionWords + instruction.WordCount);

                out.push_back(instructionWords[0]);
                out.push_back(SamplerTypeId);
                out.push_back(load.SynthSamplerId);
                out.push_back(SplitPointers[load.SourcePointer].SamplerPointerId);
                out.insert(out.end(), instructionWords + 4u, instructionWords + instruction.WordCount);

                out.push_back(MakeInstructionWord(5u, Spirv::kOpSampledImage));
                out.push_back(load.SampledImageType);
                out.push_back(instructionWords[2]);
                out.push_back(load.SynthImageId);
                out.push_back(load.SynthSamplerId);
            }
            continue;
        }

        if (instruction.Opcode == Spirv::kOpImage && instruction.WordCount >= 4u &&
            instructionWords[2] < InitialBound && ImageReplacement[instructionWords[2]] != 0u)
        {
            continue;
        }

        if (instruction.Opcode == Spirv::kOpFunctionCall)
        {
            if (instruction.WordCount < 4u || instructionWords[3] >= InitialBound)
            {
                return {};
            }
            const uint32_t calleeFunctionType = FunctionTypeOfFunction[instructionWords[3]];
            if (calleeFunctionType >= FunctionTypeInstructionIndex.size())
            {
                return {};
            }
            const size_t functionTypeIndex = FunctionTypeInstructionIndex[calleeFunctionType];
            if (functionTypeIndex >= Instructions.size())
            {
                return {};
            }
            const InstructionSpan& functionTypeInstruction = Instructions[functionTypeIndex];
            const uint32_t argumentCount = instruction.WordCount - 4u;
            if (3u + argumentCount > functionTypeInstruction.WordCount)
            {
                return {};
            }
            std::vector<uint32_t> callArguments;
            callArguments.reserve(argumentCount + 2u);
            for (uint32_t argument = 0u; argument < argumentCount; ++argument)
            {
                uint32_t argumentId = instructionWords[4u + argument];
                if (argumentId < InitialBound && ImageReplacement[argumentId] != 0u)
                {
                    argumentId = ImageReplacement[argumentId];
                }
                callArguments.push_back(argumentId);
                uint32_t sampledImageType = 0u;
                uint32_t imageType = 0u;
                bool isMultisampled = false;
                if (IsSplitSampledImagePointerType(Words[functionTypeInstruction.Start + 3u + argument],
                                                   sampledImageType, imageType, isMultisampled))
                {
                    if (argumentId >= SplitPointers.size() || !SplitPointers[argumentId].Active)
                    {
                        return {};
                    }
                    if (!isMultisampled)
                    {
                        callArguments.push_back(SplitPointers[argumentId].SamplerPointerId);
                    }
                }
            }
            out.push_back(MakeInstructionWord(static_cast<uint32_t>(4u + callArguments.size()),
                                              Spirv::kOpFunctionCall));
            out.insert(out.end(), instructionWords + 1u, instructionWords + 4u);
            out.insert(out.end(), callArguments.begin(), callArguments.end());
            continue;
        }

        const uint32_t imageOffset = ImageOperandWordOffset(instruction.Opcode);
        if (imageOffset != 0u && imageOffset < instruction.WordCount && instructionWords[imageOffset] < InitialBound &&
            ImageReplacement[instructionWords[imageOffset]] != 0u)
        {
            for (uint32_t offset = 0u; offset < instruction.WordCount; ++offset)
            {
                out.push_back(offset == imageOffset ? ImageReplacement[instructionWords[offset]]
                                                    : instructionWords[offset]);
            }
            continue;
        }

        AppendInstruction(out, Words, instruction);
    }

    out[Spirv::kBoundWordIndex] = Bound;
    return out;
}

bool IsBufferNonReadableDecoration(std::span<const uint32_t> words, const InstructionSpan& instruction,
                                   const std::vector<bool>& isBufferVariable,
                                   const std::vector<bool>& isBufferBlockType)
{
    const uint32_t* instructionWords = words.data() + instruction.Start;
    if (instruction.Opcode == Spirv::kOpDecorate && instruction.WordCount >= 3u &&
        instructionWords[2] == Spirv::kDecorationNonReadable)
    {
        return instructionWords[1] < isBufferVariable.size() && isBufferVariable[instructionWords[1]];
    }
    if (instruction.Opcode == Spirv::kOpMemberDecorate && instruction.WordCount >= 4u &&
        instructionWords[3] == Spirv::kDecorationNonReadable)
    {
        return instructionWords[1] < isBufferBlockType.size() && isBufferBlockType[instructionWords[1]];
    }
    return false;
}

bool NeedsRewrite(std::span<const uint32_t> words)
{
    bool needs = false;
    ForEachSpirvInstruction(words, [&needs](uint32_t opcode, std::span<const uint32_t> operands) {
        if (opcode == Spirv::kOpTypeSampledImage ||
            (opcode == Spirv::kOpDecorate && operands.size() >= 2 && operands[1] == Spirv::kDecorationNonReadable) ||
            (opcode == Spirv::kOpMemberDecorate && operands.size() >= 3 &&
             operands[2] == Spirv::kDecorationNonReadable) ||
            AtomicValueOperandOffsets(opcode).first != 0u)
        {
            needs = true;
            return false;
        }
        return true;
    });
    return needs;
}

RewritePassResult SplitCombinedImageSamplers(std::span<const uint32_t> words, uint32_t samplerBindingOffset)
{
    SplitModulePlan plan{};
    plan.Words = words;
    if (!plan.CollectDeclarations())
    {
        return {RewritePassStatus::Refused, {}};
    }
    if (!plan.CollectSplitPointers())
    {
        return {RewritePassStatus::Unchanged, {}};
    }
    const SplitAnalysisStatus classifyStatus = plan.ClassifyLoadsAndImages();
    if (classifyStatus == SplitAnalysisStatus::Unsupported)
    {
        return {RewritePassStatus::Unchanged, {}};
    }
    if (classifyStatus == SplitAnalysisStatus::Malformed || !plan.PrepareTypesAndSignatures())
    {
        return {RewritePassStatus::Refused, {}};
    }
    std::vector<uint32_t> emitted = plan.Emit(samplerBindingOffset);
    if (emitted.empty())
    {
        return {RewritePassStatus::Refused, {}};
    }
    return {RewritePassStatus::Rewritten, std::move(emitted)};
}

std::vector<uint32_t> StripStorageBufferNonReadable(std::span<const uint32_t> words)
{
    std::vector<InstructionSpan> instructions;
    if (!CollectInstructions(words, instructions))
    {
        return {};
    }

    const uint32_t bound = words[Spirv::kBoundWordIndex];
    if (bound == 0u)
    {
        return {};
    }

    std::vector<uint32_t> pointerPointee(bound, 0u);
    std::vector<bool> isBufferVariable(bound, false);
    std::vector<bool> isBufferBlockType(bound, false);
    for (const InstructionSpan& instruction : instructions)
    {
        const uint32_t* instructionWords = words.data() + instruction.Start;
        if (instruction.Opcode == Spirv::kOpTypePointer && instruction.WordCount >= 4u && instructionWords[1] < bound &&
            instructionWords[3] < bound &&
            (instructionWords[2] == Spirv::kStorageClassUniform ||
             instructionWords[2] == Spirv::kStorageClassStorageBuffer))
        {
            pointerPointee[instructionWords[1]] = instructionWords[3];
        }
        else if (instruction.Opcode == Spirv::kOpVariable && instruction.WordCount >= 4u &&
                 instructionWords[2] < bound &&
                 (instructionWords[3] == Spirv::kStorageClassUniform ||
                  instructionWords[3] == Spirv::kStorageClassStorageBuffer))
        {
            isBufferVariable[instructionWords[2]] = true;
            if (instructionWords[1] < bound)
            {
                const uint32_t pointee = pointerPointee[instructionWords[1]];
                if (pointee != 0u && pointee < isBufferBlockType.size())
                {
                    isBufferBlockType[pointee] = true;
                }
            }
        }
    }

    bool anyRemoved = false;
    for (const InstructionSpan& instruction : instructions)
    {
        if (IsBufferNonReadableDecoration(words, instruction, isBufferVariable, isBufferBlockType))
        {
            anyRemoved = true;
            break;
        }
    }
    if (!anyRemoved)
    {
        return {};
    }

    std::vector<uint32_t> out;
    out.reserve(words.size());
    out.insert(out.end(), words.begin(), words.begin() + Spirv::kHeaderWords);
    for (const InstructionSpan& instruction : instructions)
    {
        if (IsBufferNonReadableDecoration(words, instruction, isBufferVariable, isBufferBlockType))
        {
            continue;
        }
        AppendInstruction(out, words, instruction);
    }
    return out;
}

std::vector<uint32_t> CopyAtomicOperandsIntoBlock(std::span<const uint32_t> words)
{
    std::vector<InstructionSpan> instructions;
    if (!CollectInstructions(words, instructions))
    {
        return {};
    }

    const uint32_t initialBound = words[Spirv::kBoundWordIndex];
    if (initialBound == 0u)
    {
        return {};
    }

    std::vector<bool> isConstant(initialBound, false);
    for (const InstructionSpan& instruction : instructions)
    {
        if (IsConstantOpcode(instruction.Opcode) && instruction.WordCount >= 3u &&
            words[instruction.Start + 2u] < initialBound)
        {
            isConstant[words[instruction.Start + 2u]] = true;
        }
    }

    uint32_t bound = initialBound;
    std::vector<uint32_t> out;
    out.reserve(words.size() + 32u);
    out.insert(out.end(), words.begin(), words.begin() + Spirv::kHeaderWords);

    for (const InstructionSpan& instruction : instructions)
    {
        const auto [offset0, offset1] = AtomicValueOperandOffsets(instruction.Opcode);
        if (offset0 == 0u || instruction.WordCount <= offset0)
        {
            AppendInstruction(out, words, instruction);
            continue;
        }

        const uint32_t* instructionWords = words.data() + instruction.Start;
        const uint32_t resultType = instructionWords[1];
        uint32_t replaced0 = 0u;
        uint32_t replaced1 = 0u;
        for (const uint32_t offset : {offset0, offset1})
        {
            if (offset == 0u || offset >= instruction.WordCount)
            {
                continue;
            }
            const uint32_t valueId = instructionWords[offset];
            if (valueId < initialBound && isConstant[valueId])
            {
                continue;
            }
            const uint32_t copyId = bound++;
            out.push_back(MakeInstructionWord(4u, Spirv::kOpCopyObject));
            out.push_back(resultType);
            out.push_back(copyId);
            out.push_back(valueId);
            if (offset == offset0)
            {
                replaced0 = copyId;
            }
            else
            {
                replaced1 = copyId;
            }
        }

        for (uint32_t offset = 0u; offset < instruction.WordCount; ++offset)
        {
            if (offset == offset0 && replaced0 != 0u)
            {
                out.push_back(replaced0);
            }
            else if (offset == offset1 && replaced1 != 0u)
            {
                out.push_back(replaced1);
            }
            else
            {
                out.push_back(instructionWords[offset]);
            }
        }
    }

    if (bound == initialBound)
    {
        return {};
    }
    out[Spirv::kBoundWordIndex] = bound;
    return out;
}

} // namespace

std::vector<uint32_t> WebGpuSpirvRewriter::PrepareForWgpu(std::span<const uint32_t> words,
                                                          uint32_t samplerBindingOffset)
{
    if (words.size() < Spirv::kHeaderWords)
    {
        return {};
    }
    // Safety limit, not a SPIR-V rule: lookup tables size from headerBound, so a module whose
    // bound exceeds its word count is left unrewritten and handed directly to the backend.
    const uint32_t headerBound = words[Spirv::kBoundWordIndex];
    if (headerBound == 0u || headerBound > words.size() || !NeedsRewrite(words))
    {
        return {};
    }

    std::vector<uint32_t> current;
    std::span<const uint32_t> active = words;

    RewritePassResult split = SplitCombinedImageSamplers(active, samplerBindingOffset);
    if (split.Status == RewritePassStatus::Refused)
    {
        return {};
    }
    if (split.Status == RewritePassStatus::Rewritten)
    {
        current = std::move(split.Words);
        active = current;
    }
    if (std::vector<uint32_t> stripped = StripStorageBufferNonReadable(active); !stripped.empty())
    {
        current = std::move(stripped);
        active = current;
    }
    if (std::vector<uint32_t> copied = CopyAtomicOperandsIntoBlock(active); !copied.empty())
    {
        current = std::move(copied);
    }
    return current;
}

} // namespace GameEngine::Rendering
