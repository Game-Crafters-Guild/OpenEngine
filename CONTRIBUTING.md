# Contributing

This page says what a pull request needs before it can be merged. For a question, open an issue or ask on [Discord](https://discord.gg/ptyXSNz7NW).

## Before you start

- Open a pull request directly for a small fix. For a new feature or a change to a public API, open an issue first, so that the direction is agreed before the code exists.
- For a bug, open an issue with the version, the platform, the GPU, the steps, and the log.
- Keep one purpose in each pull request. A small defect in a file that you edit anyway can come along in its own commit.

## Build

[BUILD.md](BUILD.md) has the prerequisites and the steps for Windows, macOS, and Linux. Configure with the tests on:

```bat
cmake --preset vs2026-x64-local -DBUILD_TESTING=ON
cmake --build --preset vs2026-x64-local --config DebugFast --target Editor -j 12
```

Build the targets that compile the files you changed; you do not need the whole tree.

## Test

- Run the test suites that read or call the code you changed, each one whole and in one process ([BUILD.md, Tests](BUILD.md#tests)).
- A change in behavior comes with a test that fails without the change and passes with it.
- Put a new test beside the tests of the same module and register it under `BUILD_TESTING`.
- Code that runs each frame allocates nothing on the native or the managed heap after warm-up. Reuse storage from the `Memory` module.
- A claim about speed needs a measurement in a `Release` build: the hardware, the scene, and the numbers before and after.

## Code

[CodingStyle.md](CodingStyle.md) is the style guide. The repository has a `.clang-format`: format the lines that you changed (`git clang-format`, or Format Selection in your IDE), not the whole file. These points are missed most:

- **Use what exists.** Before you write math, a container, a string or path function, a drawing helper, or a UI control, look in `Engine/Modules/`, `Engine/Include/`, and `Apps/Editor/Include/`. A second implementation of something that the engine has will not be merged. If a shared piece lacks something, extend it in the module that owns it, in its own commit.
- **Put code in the module that owns the concept.** Settings, inspectors, post effects, dockable panels, and search items are registered from that module, not added to a central class such as `EditorApplication` or `InspectorPanel`.
- **Keep the public surface small.** Each new function has a caller in the engine. An API for games or scripts has a documentation page and a test instead.
- **Leave no old path.** When you replace something, update its callers and its assets, and delete the old code.
- **UI is `.uxml` and `.css`.** Layout and appearance are in these files; C++ sets a style only for a value that exists at run time. A CSS rule has one selector, and text is at least 12 px. See the guidelines for [editor UI](docs/contributing/editor-ui-guidelines.mdx) and [editor code](docs/contributing/editor-dev-guidelines.mdx).
- **Comments describe the code as it is now**, in one to three lines: an invariant, a unit, or a trap.
- **Script API:** after a change to a marked declaration, build the target `UpdateEngineApi` and commit the files that it writes ([Script API markers](docs/contributing/script-api-markers.mdx)).

The main modules in `Engine/Modules/`, from the bottom up:

- **Foundation**: `Logger`, `GenerationalVector`, `Types`
- **Core services**: `AssetCore`, `JobSystem`, `Memory`, `Platform`, `FileWatcher`, `Mathematics`
- **Content**: `AssetDatabase`, `AssetRuntime`, `Audio`, `Input`, `Text`
- **World**: `ECS`, `Physics`, `PhysicsECS`, `Rendering`, `UI`, `Scheduler`
- **Integration**: `Scripting`, `Graph`, and the version control modules

[docs/contributing/](docs/contributing/) has more guides for engine code.

## Documentation

- `docs/` is for the users of the engine. Update the page in the same pull request as the behavior. Each topic has one page.
- A page describes the engine as it is now, without a date or a change history. [docs/README.md](docs/README.md) shows the form of a page.
- Use American spelling. Text that a user reads does not name other engines, except in import features.

## Pull request

- Fill in the template: the problem as a user sees it, the change, how you tested it and on which platforms, and what you did not test.
- Name each new public symbol in one line: who calls it, and why no existing piece served.
- Add pictures from before and after to a visible change, from the same camera position. Put them into the pull request, not into the repository.
- If you wrote code with an AI tool, you must understand it, test it, and be able to explain it. Leave out signatures and attribution lines of tools.
- A maintainer reviews the pull request: first whether the change belongs in the engine and has the right shape, then the details. Answer with new commits, and do not force-push during a review.
- `main` can move by one large commit. When your branch no longer applies, merge `main` into it.
- A maintainer merges it as one squashed commit that names you as its author.
- A commit message has a short subject in the imperative ("Add …", "Fix …"), an empty line, and a body that says what changed and why.

## Platforms and dependencies

- Windows, macOS, and Linux must keep building. You do not need all three: say in the pull request which ones you built.
- A program reads its files from beside the executable, never from the source tree.
- A change to a third-party library is a patch in an overlay port under `cmake/ports/` (`cmake/macos-ports/` for macOS only), with a higher `port-version`. Read [cmake/ports/README.md](cmake/ports/README.md) first.
- New third-party code or content needs a license that allows its use here. Put the license and the source beside the files.

## License of your contribution

The engine has the [MIT license](LICENSE). With the box in the pull request template you certify the [Developer Certificate of Origin 1.1](https://developercertificate.org): you have the right to submit the work under this license. You keep your copyright. Commits need no sign-off line.

With your first contribution, add one line with your name or your account name to [AUTHORS.md](AUTHORS.md).

## What does not belong in a commit

- Passwords, keys, tokens, and personal data
- Screenshots and comparison pictures, except the images of a documentation page
- Generated files such as `.assetdb`, caches, build output, and logs
- Benchmark results, test reports, plans, notes, and TODO files
- Test projects that no test uses
