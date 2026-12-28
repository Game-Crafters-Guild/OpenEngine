// Shared 32-bit page-table entry layout and decode helpers (low 24 bits = slot, 0xFFFFFFFFu = no page).
// Lockstep with PageStreaming/PageTableEntry.h. Extracted as C++ into TerrainAtlasTests between the markers below.
#ifndef GE_PAGE_TABLE_ENTRY_GLSL
#define GE_PAGE_TABLE_ENTRY_GLSL

// GE_SHARED_PAGE_TABLE_ENTRY_BEGIN
const uint GE_PAGE_NO_PAGE = 0xFFFFFFFFu;
const uint GE_PAGE_SLOT_MASK = 0x00FFFFFFu;

bool GE_PageEntryIsResident(uint entry)
{
    return entry != GE_PAGE_NO_PAGE;
}

uint GE_PageEntrySlot(uint entry)
{
    return entry & GE_PAGE_SLOT_MASK;
}
// GE_SHARED_PAGE_TABLE_ENTRY_END

#endif // GE_PAGE_TABLE_ENTRY_GLSL
