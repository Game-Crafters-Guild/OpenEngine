# @game-crafters-guild/openengine-web

The engine on a web page: a WebGPU renderer (clustered lighting, cascaded shadows, a physical sky) and an entity-component world behind a small TypeScript API.

**Early access (alpha).** The engine and this API change between releases. Install the newest prerelease with `npm install @game-crafters-guild/openengine-web@alpha`. A plain `npm install` takes the `latest` tag, which can be an older version.

The engine module and the engine pack carry third-party code and content; `THIRD_PARTY_NOTICES.md` beside this file holds their licenses.

The package holds the built engine, so a page needs no build step: the library (`opengine.mjs`), the engine module for one thread (`opengine-core.st.js` and `.wasm`) and for many (`opengine-core.mt.js` and `.wasm`), and the engine pack (`opengine-core.gepak`, the engine's shaders and textures).

Before you write your own sky, lamp, ground, water, or collision test, look in [Which engine system to use](#which-engine-system-to-use).

## A model with an orbit camera

```js
import { Engine, OrbitControls, Light } from '@game-crafters-guild/openengine-web';

const canvas = document.querySelector('canvas');
if (!canvas) throw new Error('The page needs a <canvas> element.');
const engine = await Engine.create({ canvas });
const scene = engine.scene;                                  // the engine's world
const robot = await scene.load('models/robot.glb');          // the model's root entity
robot.transform.position.set(0, 0, 0);                       // meters
const controls = new OrbitControls(scene.camera, canvas);    // drag to orbit, wheel to zoom, right-drag to pan
controls.target.copy(robot.bounds.center);
controls.pitch = -15;                                        // degrees: look down at it from above
scene.sun.intensity = 100_000;                               // lux: a clear noon
scene.sky.timeOfDay = 9.5;                                   // hours: the sun follows
const lamp = scene.create('lamp');                           // an empty entity
lamp.set(Light, { type: 'Point', intensity: 800 });          // add a component, or update it
engine.onFrame(dt => robot.transform.rotateWorldY(20 * dt)); // 20 degrees per second
engine.run();
```

<!-- engine-systems: Tools/Docs/generate_engine_systems.py writes this part -->

## Which engine system to use

Find what you need in these two tables before you write your own version of it. Write your own only when no row fits, and tell the user.

### Works on a page

| You need | Use | Do not use |
|---|---|---|
| A camera or a cart that follows a path | Compute the position in `engine.onFrame` and write it with `entity.transform.position.set(x, y, z)`. | A fixed step for each frame: multiply the speed by the frame time |
| Sky, sun, and time of day | `scene.sky.timeOfDay`, `scene.sky.latitude`, and `scene.sky.dayOfYear` move the sun. `scene.sun.intensity` is in lux. Stay between 6 and 18 hours: the night is not checked on the web. | A sky sphere, or a sun that you turn by hand |
| A brighter or a darker picture | `scene.camera.set(Camera, { exposureCompensation: 1 })` makes the picture one stop brighter. | Lamps or a sun with false strengths |
| A lamp | `scene.create('lamp').set(Light, { type: 'Point', intensity: 800 })`. | A bright material in place of a lamp |
| Soft light that bounces between surfaces | Preview: `scene.create('GI').set(DDGIVolume, {})`, and scale its transform around the model and its floor. | Extra lamps that fill the dark parts |
| An object with a shape of its own | `await scene.load(url)` with a `.glb` file. | Vertices that you write in code |
| Thousands of trees, rocks, or crates | Load the model once. For each copy, `scene.create()` and `entity.set(MeshRenderer, { meshId, materialAssetGuid, modelAssetGuid })` with the values of the loaded mesh, as `examples/instancing` does. | One merged mesh |
| Clips of a character | `model.animation.play('Run')` loops one clip. A page cannot blend two clips. | Bones that you turn in code |
| Keys, mouse, gamepad, and touch | The browser's own events. Keep the state in variables and read it one time in `engine.onFrame`. | Listeners that each move the player |
| Sound in the world, and music | The browser's Web Audio API. The library makes no sound. | A sound with the same strength at each distance |
| Menus and the display over the game | HTML and CSS over the canvas. | Letters made of meshes |

### In the engine, not on a page yet

The engine has these systems for games that its editor makes. This version of the package gives a page no supported way to use them, also when a declaration file names the component. Tell the user before you build a stand-in.

| You need | The engine's system | On a page today |
|---|---|---|
| Ground, hills, and mountains | `Terrain`, `TerrainModifierVolume`, `TerrainNoiseEffect` | Load the ground as a glTF model. |
| A valley, a plateau, a crater, or a flat building site | `TerrainModifierVolume`, `TerrainFlattenEffect`, `TerrainHeightOffsetEffect`, `TerrainStampEffect` | Model the shape into the glTF ground. |
| Snow, rock, dirt, and grass ground by height and slope | `TerrainSurfaceRulesEffect`, `TerrainPaintLayerEffect` | Give the glTF ground its materials in the modeling tool. |
| The height of the ground at a point | `Ground.TryGetHeight` | Use a flat floor, or keep the heights of your ground model in a table of your own. |
| Grass | `TerrainGrass` | Leave it out, or put it into the glTF model. |
| Wind | `WindVolume` | Leave it out. Nothing on a page reads the wind. |
| A road, a path, or a ski run | `SplineComponent`, `SplineExtrude` | Model the road into the glTF ground. |
| A junction or a town square | `SplineNetworkMember`, `SplinePaving` | Model the junction into the glTF ground. |
| A fence, a wall, or a barrier | `SplineFence`, `SplineWall`, `SplinePlacement` | Place copies of one glTF piece in a loop. |
| Open sea, and boats on it | `OceanRenderer`, `OceanSurface`, `OceanWaveSpectrum`, `PhysicsBody`, `OceanBuoyancy` | Leave it out, or load a flat glTF surface if the user accepts it. |
| A lake or a pond | `SplineComponent`, `SplineExtrude` | Load a flat glTF surface if the user accepts it. |
| A river or a stream | `OceanRenderer`, `OceanSurface`, `SplineComponent`, `OceanSplineInput`, `TerrainModifierVolume`, `TerrainHeightOffsetEffect` | Load a flat glTF surface if the user accepts it. |
| Clouds | `VolumetricClouds`, `PostProcessVolume` | Leave them out. The sky is clear. |
| Haze, mist, and fog | `HeightFogEffect`, `PostProcessVolume`, `VolumetricFogEffect` | Leave it out. |
| Snowfall, spray, smoke, and sparks | `ParticleEmitter3D`, `ParticleRenderer` | Leave them out. |
| The look of the picture: contact shade, glow, color, dark corners, and focus | `PostProcessVolume`, `AmbientOcclusionEffect`, `BloomEffect`, `ColorGradeEffect`, `VignetteEffect`, `DepthOfFieldEffect` | Set the exposure and the time of day. Leave the other effects out. |
| Reflections on wet or polished ground | `ScreenSpaceReflectionsEffect`, `PostProcessVolume` | Leave them out. |
| Things that fall, collide, and push | `PhysicsBody`, `PhysicsCollider`, `BoxColliderShape`, `SphereColliderShape`, `CapsuleColliderShape` | Move objects in `engine.onFrame`. Nothing collides on a page. |
| A player that walks | `CharacterController` | Move the model on a flat floor through `entity.transform`, and play its clips. |
| Characters that find their way | `NavigationSurface`, `NavigationAgent` | Move the model along points that you choose. |
| A start screen that hides unfinished work | `SceneLoader.IsReadyToShow`, `SplineRecipes.IsSceneSettled` | Show the bytes that `onProgress` reports, and lift the cover when `scene.load` resolves. No call says that each texture and shader is ready. |

<!-- engine-systems: end -->

## Serve the package

Serve the package's folder as it is, with all its files together. The page maps the library's name to `opengine.mjs` before its module script:

```html
<script type="importmap">{ "imports": { "@game-crafters-guild/openengine-web": "./openengine-web/opengine.mjs" } }</script>
```

The library loads the engine module and the engine pack from the folder that `opengine.mjs` is served from. A bundler that copies the library's code into its own output file breaks this. Then copy the package's files into a folder that your site serves, and pass the address of that folder as `coreUrl`. The address must be absolute and must end in `/`:

```js
import { Engine } from '@game-crafters-guild/openengine-web';

const canvas = document.querySelector('canvas');
if (!canvas) throw new Error('The page needs a <canvas> element.');
const engine = await Engine.create({ canvas, coreUrl: new URL('/openengine-web/', location.href).href });
engine.run();
```

## The ten calls

| Call | What it does |
|---|---|
| `Engine.create({ canvas, threads, maxDrawingBufferPixels })` | Loads the engine, starts WebGPU on the canvas, and makes a world with a camera, a sun and a sky. The page sizes the canvas: its CSS size, or its `width` and `height` attributes when no CSS sizes it; the drawing buffer is that size times `devicePixelRatio`, lowered to fit `maxDrawingBufferPixels` (1,000,000 on a phone or tablet by default, no limit elsewhere; `Infinity` lifts it). |
| `engine.run()` | Starts the frame loop (`engine.pause()` stops it). |
| `scene.load(url)` | Fetches a glTF or GLB model and places it; resolves to its root entity. Each call places another copy; a URL is fetched once and later calls reuse it. The URL must end in a file name with its extension (`robot.glb`), and a `.gltf` must embed its buffers and images. |
| `scene.create(name)` | Makes an empty entity; `scene.create({ name, mesh: 'plane' })` makes one that draws a built-in mesh (`'plane'`, `'cube'`, `'sphere'`, `'capsule'`, with the default material). The plane, the cube and the sphere are 1 m wide; the capsule is 1 m wide and 2 m tall. |
| `entity.transform` | `position` (meters), `rotation` (degrees), `quaternion`, `scale`, `parent`, `rotateX/Y/Z(degrees)` about the entity's own axes, `rotateWorldY(degrees)` about the world's up axis through the entity's position (exact under parents of uniform scale, mirrored or not; nothing under a parent scaled to zero or flattened). A positive turn takes +Y toward +Z about X, +Z toward +X about Y (clockwise seen from above) and +X toward +Y about Z. |
| `scene.camera` + `OrbitControls` | The camera entity, and mouse orbit, zoom and pan around `controls.target`. |
| `scene.sun` + `scene.sky` | The sun's `intensity` (lux) and `color`; the sky's `timeOfDay` (hours), `latitude`, `dayOfYear`, `northHeading` (degrees). |
| `engine.onFrame(dt => ...)` | Runs a function every frame before the engine's systems, with the time step in seconds. |
| `entity.get / set` | Reads or writes one component on an entity, as a live view. |
| `await engine.dispose()` | Stops the engine and frees the GPU device and memory; resolves when the engine is gone. |

## Adding a component to an entity

Every entity is a set of components, and `entity.set(Component, values)` is the one call that adds one: `lamp.set(Light, { type: 'Point', intensity: 800 })` gives the entity a `Light` when it has none and otherwise updates the named fields, leaving the rest as they are. `entity.add(Light)` adds a component with the engine's defaults (and throws if the entity already has one), `entity.remove(Light)` takes it off, and `entity.has(Light)` asks. `entity.get(Light)` returns a live view, or `undefined` when the entity has no `Light`: reading `view.intensity` reads the engine, and assigning it writes the engine, so a value the engine changes (an animation, the sky driving the sun) is what the page sees next. The types name the components and their fields, so an editor completes them and a typo is a compile error: `Light`, `Camera`, `MeshRenderer`, `SkyEnvironment`, `DDGIVolume`, `LocalBounds` and `Transform` are exported beside `Engine`, with their fields in camelCase and their units in the documentation of each field. `types/components.d.ts` lists every component that the engine reflects, with its fields, for reading: the library does not export the others yet. A field that refers to another entity takes and returns an `Entity`, or null for none (`sky.set(SkyEnvironment, { sunLight: sun })`), and an asset field an `AssetRef` (`{ guid }`). `Transform` is on every entity, so `add` and `remove` do not take it.

Two views are written by hand rather than generated from a component: `entity.transform` (position, rotation and scale over the Transform's `position` and `basis`, and the hierarchy: `parent` and `children`) and `entity.bounds` (the LocalBounds box, which has no reflected field type, read for the page by the engine module). `entity.transform.children` lists the entities parented to it: a loaded model's root has its meshes below it, each with a `MeshRenderer` a page can read or copy onto entities of its own. `entity.id` is the entity's text, `index:version` (for example `5123:1`), the form the engine's error messages use: compare entities as objects or by this text, never as numbers.

## A floor and global illumination

`scene.create({ name: 'Floor', mesh: 'plane' })` makes a 1 m plane facing up; scale it through its transform (`floor.transform.scale.set(100, 1, 100)`) and place it at the model's feet (`model.bounds.min.y`). Global illumination is a `DDGIVolume`: a box of light probes, sized and placed by its entity's transform, that lights everything inside it with the sunlight and skylight bouncing off the surfaces around it, so a model's underside picks up the floor's light. `scene.create('GI').set(DDGIVolume, {})` adds one at the engine's defaults; scale it to enclose the model and the floor near it, or set `fit: 'FollowCamera'` to keep it centred on the camera. It costs GPU time every frame. On the web it runs without probe depth for now, so creases and contact shadows can darken; the model viewer offers it as a preview, opened with `?gi=1`.

## Exposure and emission

The camera meters the scene's geometry, not the sky, and exposes its average to middle gray, like a photograph. `scene.camera.set(Camera, { exposureCompensation: 2 })` brightens the picture by two stops (a negative value darkens it), in any of the camera's exposure modes; the model viewer opens at 0 and offers a slider. A model's emissive materials glow at the brightness the file gives them; `scene.load(url, { emissiveStrength: 8 })` multiplies it (0 or more, default 1). The materials belong to the URL, so every copy of that model shows the strength of its latest load.

## Resolution and anti-aliasing

By default the camera draws with 4x MSAA at the drawing buffer's full resolution. On a phone, the GPU time of a frame follows the number of pixels that it shades, so a lower render scale is the strongest way to make a frame faster. Two `Camera` fields control this:

- `antiAliasing`: `0` is the engine default (MSAA). Other values are the mode plus one: `1` is off, `2` is MSAA (the sample count comes from `msaaSamples`), and `3` is TAA. The web pipeline has no pass for `4` (FXAA), `5` (SMAA) or `6` (two-frame FXAA), so these give no anti-aliasing on a page.
- `renderScale`: `0` uses the engine's scale, which is 1. A value below 1 draws the scene at that fraction of the width and height, then scales the result up to the canvas. TAA does the upscale when it runs. The user interface is not scaled.

A render scale works with every anti-aliasing mode. With MSAA the camera draws and resolves its samples at the lower resolution, then scales the resolved image up to the canvas.

```js
import { Camera, Engine } from '@game-crafters-guild/openengine-web';

const canvas = document.querySelector('canvas');
if (!canvas) throw new Error('The page needs a <canvas> element.');
const engine = await Engine.create({ canvas });
engine.scene.camera.set(Camera, { renderScale: 0.5 });   // the default MSAA at half width and height
engine.run();
// engine.scene.camera.set(Camera, { antiAliasing: 0, renderScale: 0 }) restores the defaults.
```

On a Pixel 6 with a one-megapixel drawing buffer, TAA at a render scale of 0.5 made the frame 3 to 4 times faster than the default. The image is softer. Compare both on your own page before you choose.

## Many entities at once

`entity.transform` and `entity.get` make one engine call per field, which is right for a few entities and too slow for thousands every frame. `scene.query([Light], { write: [Transform] })` names the entities that have every listed component, and its `forEachChunk(chunk => ...)` hands them over a chunk at a time, about a hundred per engine call. `chunk.count` is how many the chunk holds and `chunk.entity(i)` returns one as an `Entity`. `chunk.floats(Transform, 'basis')` returns the field for the whole chunk as floats: element `k` of entity `i` is `values[offset + i * stride + k]`. `chunk.doubles(Transform, 'position')` returns a `Double` or `WorldPosition` field the same way, as a `Float64Array` (a position is three doubles, x, y and z).

- A component listed in `write` is the engine's own memory: assigning to `values` changes the entities, and the engine sees the change (a moved `Transform` moves its entity on the next frame).
- Listing a component in `write` marks every entity the walk visits as changed, whether or not the page assigned to it: the engine then recomputes those entities' world transforms and uploads them again the next frame. A component the page only reads belongs in `read`.
- A component listed only in `read` comes as a copy.
- `floats` reads `Float`, vector, `Quat`, `Color` and `Mat4` fields; a `Mat4` is column-major, with the translation at elements 12 to 14.
- A Transform is a `position` (three doubles, meters relative to the parent) and a `basis` (nine floats, rotation times scale, column-major). Read and write the position with `doubles`, so that a position far from the origin keeps its precision; the basis with `floats`.

While `forEachChunk` runs, the world holds still. Creating or destroying entities, adding or removing components and reparenting throw; make them after it returns. The arrays are valid until the callback returns or calls into the engine. Make the query once and run it every frame.

```js
import { Engine, MeshRenderer, Transform } from '@game-crafters-guild/openengine-web';

const canvas = document.querySelector('canvas');
if (!canvas) throw new Error('The page needs a <canvas> element.');
const engine = await Engine.create({ canvas });
const rising = engine.scene.query([MeshRenderer], { write: [Transform] });
engine.onFrame((dt) => rising.forEachChunk((chunk) => {
    const { values, offset, stride } = chunk.doubles(Transform, 'position');
    for (let i = 0; i < chunk.count; ++i) values[offset + i * stride + 1] += 0.5 * dt; // up 0.5 m/s
}));
engine.run();
```

## Playing a model's animation

A skinned model with animation clips plays them through `entity.animation` on the entity `scene.load` returned: `fox.animation.clips` lists the clip names in the model's order, `fox.animation.play('Run', { speed: 1.5 })` plays one, looping, at a multiple of its authored rate (default 1), and `fox.animation.pause()` holds the pose. `fox.animation.time` reads the time in seconds of the clip that plays now; it throws until a clip plays. Calling `play` for the clip that is already playing keeps its place, so it changes the speed or resumes after a pause; another clip starts from its beginning. A clip name the model does not have throws, naming the ones it has. A change takes effect on the next frame. The model rests in its bind pose until the page plays a clip.

```js
import { Engine } from '@game-crafters-guild/openengine-web';

const canvas = document.querySelector('canvas');
if (!canvas) throw new Error('The page needs a <canvas> element.');
const engine = await Engine.create({ canvas });
const fox = await engine.scene.load('models/Fox.glb');      // a skinned model with clips
fox.animation.play(fox.animation.clips[0], { speed: 1.5 }); // its first clip, half again as fast
engine.run();
```

## Units and axes

Meters; degrees in `transform`, `OrbitControls`, `scene.sun` and `scene.sky`; the component views keep the engine's own units, which are radians for angles unless a field says degrees; lux for the sun; hours for `timeOfDay`; seconds for `dt`. The axes are left-handed: +X right, +Y up, +Z forward, and cameras and lights look along their entity's +Z.

## One thread or many

The engine comes in two builds. The single-threaded build works on any host. The threaded build runs the engine's job system on a pool of Web Workers, which needs `SharedArrayBuffer`, which the browser grants only to a cross-origin isolated page: one served with the `Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: require-corp` headers. `Engine.create({ canvas, threads: 'auto' })`, the default, takes the threaded build when the page is isolated and the single-threaded one otherwise, and logs which it picked and why.

On a host that cannot set headers, such as GitHub Pages, a small service worker adds them. Its scope is the folder it is served from, and it must cover the page and the engine module both, because the threaded build starts its workers from `opengine-core.mt.js`: a worker script outside the scope is not isolated and the threaded build never starts. The package ships `coi-serviceworker.js` beside the engine module, in the package's root folder, so serve your pages from that folder or below it and load the worker from there first, configured for `require-corp`. The examples, in `examples/<name>/`, load it as `../../coi-serviceworker.js`:

```html
<script>window.coi = { coepCredentialless: () => false };</script>
<script src="../../coi-serviceworker.js"></script>
```

The first visit registers the worker and reloads the page once; every later visit is isolated from the start.

A model or texture from another origin loads only when its host answers with CORS headers (`Access-Control-Allow-Origin`), under either build: `scene.load` reads the file's bytes, and a browser hands a page another origin's bytes only with CORS (`Cross-Origin-Resource-Policy` alone does not do it). Serve assets from the page's own origin, or from a host that sends those headers.

## While a model loads

The engine keeps running while a model loads: frames, `onFrame` callbacks, the orbit camera and every other call work as usual, and the promise `scene.load` returns resolves on the first frame after the engine has the model. Loads run one at a time, in the order they were asked for; a load started from an `onFrame` callback begins after that frame. A load also completes before `engine.run()`, so a page can await its model first and start the frame loop after.

## Download progress

The engine is a large download, and on a slow connection it takes minutes. A first visit loads the library, one engine module and the whole engine pack. In version `2026.11.0-alpha.2`, with the threaded module, that is 58 MB from a server that compresses the files with gzip, and 457 MB from a server that does not: turn on compression for `.js`, `.wasm` and `.gepak` files. `Engine.create({ canvas, onProgress })` and `scene.load(url, { onProgress })` report the downloads as `{ phase, loaded, total }`, so a page can draw a bar and say how far it is. The bytes are network bytes when the server sends `Content-Length` (a file it compresses counts its compressed size), and otherwise the file's decompressed bytes; `loaded / total` is the fraction done either way, so show a percentage rather than megabytes. `total` is 0 while a size is unknown: a model the server compresses has none until it has arrived (draw the bar without a value then).

```js
import { Engine } from '@game-crafters-guild/openengine-web';

const canvas = document.querySelector('canvas');
const status = document.querySelector('output');
if (!canvas || !status) throw new Error('The page needs a <canvas> and an <output>.');
const phases = new Map();
const engine = await Engine.create({ canvas, onProgress: ({ phase, loaded, total }) => {
    phases.set(phase, { loaded, total });
    const sum = [...phases.values()].reduce((a, b) => ({ loaded: a.loaded + b.loaded, total: a.total + b.total }));
    status.value = `Loading the engine ${Math.floor((100 * sum.loaded) / sum.total)}%`;
} });
const model = await engine.scene.load('models/robot.glb', { onProgress: ({ loaded, total }) => { /* the 'model' phase */ } });
```

`Engine.create` reports two phases, the engine module (`'wasm'`) and the engine pack (`'pack'`, when the folder serves it as parts), which download side by side: both report their totals, with `loaded` 0, before either reports bytes, so their sum is the whole download from the first report. `loaded` never decreases and each phase ends with `loaded` equal to `total`. With `onProgress`, `scene.load` fetches the model itself and hands the engine the bytes; a URL the engine already has reports nothing. A pack served whole (one `opengine-core.gepak`), as the npm package ships it, is fetched by the engine module inside `Engine.create` and reports no progress: the bar is then full while the pack still downloads, so also show a text until `Engine.create` resolves.

## Examples

`examples/model-viewer` is one page: pick a sample model or open your own `.glb` (or a `.gltf` with its buffers and images embedded; FBX is not supported on the web), orbit it, set the time of day, stand it on a floor, play its animation clips, and show the frame rate with F. It opens on the Fox sample playing its first clip. The panel's Animation section lists the shown model's clips (`entity.animation`), with a speed slider and a pause button, and names the playing clip beside the title of the closed panel; for a model without clips the section stays disabled and says so. Its engine calls are `main.js`; the control panel is `panel.js` and `panel.css` beside it. The Damaged helmet's model is CC BY-NC 4.0: its credit, shown while it is on screen, says so, and the page stays non-commercial. The SciFi and Flight helmets in its list are hosted by the demo site (`models/` beside the package); a copy of the package served elsewhere lists them but cannot load them. `coi-serviceworker.js` sits in the package root, beside the engine module; the models are loaded by URL from their sources, listed with their licenses in `examples/ASSET_PROVENANCE.md`.

`examples/instancing` draws one model up to 100,000 times: each copy is an entity with its own `Transform` and the loaded model's `MeshRenderer` fields, placed on a spiral. With `?turntable=1` in the page's URL the panel has a turning switch: switched on, every copy turns about world up in `onFrame` through one `scene.query` over the copies' `Transform` (see Many entities at once). The switch is available only with the flag, and it starts off: the engine moves and uploads every turned copy again in each frame, so the cost grows with the count. A slider sets the count and F shows the frame rate. The web renderer draws the copies of a mesh as instances, not with one draw call for each copy. The page makes several engine calls to create and place each copy. The pages share their status line, download bar and frame-rate readout through `examples/shared/page-status.js`.

## Known issues (alpha)

- The model viewer's time of day runs from 6:00 to 18:00. The night hours are not checked on the web yet: a page that sets `scene.sky.timeOfDay` to an hour outside this range can show a black picture.

## Browsers

WebGPU is required: current Chrome and Edge; Safari and Firefox where they ship WebGPU. `Engine.create` rejects with a message naming the browsers when `navigator.gpu` is missing.
