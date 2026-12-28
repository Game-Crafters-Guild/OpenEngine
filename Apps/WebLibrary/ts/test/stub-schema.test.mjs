// Each field the stub reflects is a field the engine reflects. The committed C# mirrors are the
// engine's fields as the scanner reads the headers (ApiDescriptionDriftTests keeps them current);
// a mirror's member is the reflected name with its first letter in upper case.

import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';
import { StubAbi } from '../dist/test/stub-abi.js';

const kMirrorDir = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../../../../Managed/Scripting.Bindings/Generated/Components');
const kComponentsDts = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../components.d.ts');

/** Reflected member name as PageReflection / ComponentScanner emits tsName (lower the leading capital run, keeping the last before a lowercase letter). */
function toTsName(name) {
    let run = 0;
    while (run < name.length && name[run] >= 'A' && name[run] <= 'Z') ++run;
    if (run === 0) return name;
    const lower = (run === name.length || run <= 1) ? run : run - 1;
    return name.slice(0, lower).toLowerCase() + name.slice(lower);
}

/** Every mirrored component's public member names, by component name. */
function mirrorMembers() {
    const members = new Map();
    const files = fs.readdirSync(kMirrorDir, { recursive: true }).filter((f) => f.endsWith('.g.cs'));
    for (const file of files) {
        const text = fs.readFileSync(path.join(kMirrorDir, file), 'utf8');
        for (const block of text.split('[StructLayout').slice(1)) {
            const component = /partial struct (\w+) : IComponent/.exec(block);
            if (!component) continue;
            const names = [...block.matchAll(/^\s+public (?:readonly )?(?!struct |enum )[\w.<>?]+ (\w+)\s*;?\s*$/gm)].map((match) => match[1]);
            members.set(component[1], new Set(names));
        }
    }
    return members;
}

test('each field the stub reflects is a field of the engine component it stands in for', () => {
    const mirrors = mirrorMembers();
    const stub = JSON.parse(new StubAbi().reflectionJson());
    for (const component of stub.components) {
        const engineFields = mirrors.get(component.name);
        assert.ok(engineFields, `${component.name} has no C# mirror under ${kMirrorDir}`);
        for (const field of component.fields) {
            const member = field.name[0].toUpperCase() + field.name.slice(1);
            assert.ok(engineFields.has(member),
                `test/stub-abi.ts reflects ${component.name}.${field.name}, which the engine does not; ` +
                `its fields are ${[...engineFields].join(', ')}. Name the field as the component's header does.`);
        }
    }
});

test('the stub lays out Transform as the engine reflects it: the position a WorldPosition of three doubles, the basis in floats', () => {
    // PageReflectionTests pins the engine's Transform page fields; the stub's must be the same.
    const source = fs.readFileSync(path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../../../../Tests/WebLibrary/PageReflectionTests.cpp'), 'utf8');
    const body = /TransformGivesItsPositionAsAWorldPositionAndItsBasisAsFloats[\s\S]*?\n\}/.exec(source);
    assert.ok(body, 'PageReflectionTests.cpp has no Transform fields test');
    const engineFields = JSON.parse([...body[0].matchAll(/R"\((.*?)\)"/g)].map((match) => match[1]).join(''));
    const stub = JSON.parse(new StubAbi().reflectionJson()).components.find((component) => component.name === 'Transform');
    const pick = ({ name, tsName, kind, offset, size, count }) => ({ name, tsName, kind, offset, size, count });
    assert.deepEqual(stub.fields.map(pick), engineFields);
});

test('every field declared in components.d.ts matches a reflected engine component field', () => {
    const mirrors = mirrorMembers();
    const dts = fs.readFileSync(kComponentsDts, 'utf8');
    const interfaces = [...dts.matchAll(/^export interface (\w+)\s*\{([\s\S]*?)^\}/gm)];
    assert.ok(interfaces.length > 0, `${kComponentsDts} declares no exported component interfaces`);

    const drifted = [];
    for (const [, componentName, body] of interfaces) {
        const engineFields = mirrors.get(componentName);
        assert.ok(engineFields, `${componentName} in components.d.ts has no C# mirror under ${kMirrorDir}`);
        const engineTsNames = new Set([...engineFields].map(toTsName));
        const cleanBody = body.replace(/\/\*[\s\S]*?\*\//g, '').replace(/\/\/.*/g, '');
        const fields = [...cleanBody.matchAll(/^\s*(?:readonly\s+)?(\w+)\??\s*:/gm)].map((match) => match[1]);
        assert.ok(fields.length > 0, `components.d.ts interface ${componentName} parsed zero fields`);
        for (const field of fields) {
            if (!engineTsNames.has(field)) {
                drifted.push(`${componentName}.${field} (engine tsNames: ${[...engineTsNames].sort().join(', ')})`);
            }
        }
    }
    assert.deepEqual(drifted, [], `components.d.ts declares fields absent from the reflected engine mirrors:\n${drifted.join('\n')}`);
});
