#!/usr/bin/env node
// Run against an isolated Editor with a disposable project, a scene open, in Edit:
//   GE_EDITOR_DEBUG_PORT=<port> node Tests/EditorHarness/inspector-outside-enable.mjs
// A modifier switched off from the Terrain panel's row commits outside the Inspector. The Inspector's section dot of
// that modifier shows the new state at once, and after an undo and a redo. Red while the Inspector took every plain
// Commit for its entity as its own edit (the dot stayed on). The same for another entity of a selection: its switch
// shows the mixed dash, undo shows on, redo the mixed dash again. Creates and deletes its own three entities; drives
// the editor only through its debug port.
import assert from 'node:assert/strict';
import { ipc, sleep, PORT } from './lib/ipc.mjs';

const kProbeName = 'Outside Enable Probe';
const kPrimaryName = 'Outside Enable Primary';
const kSectionTitle = 'Terrain Modifier Volume';
const kGlobalShape = 4; // TerrainVolumeShape::Global
const kLeftControl = 341; // GLFW_KEY_LEFT_CONTROL

async function call(method, params = {}) {
    const result = await ipc(method, params);
    assert.ok(!result?.error, `${method}: ${JSON.stringify(result)}`);
    return result;
}

async function until(label, read, accept, timeoutMs = 15000) {
    const deadline = Date.now() + timeoutMs;
    do {
        const value = await read();
        if (accept(value)) return value;
        await sleep(100);
    } while (Date.now() < deadline);
    throw new Error(`Timed out: ${label}`);
}

function find(node, accept, path = []) {
    if (!node) return null;
    if (accept(node)) return { node, path };
    for (const child of node.ch ?? []) {
        const found = find(child, accept, [...path, node]);
        if (found) return found;
    }
    return null;
}

function center(node) {
    return { x: node.x + node.w / 2, y: node.y + node.h / 2 };
}

// The class of the mark of the Inspector's dot for kSectionTitle: on, off or mixed; null when the section is absent.
async function inspectorDot() {
    const tree = await call('get_panel_tree', { panelId: 'Inspector', maxDepth: 40, maxTextLength: 0 });
    const title = find(tree, n => (n.text ?? n.t) === kSectionTitle);
    if (!title) return null;
    for (const header of [...title.path].reverse()) {
        const mark = find(header, n => (n.cls ?? '').includes('enable-dot-mark'));
        if (mark) {
            const cls = mark.node.cls;
            return cls.includes('mark-on') ? 'on' : cls.includes('mark-off') ? 'off' : 'mixed';
        }
    }
    return null;
}

// The Terrain panel's row of the probe and its switch; null while the panel or the row is not shown.
async function panelRow() {
    const tree = await ipc('get_ui_tree', { rootId: 'TerrainPanelList', maxDepth: 12 });
    if (tree?.error) return null;
    const row = find(tree, n => (n.cls ?? '').split(' ').includes('terrain-modifier-row') && !n.invisible &&
                               (n.ch ?? []).some(c => (c.text ?? c.t) === kProbeName));
    if (!row) return null;
    const dot = find(row.node, n => (n.cls ?? '').split(' ').includes('terrain-modifier-row-switch'));
    return { row: row.node, dot: dot?.node };
}

// The Hierarchy's row of an entity; null while it is not shown.
async function hierarchyRow(name) {
    const tree = await call('get_panel_tree', { panelId: 'Hierarchy', maxDepth: 40, maxTextLength: 0 });
    return find(tree, n => (n.text ?? n.t) === name && n.w > 0 && !n.invisible)?.node ?? null;
}

// A Ctrl+click on a Hierarchy row: the entity joins the selection and becomes the Inspector's entity. The key press
// carries its mods, because a press with no mods clears the held modifiers.
async function ctrlClick(node) {
    await call('send_key', { key: kLeftControl, action: 'press', mods: 'ctrl' });
    await call('click_element', { ...center(node), mods: 'ctrl' });
    await call('send_key', { key: kLeftControl, action: 'release', mods: 'ctrl' });
}

// Opens Window > Terrain through the editor's own menu when the panel is not open.
async function openTerrainPanel() {
    if (await panelRow()) return;
    const tree = await call('get_ui_tree', { maxDepth: 60 });
    const window = find(tree, n => (n.text ?? n.t) === 'Window' && n.w > 0);
    assert.ok(window, 'the Window menu title');
    await call('click_element', center(window.node));
    await sleep(500);
    const menu = await call('get_ui_tree', { maxDepth: 60 });
    const entry = find(menu, n => (n.text ?? n.t) === 'Terrain' && n.w > 0 && n.y > window.node.y + window.node.h);
    assert.ok(entry, 'the Terrain entry of the Window menu');
    await call('click_element', center(entry.node));
}

async function expectDot(expected, label) {
    const state = await until(`the Inspector's dot reads ${expected} (${label})`, inspectorDot, s => s === expected);
    console.log(`  ${label}: Inspector dot ${state}`);
}

async function main() {
    await call('get_editor_state');
    const terrain = await call('create_entity', { name: 'Outside Enable Terrain', components: { Terrain: {} } });
    const probe = await call('create_entity', {
        name: kProbeName, components: { TerrainModifierVolume: { Shape: kGlobalShape }, TerrainHeightOffsetEffect: {} },
    });
    const primary = await call('create_entity', {
        name: kPrimaryName, components: { TerrainModifierVolume: { Shape: kGlobalShape }, TerrainHeightOffsetEffect: {} },
    });
    const terrainId = terrain.entityId ?? terrain.id;
    const probeId = probe.entityId ?? probe.id;
    const primaryId = primary.entityId ?? primary.id;
    assert.ok(terrainId !== undefined && probeId !== undefined && primaryId !== undefined, 'create_entity returned the ids');
    try {
        await openTerrainPanel();
        await call('select_entity', { entityId: probeId });
        await expectDot('on', 'selected');

        const row = await until('the probe\'s row in the Terrain panel', panelRow, r => Boolean(r?.dot));
        await call('click_element', center(row.dot));
        await expectDot('off', 'the panel\'s switch clicked');
        await call('undo');
        await expectDot('on', 'undo');
        await call('redo');
        await expectDot('off', 'redo');
        await call('undo');

        // Another entity of the selection: one posted refresh serves every commit of a dispatch, and the next commit
        // posts again.
        await call('select_entity', { entityId: probeId });
        await ctrlClick(await until('the primary\'s Hierarchy row', () => hierarchyRow(kPrimaryName), Boolean));
        const other = await until('the probe\'s row in the Terrain panel', panelRow, r => Boolean(r?.dot));
        await call('click_element', center(other.dot));
        await expectDot('mixed', 'another selected entity switched off');
        await call('undo');
        await expectDot('on', 'undo of the other entity');
        await call('redo');
        await expectDot('mixed', 'redo of the other entity');
        await call('undo');
        console.log(`PASS inspector-outside-enable: the Inspector's dot follows the Terrain panel's switch; ` +
                    `editor answering on port ${PORT}`);
    } finally {
        await ipc('delete_entity', { entityId: primaryId });
        await ipc('delete_entity', { entityId: probeId });
        await ipc('delete_entity', { entityId: terrainId });
    }
}

main().catch((error) => {
    console.error(`FAIL inspector-outside-enable: ${error.message}`);
    process.exit(1);
});
