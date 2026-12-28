#include "MetalIndirectCountEncoder.h"

#include "../MetalDevice.h"

#include "Logger/Logger.h"

#include <cstring>

namespace GameEngine
{
namespace Rendering
{

namespace
{
MetalIndirectCountSegment MakeSegment(const MetalIndirectCountEncoder::Draw& draw, uint32_t firstRecord, uint32_t count)
{
    MetalIndirectCountSegment segment{};
    segment.RecordsAddress = draw.Records->buffer->gpuAddress() + draw.RecordsOffset +
                             static_cast<uint64_t>(firstRecord) * draw.RecordStride;
    segment.CountAddress = draw.Count->buffer->gpuAddress() + draw.CountOffset;
    segment.IndexBufferAddress = draw.Indices->gpuAddress();
    segment.MaxDrawCount = draw.MaxDrawCount;
    segment.FirstRecord = firstRecord;
    segment.CommandCount = count;
    segment.RecordStride = draw.RecordStride;
    segment.IndexType = static_cast<uint32_t>(draw.IndexType);
    segment.PrimitiveType = static_cast<uint32_t>(draw.PrimitiveType);
    return segment;
}
} // namespace

MetalIndirectCountEncoder::MetalIndirectCountEncoder(MetalDevice& device)
    : m_Device(device), m_Resources(device.GetIndirectCountResources())
{
    MTL::Device* mtlDevice = device.GetMTLDevice();
    if (mtlDevice != nullptr)
    {
        m_TranslatedFence = mtlDevice->newFence();
        m_ConsumedFence = mtlDevice->newFence();
    }
}

MetalIndirectCountEncoder::~MetalIndirectCountEncoder()
{
    ReleaseArena();
    // Command buffers retain the fences they encode, so releasing here is safe
    // while one of them is still in flight.
    if (m_TranslatedFence != nullptr)
    {
        m_TranslatedFence->release();
    }
    if (m_ConsumedFence != nullptr)
    {
        m_ConsumedFence->release();
    }
}

void MetalIndirectCountEncoder::BeginCommandBuffer()
{
    ReleaseArena();
    m_State = TranslationState::None;
    m_Segments.clear();
    m_TranslationRecordSlots = 0;
    m_TranslationWholeDraws = 0;
    m_SkippedDraws = 0;
    m_SkippedRecordSlots = 0;
    m_EncoderExecutedCommands = false;
    m_CommandsAwaitConsumption = false;
}

void MetalIndirectCountEncoder::InvalidateTranslation()
{
    if (m_State == TranslationState::Open)
    {
        m_State = TranslationState::Sealed;
    }
}

void MetalIndirectCountEncoder::CloseTranslation()
{
    if (m_State == TranslationState::None)
    {
        return;
    }
    if (!m_Segments.empty())
    {
        const size_t bytes = m_Segments.size() * sizeof(MetalIndirectCountSegment);
        const MetalIndirectCommandArena::UploadRange segments = m_Arena->AllocateUpload(bytes);
        MetalIndirectCountTranslation translation{};
        if (segments.Buffer != nullptr)
        {
            std::memcpy(segments.Data, m_Segments.data(), bytes);
            translation.ThreadgroupCount[0] = static_cast<uint32_t>(m_Segments.size());
            translation.SegmentCount = static_cast<uint32_t>(m_Segments.size());
            translation.SegmentsAddress = segments.GpuAddress;
        }
        else
        {
            // The empty translation runs no command of the pass. A draw that
            // was cut short is already counted; its encoded records count here.
            m_SkippedDraws += m_TranslationWholeDraws;
            for (const MetalIndirectCountSegment& segment : m_Segments)
            {
                m_SkippedRecordSlots += segment.CommandCount;
            }
        }
        std::memcpy(m_Translation.Data, &translation, sizeof(translation));
    }
    m_Resources->NotePassRecordSlots(m_TranslationRecordSlots);
    m_Segments.clear();
    m_TranslationRecordSlots = 0;
    m_TranslationWholeDraws = 0;
    m_State = TranslationState::None;
}

void MetalIndirectCountEncoder::PrepareRenderPass(MTL::CommandBuffer* commandBuffer, MTL::Fence* producerFence)
{
    if (m_State == TranslationState::Open)
    {
        return;
    }
    CloseTranslation();
    EncodeTranslation(commandBuffer, producerFence);
}

void MetalIndirectCountEncoder::EncodeTranslation(MTL::CommandBuffer* commandBuffer, MTL::Fence* producerFence)
{
    if (m_Resources == nullptr || m_TranslatedFence == nullptr ||
        m_ConsumedFence == nullptr)
    {
        return;
    }
    MTL::ComputePipelineState* pipeline = m_Resources->GetTranslatePipeline();
    if (pipeline == nullptr)
    {
        return;
    }
    if (m_Arena == nullptr)
    {
        m_Arena = m_Resources->AcquireArena();
        if (m_Arena == nullptr)
        {
            return;
        }
    }
    else
    {
        // Safe once the previous pass has passed its vertex stage: this
        // translation waits on m_ConsumedFence below before it writes.
        m_Arena->ReuseCommands();
    }
    m_Arena->ReserveCommands(m_Resources->GetMostPassRecordSlots());
    m_Translation = m_Arena->AllocateUpload(sizeof(MetalIndirectCountTranslation));
    if (m_Translation.Buffer == nullptr)
    {
        return;
    }
    const MetalIndirectCountTranslation empty{};
    std::memcpy(m_Translation.Data, &empty, sizeof(empty));

    MTL::ComputeCommandEncoder* encoder = commandBuffer->computeCommandEncoder(); // autoreleased
    if (encoder == nullptr)
    {
        Logger::Log::Error("MetalIndirectCountEncoder: failed to create the translate encoder");
        return;
    }
    static NS::String* const kLabel =
        NS::String::string("GE Indirect Count Translate", NS::UTF8StringEncoding)->retain();
    encoder->setLabel(kLabel);
    if (producerFence != nullptr)
    {
        encoder->waitForFence(producerFence);
    }
    if (m_CommandsAwaitConsumption)
    {
        encoder->waitForFence(m_ConsumedFence);
        m_CommandsAwaitConsumption = false;
    }
    m_Device.DeclareIndirectArgumentReads(encoder);
    encoder->setComputePipelineState(pipeline);
    encoder->setBuffer(m_Translation.Buffer, m_Translation.Offset, 0);
    encoder->dispatchThreadgroups(m_Translation.Buffer, m_Translation.Offset,
                                  MTL::Size(MetalIndirectCountResources::kTranslateThreads, 1, 1));
    encoder->updateFence(m_TranslatedFence);
    encoder->endEncoding();
#if GE_DEBUG_INSTRUMENTATION
    ++m_TranslationCount;
#endif
    m_State = TranslationState::Open;
}

void MetalIndirectCountEncoder::EncodeDraw(MTL::RenderCommandEncoder* encoder, const Draw& draw)
{
    if (m_State == TranslationState::None)
    {
        static bool s_Logged = false;
        if (!s_Logged)
        {
            Logger::Log::Error("MetalCommandList::DrawIndexedIndirectCount: no translation for this render pass "
                               "(indirect-count resources unavailable, or Metal refused the translation's memory); "
                               "the draw is skipped and counted in IDevice::GetSkippedIndirectDrawCount");
            s_Logged = true;
        }
        CountSkippedDraw(draw.MaxDrawCount);
        return;
    }
    if (!m_EncoderExecutedCommands)
    {
        // Metal may hoist a render encoder's fence waits to its start, which
        // is equally correct here: draws encoded before this one do not read
        // the translation.
        encoder->waitForFence(m_TranslatedFence, MTL::RenderStageVertex);
        m_EncoderExecutedCommands = true;
    }
    m_State = TranslationState::Sealed;
    m_TranslationRecordSlots += draw.MaxDrawCount;
    // One execute per page-sized run of records; the translation writes each
    // run's range, so runs past the count execute nothing.
    uint32_t firstRecord = 0;
    while (firstRecord < draw.MaxDrawCount)
    {
        const MetalIndirectCommandArena::CommandRange commands =
            m_Arena->AllocateCommands(draw.MaxDrawCount - firstRecord);
        if (commands.CommandBuffer == nullptr)
        {
            if (!EncodeRecordDraws(encoder, draw, firstRecord, draw.MaxDrawCount - firstRecord))
            {
                CountSkippedDraw(draw.MaxDrawCount - firstRecord);
                return;
            }
            break;
        }
        // Records from firstRecord on run nothing when Metal refuses memory;
        // the runs already encoded still draw.
        const MetalIndirectCommandArena::UploadRange range =
            m_Arena->AllocateUpload(sizeof(MTL::IndirectCommandBufferExecutionRange));
        if (range.Buffer == nullptr)
        {
            CountSkippedDraw(draw.MaxDrawCount - firstRecord);
            return;
        }
        // Overwritten by the translation; an empty range until then.
        const MTL::IndirectCommandBufferExecutionRange emptyRange{commands.FirstCommand, 0};
        std::memcpy(range.Data, &emptyRange, sizeof(emptyRange));

        MetalIndirectCountSegment segment = MakeSegment(draw, firstRecord, commands.CommandCount);
        segment.CommandBuffer = commands.CommandBuffer->gpuResourceID();
        segment.RangeAddress = range.GpuAddress;
        segment.FirstCommand = commands.FirstCommand;
        m_Segments.push_back(segment);

        encoder->executeCommandsInBuffer(commands.CommandBuffer, range.Buffer, range.Offset);
        firstRecord += commands.CommandCount;
    }
    if (draw.MaxDrawCount > 0)
    {
        ++m_TranslationWholeDraws;
    }
}

bool MetalIndirectCountEncoder::EncodeRecordDraws(MTL::RenderCommandEncoder* encoder, const Draw& draw,
                                                  uint32_t firstRecord, uint32_t count)
{
    constexpr size_t kArgumentsStride = sizeof(MTL::DrawIndexedPrimitivesIndirectArguments);
    const MetalIndirectCommandArena::UploadRange arguments = m_Arena->AllocateUpload(count * kArgumentsStride);
    if (arguments.Buffer == nullptr)
    {
        return false;
    }
    // Overwritten by the translation; draws of nothing until then.
    std::memset(arguments.Data, 0, count * kArgumentsStride);
    MetalIndirectCountSegment segment = MakeSegment(draw, firstRecord, count);
    segment.ArgumentsAddress = arguments.GpuAddress;
    m_Segments.push_back(segment);
    for (uint32_t i = 0; i < count; ++i)
    {
        encoder->drawIndexedPrimitives(draw.PrimitiveType, draw.IndexType, draw.Indices, 0, arguments.Buffer,
                                       arguments.Offset + i * kArgumentsStride);
    }
    return true;
}

void MetalIndirectCountEncoder::EndRenderEncoder(MTL::RenderCommandEncoder* encoder)
{
    if (!m_EncoderExecutedCommands)
    {
        return;
    }
    // Commands are consumed by the vertex stage; the next translation may
    // reuse their pages once it is done, while fragments still shade.
    encoder->updateFence(m_ConsumedFence, MTL::RenderStageVertex);
    m_EncoderExecutedCommands = false;
    m_CommandsAwaitConsumption = true;
}

void MetalIndirectCountEncoder::FinishCommandBuffer(MTL::CommandBuffer* commandBuffer)
{
    CloseTranslation();
    if (m_SkippedDraws != 0)
    {
        m_Device.AddSkippedIndirectDraws(m_SkippedDraws, m_SkippedRecordSlots);
        m_SkippedDraws = 0;
        m_SkippedRecordSlots = 0;
    }
    if (m_Arena != nullptr)
    {
        m_Arena->BindResidency(commandBuffer);
        // The handler keeps the pool alive past a device shutdown that races the command buffer's completion. It goes
        // to Metal as a block: the std::function overload would allocate its captures at each submit.
        std::shared_ptr<MetalIndirectCountResources> resources = m_Resources;
        MetalIndirectCommandArena* arena = m_Arena;
        commandBuffer->addCompletedHandler(^(MTL::CommandBuffer*) { resources->ReleaseArena(arena); });
        m_Arena = nullptr;
    }
    m_EncoderExecutedCommands = false;
    m_CommandsAwaitConsumption = false;
}

void MetalIndirectCountEncoder::CountSkippedDraw(uint64_t recordSlots)
{
    ++m_SkippedDraws;
    m_SkippedRecordSlots += recordSlots;
}

void MetalIndirectCountEncoder::ReleaseArena()
{
    if (m_Arena != nullptr)
    {
        m_Resources->ReleaseArena(m_Arena);
        m_Arena = nullptr;
    }
}

} // namespace Rendering
} // namespace GameEngine
