# Documentation

The engine's documentation, published on [openengine.dev/docs](https://openengine.dev/docs/) and readable here on github.com. Each page is an `.mdx` file in its area's folder. The site's sidebar lists the areas in this order:

- [`getting-started/`](getting-started/): a first project, running the Player headless, the MCP server and CLI, and the table that says [which engine system to use](getting-started/engine-systems.mdx)
- [`editor/`](editor/): the editor's panels and tools
- [`scripting/`](scripting/): C# and native C++ scripting, the ECS from code, paths, settings, and memory
- [`rendering/`](rendering/): the renderer, its effects, materials, and render pipelines
- [`terrain/`](terrain/): terrain detail, shadows, heightmaps, and grass
- [`input/`](input/): the input system
- [`physics/`](physics/): how a body moves, physics events and queries, mesh colliders, and floating bodies
- [`animation/`](animation/): retargeting, clip events, the glTF clip schema, and animation sources
- [`assets/`](assets/): asset identity, model extras, Unity import, texture compression, alpha coverage, and smart folders
- [`navigation/`](navigation/): the navigation surface and the agents that walk it
- [`ai/`](ai/): AI agents, the AI tick, and the inputs, tasks, sensors, and commands a game registers
- [`audio/`](audio/): playing sounds, the audio formats a project can import, and the audio mute
- [`ui/`](ui/): the UI API, game UI scaling, control defaults, text effects, and transforms
- [`packages/`](packages/): the package data model
- [`publishing/`](publishing/): game builds, Steam publishing, and the desktop Player's sources
- [`contributing/`](contributing/): material for engine contributors, from the scripting ABI to editor guidelines

Building the engine is in [`BUILD.md`](../BUILD.md), and contributing in [`CONTRIBUTING.md`](../CONTRIBUTING.md).

## The form of a page

- A page is one `.mdx` file: Markdown and the directives below, with no HTML, script, `import`, or JSX, and no `---` line in the body.
- The front matter has a `title` and a `description` of one sentence. Headings use sentence case, except for names in the editor's interface.
- File names are lowercase with hyphens. A new folder also gets a line in the list above.
- Link to another page by its relative path, with the extension. Link to a file in the root of the repository by its full address, `https://github.com/Game-Crafters-Guild/OpenEngine/blob/main/<file>`. Name a source file as inline code, without a link.
- A code block has a language and a `title`.
- An image is a real screenshot in `img/` beside the page, with alternative text and a caption in italics.
- A number for time or cost names the content, the hardware, the build configuration, and the date, or is rounded to an order of magnitude.
- Boxes are `:::note`, `:::tip`, `:::caution`, and `:::danger`. `:::steps` goes around a numbered list. An outer block has more colons than the block inside it.
- An API that exists in C++ and in C# is one set of tabs, C++ first. If one language has no call yet, its tab says so in a caution:

```markdown title="One API in C++ and in C#"
:::::tabs
::::tab[C++]

(the C++ code block)

::::
::::tab[C#]

:::caution[C# binding pending]
C# has no call for this yet.
:::

::::
:::::
```
