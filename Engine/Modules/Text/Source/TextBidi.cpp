#include "FontAtlas_Internal.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <utf8proc.h>

namespace GameEngine::Rendering::Text::Detail
{
namespace
{

constexpr uint8_t kMaxBidiDepth = 125;
constexpr size_t kNoIndex = static_cast<size_t>(-1);

struct CodepointEntry
{
    size_t ByteStart = 0;
    size_t ByteEnd = 0;
    uint32_t Codepoint = 0;
    utf8proc_bidi_class_t OrigClass = UTF8PROC_BIDI_CLASS_L;
    utf8proc_bidi_class_t Class = UTF8PROC_BIDI_CLASS_L;
    uint8_t Level = 0;
    size_t MatchingPdi = kNoIndex;
    size_t RunIndex = kNoIndex;
#if defined(GE_HAVE_HARFBUZZ)
    hb_script_t Script = HB_SCRIPT_INVALID;
#endif
};

struct LevelRun
{
    size_t NonBnStart = 0;
    size_t NonBnEnd = 0;
    uint8_t Level = 0;
    size_t NextRun = kNoIndex;
    bool HasPrev = false;
};

enum class OverrideKind : uint8_t
{
    Neutral = 0,
    LTR = 1,
    RTL = 2,
};

struct DirectionalStatus
{
    uint8_t Level = 0;
    OverrideKind Override = OverrideKind::Neutral;
    bool Isolate = false;
    size_t IsolateIndex = kNoIndex;
};

enum class StrongScanAction : uint8_t
{
    Continue = 0,
    Stop,
    FoundLtr,
    FoundRtl,
};

bool IsIsolateInitiator(utf8proc_bidi_class_t c)
{
    return c == UTF8PROC_BIDI_CLASS_LRI || c == UTF8PROC_BIDI_CLASS_RLI || c == UTF8PROC_BIDI_CLASS_FSI;
}

bool IsExplicitControl(utf8proc_bidi_class_t c)
{
    return c == UTF8PROC_BIDI_CLASS_LRE || c == UTF8PROC_BIDI_CLASS_LRO ||
           c == UTF8PROC_BIDI_CLASS_RLE || c == UTF8PROC_BIDI_CLASS_RLO ||
           c == UTF8PROC_BIDI_CLASS_PDF || c == UTF8PROC_BIDI_CLASS_PDI ||
           IsIsolateInitiator(c);
}

bool IsNeutralOrIsolate(utf8proc_bidi_class_t c)
{
    return c == UTF8PROC_BIDI_CLASS_B || c == UTF8PROC_BIDI_CLASS_S ||
           c == UTF8PROC_BIDI_CLASS_WS || c == UTF8PROC_BIDI_CLASS_ON ||
           c == UTF8PROC_BIDI_CLASS_PDI || IsIsolateInitiator(c);
}

bool IsL1Resettable(utf8proc_bidi_class_t c)
{
    return c == UTF8PROC_BIDI_CLASS_WS || c == UTF8PROC_BIDI_CLASS_BN ||
           c == UTF8PROC_BIDI_CLASS_PDI || IsIsolateInitiator(c) ||
           c == UTF8PROC_BIDI_CLASS_LRE || c == UTF8PROC_BIDI_CLASS_LRO ||
           c == UTF8PROC_BIDI_CLASS_RLE || c == UTF8PROC_BIDI_CLASS_RLO ||
           c == UTF8PROC_BIDI_CLASS_PDF;
}

utf8proc_bidi_class_t StrongForNeutral(utf8proc_bidi_class_t c)
{
    if (c == UTF8PROC_BIDI_CLASS_L)
        return UTF8PROC_BIDI_CLASS_L;
    if (c == UTF8PROC_BIDI_CLASS_R || c == UTF8PROC_BIDI_CLASS_EN || c == UTF8PROC_BIDI_CLASS_AN)
        return UTF8PROC_BIDI_CLASS_R;
    return UTF8PROC_BIDI_CLASS_ON;
}

utf8proc_bidi_class_t DirectionForLevel(uint8_t level)
{
    return (level & 1u) != 0 ? UTF8PROC_BIDI_CLASS_R : UTF8PROC_BIDI_CLASS_L;
}

uint8_t NextOddLevel(uint8_t level)
{
    return static_cast<uint8_t>((level + 1u) | 1u);
}

uint8_t NextEvenLevel(uint8_t level)
{
    return static_cast<uint8_t>((level + 2u) & ~1u);
}

bool IsAllAscii(std::string_view utf8)
{
    for (char ch : utf8)
    {
        if (static_cast<unsigned char>(ch) >= 0x80u)
            return false;
    }
    return true;
}

bool HasAsciiLetter(std::string_view utf8)
{
    for (char ch : utf8)
    {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
            return true;
    }
    return false;
}

utf8proc_bidi_class_t BidiClassOf(utf8proc_int32_t cp)
{
    // utf8proc gives unassigned code points class 0. Read them as L; the block defaults of DerivedBidiClass.txt (R, AL, ET) are not applied.
    const utf8proc_propval_t raw = utf8proc_get_property(cp)->bidi_class;
    return raw == 0 ? UTF8PROC_BIDI_CLASS_L : static_cast<utf8proc_bidi_class_t>(raw);
}

StrongScanAction ClassifyStrongStep(utf8proc_bidi_class_t c, size_t& ioIsolateDepth, bool stopAtUnmatchedPdi)
{
    if (stopAtUnmatchedPdi && c == UTF8PROC_BIDI_CLASS_B)
        return StrongScanAction::Stop;
    if (IsIsolateInitiator(c))
    {
        ++ioIsolateDepth;
        return StrongScanAction::Continue;
    }
    if (c == UTF8PROC_BIDI_CLASS_PDI)
    {
        if (ioIsolateDepth == 0)
            return stopAtUnmatchedPdi ? StrongScanAction::Stop : StrongScanAction::Continue;
        --ioIsolateDepth;
        return StrongScanAction::Continue;
    }
    if (ioIsolateDepth > 0)
        return StrongScanAction::Continue;
    if (c == UTF8PROC_BIDI_CLASS_L)
        return StrongScanAction::FoundLtr;
    if (c == UTF8PROC_BIDI_CLASS_R || c == UTF8PROC_BIDI_CLASS_AL)
        return StrongScanAction::FoundRtl;
    return StrongScanAction::Continue;
}

// Scans UTF-8 for the first strong character outside nested isolates (UAX #9 P2-P3).
// Updates ioIsolateDepth across consecutive slices and optionally writes the matched code point.
ParagraphDirection ScanFirstStrongUtf8(std::string_view utf8, size_t& ioIsolateDepth,
                                       uint32_t* outCodepoint = nullptr)
{
    if (utf8.empty())
        return ParagraphDirection::Auto;
    if (IsAllAscii(utf8))
    {
        if (ioIsolateDepth == 0 && HasAsciiLetter(utf8))
        {
            if (outCodepoint)
                *outCodepoint = 'A';
            return ParagraphDirection::LTR;
        }
        return ParagraphDirection::Auto;
    }

    // An invalid byte decodes as U+FFFD, a neutral (ON): the scan steps over it.
    for (size_t offset = 0; offset < utf8.size();)
    {
        const DecodedCodePoint decoded = DecodeCodePointUtf8(utf8, offset);
        offset += decoded.ByteLength;
        const auto cp = static_cast<utf8proc_int32_t>(decoded.Value);
        const StrongScanAction action = ClassifyStrongStep(BidiClassOf(cp), ioIsolateDepth, /*stopAtUnmatchedPdi=*/false);
        if (action == StrongScanAction::FoundLtr)
        {
            if (outCodepoint)
                *outCodepoint = static_cast<uint32_t>(cp);
            return ParagraphDirection::LTR;
        }
        if (action == StrongScanAction::FoundRtl)
        {
            if (outCodepoint)
                *outCodepoint = static_cast<uint32_t>(cp);
            return ParagraphDirection::RTL;
        }
    }
    return ParagraphDirection::Auto;
}

// Decodes UTF-8 codepoints into `entries` (reusing capacity) and flags whether
// any RTL or explicit BiDi control character is present.
void DecodeCodepoints(std::string_view utf8, std::vector<CodepointEntry>& entries,
                      bool& outHasRtlOrExplicit, bool& outHasExplicitControls)
{
    entries.clear();
    const size_t initialReserve = std::min(utf8.size(), kMaxRetainedScratchCapacity);
    if (entries.capacity() < initialReserve)
        entries.reserve(initialReserve);
    outHasRtlOrExplicit = false;
    outHasExplicitControls = false;

    const size_t size = utf8.size();
    size_t offset = 0;
    while (offset < size)
    {
        const DecodedCodePoint decoded = DecodeCodePointUtf8(utf8, offset);
        const auto cp = static_cast<utf8proc_int32_t>(decoded.Value);
        const size_t next = std::min(size, offset + decoded.ByteLength);
        const utf8proc_bidi_class_t bidi = BidiClassOf(cp);
        if (bidi == UTF8PROC_BIDI_CLASS_R || bidi == UTF8PROC_BIDI_CLASS_AL || bidi == UTF8PROC_BIDI_CLASS_AN)
        {
            outHasRtlOrExplicit = true;
        }
        else if (IsExplicitControl(bidi))
        {
            outHasRtlOrExplicit = true;
            outHasExplicitControls = true;
        }

        CodepointEntry entry{};
        entry.ByteStart = offset;
        entry.ByteEnd = next;
        entry.Codepoint = static_cast<uint32_t>(cp);
        entry.OrigClass = bidi;
        entry.Class = bidi;
        entries.push_back(entry);
        offset = next;
    }
}

// UAX #9 P2-P3 / X5c: returns the first strong level (0 = LTR, 1 = RTL) in [start, end),
// skipping nested isolates and defaulting to 0. When stopAtUnmatchedPdi is true (FSI),
// stops at an unmatched PDI or paragraph separator B; paragraph P2 ignores stray PDIs.
uint8_t FindFirstStrongLevel(const std::vector<CodepointEntry>& entries, size_t start, size_t end,
                             bool stopAtUnmatchedPdi, size_t* outStrongIndex = nullptr)
{
    size_t isolateDepth = 0;
    for (size_t i = start; i < end; ++i)
    {
        const StrongScanAction action = ClassifyStrongStep(entries[i].OrigClass, isolateDepth, stopAtUnmatchedPdi);
        if (action == StrongScanAction::Stop)
            break;
        if (action == StrongScanAction::FoundLtr)
        {
            if (outStrongIndex)
                *outStrongIndex = i;
            return 0;
        }
        if (action == StrongScanAction::FoundRtl)
        {
            if (outStrongIndex)
                *outStrongIndex = i;
            return 1;
        }
    }
    return 0;
}

// UAX #9 X1-X9 over one paragraph [paraStart, paraEnd): resolves explicit embeddings,
// overrides, and isolates on a fixed-size stack and records each valid isolate's matching PDI.
void ResolveExplicitLevels(std::vector<CodepointEntry>& entries, size_t paraStart, size_t paraEnd,
                           uint8_t baseLevel, bool hasExplicitControls)
{
    if (!hasExplicitControls)
    {
        for (size_t i = paraStart; i < paraEnd; ++i)
        {
            entries[i].Level = baseLevel;
            entries[i].Class = entries[i].OrigClass;
            entries[i].MatchingPdi = kNoIndex;
            entries[i].RunIndex = kNoIndex;
        }
        return;
    }

    std::array<DirectionalStatus, kMaxBidiDepth + 2> stack{};
    size_t top = 0;
    stack[0] = {baseLevel, OverrideKind::Neutral, false, kNoIndex};
    uint32_t overflowIsolateCount = 0;
    uint32_t overflowEmbeddingCount = 0;
    uint32_t validIsolateCount = 0;

    for (size_t i = paraStart; i < paraEnd; ++i)
    {
        CodepointEntry& e = entries[i];
        e.MatchingPdi = kNoIndex;
        e.RunIndex = kNoIndex;
        const utf8proc_bidi_class_t c = e.OrigClass;

        if (c == UTF8PROC_BIDI_CLASS_RLE || c == UTF8PROC_BIDI_CLASS_LRE ||
            c == UTF8PROC_BIDI_CLASS_RLO || c == UTF8PROC_BIDI_CLASS_LRO)
        {
            const bool rtl = (c == UTF8PROC_BIDI_CLASS_RLE || c == UTF8PROC_BIDI_CLASS_RLO);
            const uint8_t nextLevel = rtl ? NextOddLevel(stack[top].Level) : NextEvenLevel(stack[top].Level);
            if (nextLevel <= kMaxBidiDepth && overflowIsolateCount == 0 && overflowEmbeddingCount == 0)
            {
                OverrideKind ov = OverrideKind::Neutral;
                if (c == UTF8PROC_BIDI_CLASS_RLO)
                    ov = OverrideKind::RTL;
                else if (c == UTF8PROC_BIDI_CLASS_LRO)
                    ov = OverrideKind::LTR;
                stack[++top] = {nextLevel, ov, false, kNoIndex};
            }
            else if (overflowIsolateCount == 0)
            {
                ++overflowEmbeddingCount;
            }
            e.Level = stack[top].Level;
            e.Class = UTF8PROC_BIDI_CLASS_BN;
            continue;
        }

        if (IsIsolateInitiator(c))
        {
            e.Level = stack[top].Level;
            if (stack[top].Override == OverrideKind::LTR)
                e.Class = UTF8PROC_BIDI_CLASS_L;
            else if (stack[top].Override == OverrideKind::RTL)
                e.Class = UTF8PROC_BIDI_CLASS_R;
            else
                e.Class = c;

            bool rtl = (c == UTF8PROC_BIDI_CLASS_RLI);
            const bool canPushIsolate =
                overflowIsolateCount == 0 && overflowEmbeddingCount == 0 && stack[top].Level < kMaxBidiDepth;
            if (c == UTF8PROC_BIDI_CLASS_FSI && canPushIsolate)
                rtl = (FindFirstStrongLevel(entries, i + 1, paraEnd, /*stopAtUnmatchedPdi=*/true) & 1u) != 0;

            const uint8_t nextLevel = rtl ? NextOddLevel(stack[top].Level) : NextEvenLevel(stack[top].Level);
            if (nextLevel <= kMaxBidiDepth && overflowIsolateCount == 0 && overflowEmbeddingCount == 0)
            {
                ++validIsolateCount;
                stack[++top] = {nextLevel, OverrideKind::Neutral, true, i};
            }
            else
            {
                ++overflowIsolateCount;
            }
            continue;
        }

        if (c == UTF8PROC_BIDI_CLASS_PDI)
        {
            if (overflowIsolateCount > 0)
            {
                --overflowIsolateCount;
            }
            else if (validIsolateCount > 0)
            {
                overflowEmbeddingCount = 0;
                while (top > 0 && !stack[top].Isolate)
                    --top;
                if (top > 0)
                {
                    if (stack[top].IsolateIndex != kNoIndex)
                        entries[stack[top].IsolateIndex].MatchingPdi = i;
                    --top;
                }
                --validIsolateCount;
            }
            e.Level = stack[top].Level;
            if (stack[top].Override == OverrideKind::LTR)
                e.Class = UTF8PROC_BIDI_CLASS_L;
            else if (stack[top].Override == OverrideKind::RTL)
                e.Class = UTF8PROC_BIDI_CLASS_R;
            else
                e.Class = UTF8PROC_BIDI_CLASS_PDI;
            continue;
        }

        if (c == UTF8PROC_BIDI_CLASS_PDF)
        {
            if (overflowIsolateCount == 0)
            {
                if (overflowEmbeddingCount > 0)
                    --overflowEmbeddingCount;
                else if (top > 0 && !stack[top].Isolate)
                    --top;
            }
            e.Level = stack[top].Level;
            e.Class = UTF8PROC_BIDI_CLASS_BN;
            continue;
        }

        e.Level = stack[top].Level;
        if (c == UTF8PROC_BIDI_CLASS_BN)
            e.Class = UTF8PROC_BIDI_CLASS_BN;
        else if (stack[top].Override == OverrideKind::LTR)
            e.Class = UTF8PROC_BIDI_CLASS_L;
        else if (stack[top].Override == OverrideKind::RTL)
            e.Class = UTF8PROC_BIDI_CLASS_R;
        else
            e.Class = c;
    }
}

// UAX #9 W1-W7, N1-N2, and I1-I2 over one isolating run sequence of non-BN entry indices.
void ResolveIsolatingRunSequence(std::vector<CodepointEntry>& entries, std::span<const size_t> seq,
                                 uint8_t embedLevel, utf8proc_bidi_class_t sos, utf8proc_bidi_class_t eos)
{
    // W1: nonspacing marks inherit the preceding type (or sos; ON after isolates).
    {
        utf8proc_bidi_class_t prev = sos;
        for (const size_t idx : seq)
        {
            if (entries[idx].Class == UTF8PROC_BIDI_CLASS_NSM)
            {
                entries[idx].Class = (IsIsolateInitiator(prev) || prev == UTF8PROC_BIDI_CLASS_PDI)
                                         ? UTF8PROC_BIDI_CLASS_ON
                                         : prev;
            }
            else
            {
                prev = entries[idx].Class;
            }
        }
    }

    // W2: European numbers following an Arabic letter become Arabic numbers.
    {
        utf8proc_bidi_class_t lastStrong = sos;
        for (const size_t idx : seq)
        {
            const utf8proc_bidi_class_t c = entries[idx].Class;
            if (c == UTF8PROC_BIDI_CLASS_L || c == UTF8PROC_BIDI_CLASS_R || c == UTF8PROC_BIDI_CLASS_AL)
                lastStrong = c;
            else if (c == UTF8PROC_BIDI_CLASS_EN && lastStrong == UTF8PROC_BIDI_CLASS_AL)
                entries[idx].Class = UTF8PROC_BIDI_CLASS_AN;
        }
    }

    // W3: change all AL to R.
    for (const size_t idx : seq)
    {
        if (entries[idx].Class == UTF8PROC_BIDI_CLASS_AL)
            entries[idx].Class = UTF8PROC_BIDI_CLASS_R;
    }

    // W4: single ES/CS separators between matching numbers adopt the number type.
    {
        utf8proc_bidi_class_t prev = sos;
        for (size_t k = 0; k < seq.size(); ++k)
        {
            const size_t idx = seq[k];
            const utf8proc_bidi_class_t c = entries[idx].Class;
            if (c == UTF8PROC_BIDI_CLASS_ES || c == UTF8PROC_BIDI_CLASS_CS)
            {
                const utf8proc_bidi_class_t next = (k + 1 < seq.size()) ? entries[seq[k + 1]].Class : eos;
                if (c == UTF8PROC_BIDI_CLASS_ES && prev == UTF8PROC_BIDI_CLASS_EN && next == UTF8PROC_BIDI_CLASS_EN)
                    entries[idx].Class = UTF8PROC_BIDI_CLASS_EN;
                else if (c == UTF8PROC_BIDI_CLASS_CS && prev == UTF8PROC_BIDI_CLASS_EN && next == UTF8PROC_BIDI_CLASS_EN)
                    entries[idx].Class = UTF8PROC_BIDI_CLASS_EN;
                else if (c == UTF8PROC_BIDI_CLASS_CS && prev == UTF8PROC_BIDI_CLASS_AN && next == UTF8PROC_BIDI_CLASS_AN)
                    entries[idx].Class = UTF8PROC_BIDI_CLASS_AN;
            }
            prev = entries[idx].Class;
        }
    }

    // W5: sequences of ET adjacent to EN become EN.
    {
        utf8proc_bidi_class_t prev = sos;
        size_t k = 0;
        while (k < seq.size())
        {
            if (entries[seq[k]].Class == UTF8PROC_BIDI_CLASS_ET)
            {
                const size_t seqStart = k;
                while (k < seq.size() && entries[seq[k]].Class == UTF8PROC_BIDI_CLASS_ET)
                    ++k;
                const utf8proc_bidi_class_t next = (k < seq.size()) ? entries[seq[k]].Class : eos;
                if (prev == UTF8PROC_BIDI_CLASS_EN || next == UTF8PROC_BIDI_CLASS_EN)
                {
                    for (size_t j = seqStart; j < k; ++j)
                        entries[seq[j]].Class = UTF8PROC_BIDI_CLASS_EN;
                    prev = UTF8PROC_BIDI_CLASS_EN;
                }
                else
                {
                    prev = UTF8PROC_BIDI_CLASS_ET;
                }
                continue;
            }
            prev = entries[seq[k]].Class;
            ++k;
        }
    }

    // W6: remaining separators and terminators become ON.
    for (const size_t idx : seq)
    {
        const utf8proc_bidi_class_t c = entries[idx].Class;
        if (c == UTF8PROC_BIDI_CLASS_ES || c == UTF8PROC_BIDI_CLASS_ET || c == UTF8PROC_BIDI_CLASS_CS)
            entries[idx].Class = UTF8PROC_BIDI_CLASS_ON;
    }

    // W7: European numbers whose preceding strong type is L become L.
    {
        utf8proc_bidi_class_t lastStrong = sos;
        for (const size_t idx : seq)
        {
            const utf8proc_bidi_class_t c = entries[idx].Class;
            if (c == UTF8PROC_BIDI_CLASS_L || c == UTF8PROC_BIDI_CLASS_R)
                lastStrong = c;
            else if (c == UTF8PROC_BIDI_CLASS_EN && lastStrong == UTF8PROC_BIDI_CLASS_L)
                entries[idx].Class = UTF8PROC_BIDI_CLASS_L;
        }
    }

    // N1-N2: neutrals adopt matching strong neighbors, else the embedding direction.
    {
        const utf8proc_bidi_class_t embedDir = DirectionForLevel(embedLevel);
        utf8proc_bidi_class_t prevStrong = StrongForNeutral(sos);
        size_t k = 0;
        while (k < seq.size())
        {
            const utf8proc_bidi_class_t c = entries[seq[k]].Class;
            if (IsNeutralOrIsolate(c))
            {
                const size_t seqStart = k;
                while (k < seq.size() && IsNeutralOrIsolate(entries[seq[k]].Class))
                    ++k;
                const utf8proc_bidi_class_t nextStrong =
                    StrongForNeutral(k < seq.size() ? entries[seq[k]].Class : eos);
                const utf8proc_bidi_class_t resolved =
                    (prevStrong == nextStrong &&
                     (prevStrong == UTF8PROC_BIDI_CLASS_L || prevStrong == UTF8PROC_BIDI_CLASS_R))
                        ? prevStrong
                        : embedDir;
                for (size_t j = seqStart; j < k; ++j)
                    entries[seq[j]].Class = resolved;
                prevStrong = resolved;
                continue;
            }
            prevStrong = StrongForNeutral(c);
            ++k;
        }
    }

    // I1-I2: implicit level increments.
    const bool even = (embedLevel & 1u) == 0;
    for (const size_t idx : seq)
    {
        const utf8proc_bidi_class_t c = entries[idx].Class;
        if (even)
        {
            if (c == UTF8PROC_BIDI_CLASS_R)
                entries[idx].Level = static_cast<uint8_t>(embedLevel + 1u);
            else if (c == UTF8PROC_BIDI_CLASS_AN || c == UTF8PROC_BIDI_CLASS_EN)
                entries[idx].Level = static_cast<uint8_t>(embedLevel + 2u);
        }
        else
        {
            if (c == UTF8PROC_BIDI_CLASS_L || c == UTF8PROC_BIDI_CLASS_EN || c == UTF8PROC_BIDI_CLASS_AN)
                entries[idx].Level = static_cast<uint8_t>(embedLevel + 1u);
        }
    }
}

// UAX #9 X10 + §5.2 over one paragraph [paraStart, paraEnd): builds non-BN level runs,
// links isolate initiators to matching PDIs, resolves W1-I2 per isolating run sequence,
// and reattaches retained BN formatting codes to their preceding resolved level.
void ResolveParagraphImplicitLevels(std::vector<CodepointEntry>& entries, size_t paraStart, size_t paraEnd,
                                    uint8_t baseLevel, std::vector<size_t>& nonBnIndices,
                                    std::vector<LevelRun>& levelRuns, std::vector<size_t>& seqIndices)
{
    nonBnIndices.clear();
    const size_t paraLen = paraEnd - paraStart;
    const size_t reserveCount = std::min(paraLen, kMaxRetainedScratchCapacity);
    if (nonBnIndices.capacity() < reserveCount)
        nonBnIndices.reserve(reserveCount);
    levelRuns.clear();

    for (size_t i = paraStart; i < paraEnd; ++i)
    {
        if (entries[i].Class == UTF8PROC_BIDI_CLASS_BN)
            continue;
        if (levelRuns.empty() || entries[i].Level != levelRuns.back().Level)
        {
            LevelRun run{};
            run.NonBnStart = nonBnIndices.size();
            run.NonBnEnd = nonBnIndices.size();
            run.Level = entries[i].Level;
            levelRuns.push_back(run);
        }
        entries[i].RunIndex = levelRuns.size() - 1;
        nonBnIndices.push_back(i);
        levelRuns.back().NonBnEnd = nonBnIndices.size();
    }

    for (size_t r = 0; r < levelRuns.size(); ++r)
    {
        const LevelRun& run = levelRuns[r];
        const size_t lastEntry = nonBnIndices[run.NonBnEnd - 1];
        if (!IsIsolateInitiator(entries[lastEntry].OrigClass))
            continue;
        const size_t pdiEntry = entries[lastEntry].MatchingPdi;
        if (pdiEntry == kNoIndex)
            continue;
        const size_t nextRun = entries[pdiEntry].RunIndex;
        if (nextRun > r && nextRun < levelRuns.size() &&
            levelRuns[nextRun].Level == run.Level &&
            nonBnIndices[levelRuns[nextRun].NonBnStart] == pdiEntry)
        {
            levelRuns[r].NextRun = nextRun;
            levelRuns[nextRun].HasPrev = true;
        }
    }

    for (size_t r = 0; r < levelRuns.size(); ++r)
    {
        if (levelRuns[r].HasPrev)
            continue;

        const uint8_t embedLevel = levelRuns[r].Level;
        const uint8_t prevLevel = (r > 0) ? levelRuns[r - 1].Level : baseLevel;
        const utf8proc_bidi_class_t sos = DirectionForLevel(std::max(prevLevel, embedLevel));

        if (levelRuns[r].NextRun == kNoIndex)
        {
            const LevelRun& run = levelRuns[r];
            const size_t lastEntry = nonBnIndices[run.NonBnEnd - 1];
            const bool endsWithIsolate = IsIsolateInitiator(entries[lastEntry].OrigClass);
            const uint8_t nextLevel =
                (!endsWithIsolate && r + 1 < levelRuns.size()) ? levelRuns[r + 1].Level : baseLevel;
            const utf8proc_bidi_class_t eos = DirectionForLevel(std::max(embedLevel, nextLevel));
            const std::span<const size_t> seq(nonBnIndices.data() + run.NonBnStart,
                                              run.NonBnEnd - run.NonBnStart);
            ResolveIsolatingRunSequence(entries, seq, embedLevel, sos, eos);
            continue;
        }

        seqIndices.clear();
        size_t cur = r;
        size_t lastRunIdx = r;
        while (cur != kNoIndex)
        {
            const LevelRun& run = levelRuns[cur];
            seqIndices.insert(seqIndices.end(),
                              nonBnIndices.begin() + static_cast<std::ptrdiff_t>(run.NonBnStart),
                              nonBnIndices.begin() + static_cast<std::ptrdiff_t>(run.NonBnEnd));
            lastRunIdx = cur;
            cur = run.NextRun;
        }
        const size_t lastEntry = seqIndices.back();
        const bool endsWithIsolate = IsIsolateInitiator(entries[lastEntry].OrigClass);
        const uint8_t nextLevel =
            (!endsWithIsolate && lastRunIdx + 1 < levelRuns.size()) ? levelRuns[lastRunIdx + 1].Level : baseLevel;
        const utf8proc_bidi_class_t eos = DirectionForLevel(std::max(embedLevel, nextLevel));
        ResolveIsolatingRunSequence(entries, seqIndices, embedLevel, sos, eos);
    }

    // Attach retained X9/BN formatting codes (RLE/PDF/ZWJ/ZWNJ) to the preceding resolved
    // level so HarfBuzz keeps joining controls inside their owning shaping run.
    uint8_t prevResolved = baseLevel;
    for (size_t i = paraStart; i < paraEnd; ++i)
    {
        if (entries[i].Class == UTF8PROC_BIDI_CLASS_BN)
            entries[i].Level = prevResolved;
        else
            prevResolved = entries[i].Level;
    }
}

// UAX #9 L1: reset trailing whitespace and isolate controls in [paraStart, paraEnd) to baseLevel.
void ResetTrailingWhitespaceLevels(std::vector<CodepointEntry>& entries, size_t paraStart, size_t paraEnd,
                                   uint8_t baseLevel)
{
    for (size_t i = paraStart; i < paraEnd; ++i)
    {
        const utf8proc_bidi_class_t orig = entries[i].OrigClass;
        if (orig == UTF8PROC_BIDI_CLASS_B || orig == UTF8PROC_BIDI_CLASS_S)
        {
            entries[i].Level = baseLevel;
            for (size_t j = i; j > paraStart && IsL1Resettable(entries[j - 1].OrigClass); --j)
                entries[j - 1].Level = baseLevel;
        }
    }
    for (size_t j = paraEnd; j > paraStart && IsL1Resettable(entries[j - 1].OrigClass); --j)
        entries[j - 1].Level = baseLevel;
}

#if defined(GE_HAVE_HARFBUZZ)
bool IsConcreteScript(hb_script_t script)
{
    return script != HB_SCRIPT_COMMON &&
           script != HB_SCRIPT_INHERITED &&
           script != HB_SCRIPT_UNKNOWN &&
           script != HB_SCRIPT_INVALID;
}
#endif

// Splits each contiguous same-level slice in [rangeStart, rangeEnd) by concrete Unicode script
// (UAX #24) and appends the resulting runs in logical byte order.
void EmitScriptSegmentedRuns(std::vector<CodepointEntry>& entries, size_t rangeStart, size_t rangeEnd,
                             BidiRunLayout& out)
{
#if defined(GE_HAVE_HARFBUZZ)
    hb_unicode_funcs_t* ufuncs = hb_unicode_funcs_get_default();
#endif

    size_t sliceStart = rangeStart;
    while (sliceStart < rangeEnd)
    {
        const uint8_t level = entries[sliceStart].Level;
        size_t sliceEnd = sliceStart + 1;
        while (sliceEnd < rangeEnd && entries[sliceEnd].Level == level)
            ++sliceEnd;

#if defined(GE_HAVE_HARFBUZZ)
        hb_script_t firstConcrete = HB_SCRIPT_INVALID;
        hb_script_t lastConcrete = HB_SCRIPT_INVALID;
        for (size_t i = sliceStart; i < sliceEnd; ++i)
        {
            hb_script_t sc = hb_unicode_script(ufuncs, entries[i].Codepoint);
            if (IsConcreteScript(sc))
            {
                if (firstConcrete == HB_SCRIPT_INVALID)
                    firstConcrete = sc;
                lastConcrete = sc;
                entries[i].Script = sc;
            }
            else
            {
                entries[i].Script = (lastConcrete != HB_SCRIPT_INVALID) ? lastConcrete : sc;
            }
        }
        if (firstConcrete == HB_SCRIPT_INVALID)
        {
            // No concrete script in this slice (e.g. emoji + VS16/ZWJ or digits + combining mark):
            // keep COMMON and INHERITED together as one run so HarfBuzz shapes clusters intact.
            ShapedRunSpan span{};
            span.ByteStart = entries[sliceStart].ByteStart;
            span.ByteEnd = entries[sliceEnd - 1].ByteEnd;
            span.Level = level;
            span.Script = HB_SCRIPT_INVALID;
            out.LogicalRuns.push_back(span);
            sliceStart = sliceEnd;
            continue;
        }

        for (size_t i = sliceStart; i < sliceEnd && !IsConcreteScript(entries[i].Script); ++i)
            entries[i].Script = firstConcrete;

        size_t runStart = sliceStart;
        while (runStart < sliceEnd)
        {
            const hb_script_t runScript = entries[runStart].Script;
            size_t runEnd = runStart + 1;
            while (runEnd < sliceEnd && entries[runEnd].Script == runScript)
                ++runEnd;
            ShapedRunSpan span{};
            span.ByteStart = entries[runStart].ByteStart;
            span.ByteEnd = entries[runEnd - 1].ByteEnd;
            span.Level = level;
            span.Script = IsConcreteScript(runScript) ? runScript : HB_SCRIPT_INVALID;
            out.LogicalRuns.push_back(span);
            runStart = runEnd;
        }
#else
        ShapedRunSpan span{};
        span.ByteStart = entries[sliceStart].ByteStart;
        span.ByteEnd = entries[sliceEnd - 1].ByteEnd;
        span.Level = level;
        out.LogicalRuns.push_back(span);
#endif

        sliceStart = sliceEnd;
    }
}

// UAX #9 L2: appends visual left-to-right run order for LogicalRuns[runsStart, runsEnd).
void AppendVisualRunOrder(BidiRunLayout& out, size_t runsStart, size_t runsEnd)
{
    const size_t runCount = runsEnd - runsStart;
    if (runCount == 0)
        return;

    const size_t orderStart = out.VisualOrder.size();
    out.VisualOrder.resize(orderStart + runCount);
    uint8_t maxLevel = 0;
    uint8_t minOddLevel = 255;
    for (size_t i = 0; i < runCount; ++i)
    {
        out.VisualOrder[orderStart + i] = runsStart + i;
        const uint8_t lvl = out.LogicalRuns[runsStart + i].Level;
        if (lvl > maxLevel)
            maxLevel = lvl;
        if ((lvl & 1u) != 0 && lvl < minOddLevel)
            minOddLevel = lvl;
    }
    if (minOddLevel > maxLevel)
        return;

    for (uint8_t lvl = maxLevel; lvl >= minOddLevel; --lvl)
    {
        size_t i = 0;
        while (i < runCount)
        {
            while (i < runCount && out.LogicalRuns[out.VisualOrder[orderStart + i]].Level < lvl)
                ++i;
            const size_t start = i;
            while (i < runCount && out.LogicalRuns[out.VisualOrder[orderStart + i]].Level >= lvl)
                ++i;
            if (i - start > 1)
            {
                std::reverse(out.VisualOrder.begin() + static_cast<std::ptrdiff_t>(orderStart + start),
                             out.VisualOrder.begin() + static_cast<std::ptrdiff_t>(orderStart + i));
            }
        }
        if (lvl == minOddLevel)
            break;
    }
}

} // namespace

ParagraphDirection DetectStrongParagraphDirectionUtf8(std::string_view utf8, size_t& ioIsolateDepth)
{
    return ScanFirstStrongUtf8(utf8, ioIsolateDepth, nullptr);
}

#if defined(GE_HAVE_HARFBUZZ)
HBDirScript DetectParagraphContextUtf8(std::string_view s)
{
    HBDirScript result{HB_DIRECTION_LTR, HB_SCRIPT_INVALID, nullptr};
    size_t isolateDepth = 0;
    uint32_t firstCp = 0;
    const ParagraphDirection dir = ScanFirstStrongUtf8(s, isolateDepth, &firstCp);
    if (dir == ParagraphDirection::Auto)
        return result;

    result.dir = (dir == ParagraphDirection::RTL) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR;
    const hb_script_t script = hb_unicode_script(hb_unicode_funcs_get_default(), static_cast<hb_codepoint_t>(firstCp));
    if (IsConcreteScript(script))
    {
        result.script = script;
        if (script == HB_SCRIPT_HEBREW)
            result.lang = "he";
        else if (script == HB_SCRIPT_ARABIC)
            result.lang = "ar";
        else if (script == HB_SCRIPT_LATIN)
            result.lang = "en";
    }
    return result;
}
#endif

void ResolveBidiRunsUtf8(std::string_view utf8, BidiRunLayout& out, ParagraphDirection baseDirection)
{
    out.Clear();
    if (utf8.empty())
    {
        out.IsRightToLeft = (baseDirection == ParagraphDirection::RTL);
        return;
    }

    // Pure-ASCII LTR fast path: no codepoint below 0x80 is RTL or a BiDi control.
    if (baseDirection != ParagraphDirection::RTL && IsAllAscii(utf8))
    {
        ShapedRunSpan span{};
        span.ByteStart = 0;
        span.ByteEnd = utf8.size();
        span.Level = 0;
#if defined(GE_HAVE_HARFBUZZ)
        if (HasAsciiLetter(utf8))
        {
            span.Script = HB_SCRIPT_LATIN;
            out.FirstStrongScript = HB_SCRIPT_LATIN;
        }
#endif
        out.IsRightToLeft = false;
        out.LogicalRuns.push_back(span);
        out.VisualOrder.push_back(0);
        return;
    }

    static thread_local std::vector<CodepointEntry> s_Entries;
    static thread_local std::vector<size_t> s_NonBnIndices;
    static thread_local std::vector<LevelRun> s_LevelRuns;
    static thread_local std::vector<size_t> s_SeqIndices;
    struct BidiScratchTrimGuard
    {
        std::vector<CodepointEntry>& Entries;
        std::vector<size_t>& NonBnIndices;
        std::vector<LevelRun>& LevelRuns;
        std::vector<size_t>& SeqIndices;
        ~BidiScratchTrimGuard()
        {
            TrimScratchVector(Entries);
            TrimScratchVector(NonBnIndices);
            TrimScratchVector(LevelRuns);
            TrimScratchVector(SeqIndices);
        }
    } trimGuard{s_Entries, s_NonBnIndices, s_LevelRuns, s_SeqIndices};

    bool hasRtlOrExplicit = false;
    bool hasExplicitControls = false;
    DecodeCodepoints(utf8, s_Entries, hasRtlOrExplicit, hasExplicitControls);
    if (s_Entries.empty())
        return;

    size_t paraStart = 0;
    while (paraStart < s_Entries.size())
    {
        size_t paraContentEnd = paraStart;
        while (paraContentEnd < s_Entries.size() && s_Entries[paraContentEnd].OrigClass != UTF8PROC_BIDI_CLASS_B)
            ++paraContentEnd;
        const bool hasSep = (paraContentEnd < s_Entries.size());
        const size_t paraNext = hasSep ? (paraContentEnd + 1) : paraContentEnd;

#if defined(GE_HAVE_HARFBUZZ)
        size_t strongIndex = paraContentEnd;
        const uint8_t detectedLevel =
            FindFirstStrongLevel(s_Entries, paraStart, paraContentEnd, /*stopAtUnmatchedPdi=*/false, &strongIndex);
#else
        const uint8_t detectedLevel =
            FindFirstStrongLevel(s_Entries, paraStart, paraContentEnd, /*stopAtUnmatchedPdi=*/false, nullptr);
#endif
        uint8_t paraBaseLevel = detectedLevel;
        if (baseDirection == ParagraphDirection::LTR)
            paraBaseLevel = 0;
        else if (baseDirection == ParagraphDirection::RTL)
            paraBaseLevel = 1;

        if (paraStart == 0)
        {
            out.IsRightToLeft = (paraBaseLevel & 1u) != 0;
#if defined(GE_HAVE_HARFBUZZ)
            if (strongIndex < paraContentEnd)
            {
                const hb_script_t sc =
                    hb_unicode_script(hb_unicode_funcs_get_default(), s_Entries[strongIndex].Codepoint);
                if (IsConcreteScript(sc))
                    out.FirstStrongScript = sc;
            }
#endif
            // Non-ASCII single-paragraph LTR-only fast path: skip BiDi resolution.
            if (!hasSep && paraBaseLevel == 0 && !hasRtlOrExplicit)
            {
                for (CodepointEntry& e : s_Entries)
                    e.Level = 0;
                EmitScriptSegmentedRuns(s_Entries, 0, s_Entries.size(), out);
                out.VisualOrder.resize(out.LogicalRuns.size());
                for (size_t i = 0; i < out.LogicalRuns.size(); ++i)
                    out.VisualOrder[i] = i;
                return;
            }
        }

        const size_t runsStart = out.LogicalRuns.size();
        if (paraStart < paraContentEnd)
        {
            ResolveExplicitLevels(s_Entries, paraStart, paraContentEnd, paraBaseLevel, hasExplicitControls);
            ResolveParagraphImplicitLevels(s_Entries, paraStart, paraContentEnd, paraBaseLevel,
                                           s_NonBnIndices, s_LevelRuns, s_SeqIndices);
            ResetTrailingWhitespaceLevels(s_Entries, paraStart, paraContentEnd, paraBaseLevel);
            EmitScriptSegmentedRuns(s_Entries, paraStart, paraContentEnd, out);
        }

        if (hasSep)
        {
            s_Entries[paraContentEnd].Level = paraBaseLevel;
            ShapedRunSpan sepSpan{};
            sepSpan.ByteStart = s_Entries[paraContentEnd].ByteStart;
            sepSpan.ByteEnd = s_Entries[paraContentEnd].ByteEnd;
            sepSpan.Level = paraBaseLevel;
#if defined(GE_HAVE_HARFBUZZ)
            sepSpan.Script = HB_SCRIPT_INVALID;
#endif
            out.LogicalRuns.push_back(sepSpan);
        }

        AppendVisualRunOrder(out, runsStart, out.LogicalRuns.size());

        paraStart = paraNext;
    }
}

} // namespace GameEngine::Rendering::Text::Detail
