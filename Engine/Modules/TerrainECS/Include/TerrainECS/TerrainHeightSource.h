#pragma once

#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

class TerrainPages;
struct TerrainHandle;

/// What decides where a tiled terrain's rendered height comes from: its height pages (the paged
/// resolve, cbt_page.glsl) or its unified or atlas height texture.
struct TerrainHeightSourceInputs
{
    /// The modifier set has not been gathered yet, or the terrain's height page overlay
    /// (TiledTerrainData::PageOverlay) does not reflect it: not built yet, or refused over the
    /// platform's overlay cap (OverlayRefusal). Its pages would show its base without its modifiers
    /// and edits.
    bool ModifiersPending = true;
    /// The terrain's base is generated (procedural noise, flat or a function): its pages are evaluated on demand,
    /// in the editor and the Player alike.
    bool GeneratedBase = false;
    /// The terrain's base is a heightmap whose cooked store is open: cooked into the project's cache
    /// in the editor, or the packaged terrain container in the Player (which never cooks on load).
    bool CookedStoreOpen = false;
    /// The terrain's base is a decoded heightmap that opens no store (HeightPageStoreLoader::NeverOpensStore):
    /// level 0 of its pages reads the decoded samples, as its tiles do, and each coarser level reads their tent mips.
    bool DecodedHeightmapBase = false;
    /// The terrain's pyramid lies on the tile lattice where the CBT and the modifier overlay need it
    /// (a cooked store on its own grid lies on it too, without an overlay: PageOverlayAllowance).
    bool PagesOnLattice = false;
    /// The device runs the wide CBT arm, the one that binds the page table and the page cache
    /// (bindings 22 and 23). The narrow arm (no 64-bit shader integers, WebGPU) has no storage
    /// buffer left for the page table and keeps the texture.
    bool GpuReadsPages = false;
};

/// True when the terrain's vertex height is read from its height pages: its modifiers are baked
/// into its page overlay, a page source exists for it on the lattice (TerrainHeightHasCpuPages), and the
/// GPU arm reads pages. Otherwise it keeps its unified or atlas height texture.
bool TerrainHeightIsPaged(const TerrainHeightSourceInputs& inputs);

/// True when the terrain's CPU height (SurfaceHeightQuery: picks, placement, navigation, the skyline)
/// is read from its height pages: a page source exists for it on the lattice. The GPU arm and
/// pending modifiers do not matter: the CPU pages exist for every terrain that
/// has a page source, and take its modifier overlay once it is baked.
bool TerrainHeightHasCpuPages(const TerrainHeightSourceInputs& inputs);

/// True when the last TerrainPages::Update published GPU height and surface tables for render handle `renderTerrain`
/// (false before the handle exists). The CBT still draws the terrain's textures while a required surface plane is
/// not readable, while its page-table ring is refused, and for every terrain but the one it draws.
bool TerrainPublishesGpuPages(const TerrainPages& pages, const TerrainHandle& renderTerrain);

} // namespace GameEngine::TerrainECS
