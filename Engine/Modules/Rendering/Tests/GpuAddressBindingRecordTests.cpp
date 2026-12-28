// The record that names the address of a GPU fault: which ranges hold, or last held, an address, with the
// object's name and the frame of the change. Made-up ranges; no device.

#include "Source/Core/GpuAddressBindingRecord.h"

#include "Memory/AllocationCountScope.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

constexpr uint64_t kPage = 0x1000;
constexpr uint64_t kBufferA = 0xA1;
constexpr uint64_t kBufferB = 0xB2;

} // namespace

// An address inside a range that an object still holds names that object, bound, with the frame of the bind.
TEST(GpuAddressBindingRecord, AnAddressInALiveRangeNamesItsObjectAsBound)
{
    GpuAddressBindingRecord record(16);
    record.SetFrame(3);
    record.NoteBound(0x625a000, kPage, GpuAddressObjectKind::Buffer, kBufferA, "Cube.Vertices");

    const std::vector<GpuAddressBindingRecord::Match> matches = record.Find(0x625a800, 0x625a801);

    ASSERT_EQ(matches.size(), 1u);
    EXPECT_EQ(matches[0].Name, "Cube.Vertices");
    EXPECT_TRUE(matches[0].Live);
    EXPECT_EQ(matches[0].Frame, 3u);
    EXPECT_EQ(matches[0].Kind, GpuAddressObjectKind::Buffer);
    const std::string line = record.Describe(0x625a000, 0x625b000);
    EXPECT_NE(line.find("holds 'Cube.Vertices' buffer"), std::string::npos) << line;
    EXPECT_NE(line.find("bound at frame 3"), std::string::npos) << line;
}

// An address inside a range that was given back names the last holder and the frame it gave the range back.
TEST(GpuAddressBindingRecord, AnAddressInAFreedRangeNamesItsLastHolderAndTheFrameOfTheUnbind)
{
    GpuAddressBindingRecord record(16);
    record.SetFrame(1);
    record.NoteBound(0x8000, kPage, GpuAddressObjectKind::Image, kBufferA, "Shadow.Atlas");
    record.SetFrame(7);
    record.NoteUnbound(0x8000, kPage, GpuAddressObjectKind::Image, kBufferA, "");

    const std::vector<GpuAddressBindingRecord::Match> matches = record.Find(0x8010, 0x8011);

    ASSERT_EQ(matches.size(), 1u);
    EXPECT_FALSE(matches[0].Live);
    EXPECT_EQ(matches[0].Frame, 7u);
    EXPECT_EQ(matches[0].Name, "Shadow.Atlas") << "an unbind without a name takes the name of the bind";
    const std::string line = record.Describe(0x8000, 0x9000);
    EXPECT_NE(line.find("last held 'Shadow.Atlas' image"), std::string::npos) << line;
    EXPECT_NE(line.find("unbound at frame 7"), std::string::npos) << line;
}

// An address that no recorded range touches says so; a range that ends at the address does not hold it.
TEST(GpuAddressBindingRecord, AnAddressInNoRangeSaysThatNoRangeHoldsIt)
{
    GpuAddressBindingRecord record(16);
    record.NoteBound(0x1000, kPage, GpuAddressObjectKind::Buffer, kBufferA, "Below");
    record.NoteBound(0x3000, kPage, GpuAddressObjectKind::Buffer, kBufferB, "Above");

    EXPECT_TRUE(record.Find(0x2000, 0x3000).empty()) << "the half-open ranges touch the query and do not overlap it";
    EXPECT_NE(record.Describe(0x2000, 0x3000).find("no recorded range holds or held it"), std::string::npos);
}

// A range that one object gave back and another took names both: the new holder first, then the old one.
TEST(GpuAddressBindingRecord, AReusedRangeNamesTheNewHolderAndTheOldOne)
{
    GpuAddressBindingRecord record(16);
    record.SetFrame(2);
    record.NoteBound(0x40000, kPage, GpuAddressObjectKind::Buffer, kBufferA, "Old");
    record.SetFrame(5);
    record.NoteUnbound(0x40000, kPage, GpuAddressObjectKind::Buffer, kBufferA, "Old");
    record.SetFrame(6);
    record.NoteBound(0x40000, kPage, GpuAddressObjectKind::Buffer, kBufferB, "New");

    const std::vector<GpuAddressBindingRecord::Match> matches = record.Find(0x40000, 0x40001);

    ASSERT_EQ(matches.size(), 2u);
    EXPECT_EQ(matches[0].Name, "New");
    EXPECT_TRUE(matches[0].Live);
    EXPECT_EQ(matches[0].Frame, 6u);
    EXPECT_EQ(matches[1].Name, "Old");
    EXPECT_FALSE(matches[1].Live);
    EXPECT_EQ(matches[1].Frame, 5u);
}

// A name given after the bind reaches the bind's event: a backend names an object after the driver
// reports its range.
TEST(GpuAddressBindingRecord, ANameGivenAfterTheBindNamesTheRange)
{
    GpuAddressBindingRecord record(16);
    record.NoteBound(0x2000, kPage, GpuAddressObjectKind::Buffer, kBufferA, "");
    record.NameObject(kBufferA, "Named.Late");

    const std::vector<GpuAddressBindingRecord::Match> matches = record.Find(0x2000, 0x2001);

    ASSERT_EQ(matches.size(), 1u);
    EXPECT_EQ(matches[0].Name, "Named.Late");
}

// The record keeps its newest events only. Coverage says that older events dropped, and an address of a
// dropped range is not named.
TEST(GpuAddressBindingRecord, AFullRecordDropsTheOldestEventsAndSaysSo)
{
    GpuAddressBindingRecord record(2);
    record.SetFrame(1);
    record.NoteBound(0x1000, kPage, GpuAddressObjectKind::Buffer, 1, "Dropped");
    record.SetFrame(2);
    record.NoteBound(0x2000, kPage, GpuAddressObjectKind::Buffer, 2, "Kept.First");
    record.SetFrame(3);
    record.NoteBound(0x3000, kPage, GpuAddressObjectKind::Buffer, 3, "Kept.Second");

    EXPECT_TRUE(record.Find(0x1000, 0x1001).empty());
    EXPECT_EQ(record.Find(0x2000, 0x2001).size(), 1u);
    const std::string coverage = record.Coverage();
    EXPECT_NE(coverage.find("newest 2 of 3 events, from frame 2"), std::string::npos) << coverage;
}

// A device rebuild clears the record: the new device's addresses never name an object of the lost device.
TEST(GpuAddressBindingRecord, AClearedRecordNamesNoRangeAndHoldsNoEvent)
{
    GpuAddressBindingRecord record(16);
    record.SetFrame(4);
    record.NoteBound(0x625a000, kPage, GpuAddressObjectKind::Buffer, kBufferA, "LostDevice.Vertices");
    ASSERT_EQ(record.Find(0x625a000, 0x625a001).size(), 1u);

    record.Clear();

    EXPECT_TRUE(record.Find(0x625a000, 0x625a001).empty());
    EXPECT_EQ(record.Coverage(), "the address record holds no event");
}

// A warm record notes events with no heap allocation: the ring is allocated once, and names are copied
// into it.
TEST(GpuAddressBindingRecord, NotingAnEventAllocatesNothing)
{
    GpuAddressBindingRecord record(4);
    const std::string longName(200, 'n');
    size_t allocations = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (uint64_t i = 0; i < 16; ++i)
        {
            record.SetFrame(i);
            record.NoteBound(i * kPage, kPage, GpuAddressObjectKind::Buffer, i, longName);
            record.NameObject(i, "Renamed");
            record.NoteUnbound(i * kPage, kPage, GpuAddressObjectKind::Buffer, i, "");
        }
        allocations = scope.Count();
    }
    EXPECT_EQ(allocations, 0u);
}
