# ShaderReflect

`ShaderReflect` reflects one or more SPIR-V shader stages into merged JSON metadata or a `.shaderpkg` container, and inspects or edits existing `.shaderpkg` containers.

The executable stages to `bin/<config>/Tools/ShaderReflect` (`ShaderReflect.exe` on Windows). Cross-compile host builds use `Tools/ShaderReflectHost/`.

## Usage

```text
ShaderReflect [--vs path] [--fs path] [--cs path] [--ms path] [--gs path]
              [--out out.json|out.shaderpkg] [--recipe recipe.json]
ShaderReflect --inspect file.shaderpkg
ShaderReflect --list-chunks file.shaderpkg
ShaderReflect --read-chunk file.shaderpkg --chunk NAME=PATH [--chunk NAME=PATH ...]
ShaderReflect --append-chunk file.shaderpkg --chunk NAME=PATH [--chunk NAME=PATH ...]
ShaderReflect --strip-spirv-with-wgsl file.shaderpkg [file.shaderpkg ...]
ShaderReflect --help
```

## Options

| Flag | Description |
| --- | --- |
| `--vs <path>` | Vertex stage SPIR-V input file. |
| `--fs <path>` | Fragment stage SPIR-V input file. |
| `--cs <path>` | Compute stage SPIR-V input file. |
| `--ms <path>` | Mesh stage SPIR-V input file. |
| `--gs <path>` | Geometry stage SPIR-V input file. |
| `--out <path>` | Output file path. Writes a `.shaderpkg` container when the path ends with `.shaderpkg` (case-insensitive), or reflection metadata JSON otherwise. Omit to print reflection metadata JSON to stdout. |
| `--recipe <path>` | Path to a UTF-8 JSON recipe file. Command-line flags override recipe values when both are given. |
| `--inspect <file.shaderpkg>` | Decode the `meta-bin` chunk of a `.shaderpkg` container and print it as JSON to stdout. |
| `--list-chunks <file.shaderpkg>` | Print the chunk table of a `.shaderpkg` container as JSON (`[{"name", "type", "size"}, ...]`) to stdout. |
| `--read-chunk <file.shaderpkg>` | Extract one or more chunks named by `--chunk NAME=PATH` from a `.shaderpkg` container. |
| `--append-chunk <file.shaderpkg>` | Append one or more chunks named by `--chunk NAME=PATH` to an existing `.shaderpkg` container in place. |
| `--chunk <NAME=PATH>` | Chunk specification for `--read-chunk` (write chunk `NAME` to `PATH`) or `--append-chunk` (read bytes from `PATH` as chunk `NAME`). May be repeated. |
| `--strip-spirv-with-wgsl <file.shaderpkg...>` | Rewrite one or more `.shaderpkg` containers in place, removing each stage's `-spv` chunk when that stage also has a `-wgsl` chunk. Consumes all remaining arguments. |
| `--help` | Print usage, options, and exit codes to stdout and exit `0`. |

## Recipe JSON format

A `--recipe` file must be a UTF-8 JSON object. Recognized optional fields are `vs`, `fs`, `cs`, `ms`, `gs`, and `out`.

```json
{
  "vs": "path/to/shader.vert.spv",
  "fs": "path/to/shader.frag.spv",
  "out": "path/to/shader.shaderpkg"
}
```

- Every present recognized field must be a JSON string containing a UTF-8 file path.
- Absent fields are left unset. A `null` value is refused like any other non-string value: omit the key to leave it unset. An empty string leaves the field unset.
- Command-line flags take precedence over recipe fields when both are supplied.
- A missing or unreadable file, malformed JSON, a non-object root, or a recognized field with a non-string value fails with one error line on stderr and exit code `7`.

## Exit codes

| Code | Meaning |
| --- | --- |
| `0` | Success (including `--help`). |
| `1` | Invalid CLI arguments (malformed `--chunk`, `--read-chunk` or `--append-chunk` without `--chunk`) or no input stages provided. |
| `2` | Reflection disabled at build time (`RENDERING_ENABLE_SPIRV_REFLECTION=OFF`). |
| `3` | Failed to read a SPIR-V input file (cannot open or byte length is not a multiple of 4). |
| `4` | SPIR-V reflection failed. |
| `5` | Failed to encode or write an output file or `.shaderpkg` container. |
| `6` | Failed to open, validate, decode, or find a required chunk in an input `.shaderpkg` container. |
| `7` | Failed to open, parse, or validate a `--recipe` file, or failed to read a `--chunk` input file during `--append-chunk`. |
| `8` | Merged shader metadata failed validation (for example, descriptor conflicts or push-constant limit errors). |
