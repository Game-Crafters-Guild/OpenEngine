"""Tests the cook's SPIR-V passes.

The pass tests build small modules word by word and need no shader tool. The cook tests cook small
shaders through shadercook.CookFile and need glslc, spirv-opt and spirv-val (the Vulkan SDK) and naga
(toolchain/setup.py), found the way the cook finds them; without them those tests are skipped and the
run exits 125, which CTest reports as SKIPPED. The WMI tests keep a query of Windows out of every script
of Tools: when WMI answers late, the query can crash the interpreter.
"""
import ast
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))

import shadercook  # noqa: E402

kMagic = 0x07230203
kVersion13 = 0x00010300
kBoundWord = 3

# Opcodes and operands of the test modules that the cook does not name.
kOpCapability = 17
kOpMemoryModel = 14
kOpTypeFunction = 33
kOpConstant = 43
kOpConstantComposite = 44
kOpSpecConstant = 50
kOpLabel = 248
kOpLoad = 61
kOpIAdd = 128
kOpAtomicIAdd = 234
kOpReturn = 253
kOpFunctionEnd = 56
kCapabilityShader = 1
kCapabilityInt64 = 11
kDecorationSpecId = 1
kStorageClassFunction = 7
kStorageClassWorkgroup = 4

# Ids of the shared part of every module.
kVoid, kFunctionType, kUint, kInt, kV2Uint, kV2Int = 1, 2, 3, 4, 5, 6
kUintPointer, kIntWorkgroupPointer, kWorkgroupInt = 7, 8, 9
kUint0, kUint2, kUint5, kSpecUint, kV2UintConstant = 10, 11, 12, 13, 14
kUlong, kUlong5 = 15, 16
kMain, kEntry, kLocal = 20, 21, 22
kFirstBodyId = 30

# The image part of the sampling modules, and their first body id.
kOpTypeFloat = 22
kOpBranch = 249
kOpImageSampleImplicitLod = 87
kStorageClassUniformConstant = 0
kFloat, kV2Float, kV4Float, kImage, kSampler, kSampledImage = 100, 101, 102, 103, 104, 105
kImagePointer, kSamplerPointer, kImageVariable, kSamplerVariable = 106, 107, 108, 109
kFloatHalf, kV2FloatHalf = 110, 111
kFirstSamplingId = 120


def Op(opcode: int, *operands: int) -> tuple[int, ...]:
    return ((len(operands) + 1) << 16 | opcode, *operands)


def SamplingTypes() -> list[tuple[int, ...]]:
    return [
        Op(kOpTypeFloat, kFloat, 32),
        Op(shadercook.kOpTypeVector, kV2Float, kFloat, 2),
        Op(shadercook.kOpTypeVector, kV4Float, kFloat, 4),
        Op(shadercook.kOpTypeImage, kImage, kFloat, 1, 0, 0, 0, 1, 0),
        Op(shadercook.kOpTypeSampler, kSampler),
        Op(shadercook.kOpTypeSampledImage, kSampledImage, kImage),
        Op(shadercook.kOpTypePointer, kImagePointer, kStorageClassUniformConstant, kImage),
        Op(shadercook.kOpTypePointer, kSamplerPointer, kStorageClassUniformConstant, kSampler),
        Op(shadercook.kOpVariable, kImagePointer, kImageVariable, kStorageClassUniformConstant),
        Op(shadercook.kOpVariable, kSamplerPointer, kSamplerVariable, kStorageClassUniformConstant),
        Op(kOpConstant, kFloat, kFloatHalf, 0x3F000000),
        Op(kOpConstantComposite, kV2Float, kV2FloatHalf, kFloatHalf, kFloatHalf),
    ]


def Head(int64: bool = False, sampling: bool = False) -> list[tuple[int, ...]]:
    capabilities = [Op(kOpCapability, kCapabilityShader)]
    if int64:
        capabilities.append(Op(kOpCapability, kCapabilityInt64))
    long_types = []
    if int64:
        long_types = [Op(shadercook.kOpTypeInt, kUlong, 64, 0), Op(kOpConstant, kUlong, kUlong5, 5, 0)]
    return capabilities + [
        Op(kOpMemoryModel, 0, 1),
        Op(shadercook.kOpDecorate, kSpecUint, kDecorationSpecId, 0),
        Op(shadercook.kOpTypeVoid, kVoid),
        Op(kOpTypeFunction, kFunctionType, kVoid),
        Op(shadercook.kOpTypeInt, kUint, 32, 0),
        Op(shadercook.kOpTypeInt, kInt, 32, 1),
        Op(shadercook.kOpTypeVector, kV2Uint, kUint, 2),
        Op(shadercook.kOpTypeVector, kV2Int, kInt, 2),
        Op(shadercook.kOpTypePointer, kUintPointer, kStorageClassFunction, kUint),
        Op(shadercook.kOpTypePointer, kIntWorkgroupPointer, kStorageClassWorkgroup, kInt),
        Op(shadercook.kOpVariable, kIntWorkgroupPointer, kWorkgroupInt, kStorageClassWorkgroup),
        Op(kOpConstant, kUint, kUint0, 0),
        Op(kOpConstant, kUint, kUint2, 2),
        Op(kOpConstant, kUint, kUint5, 5),
        Op(kOpSpecConstant, kUint, kSpecUint, 7),
        Op(kOpConstantComposite, kV2Uint, kV2UintConstant, kUint5, kUint5),
        *long_types,
        *(SamplingTypes() if sampling else []),
        Op(shadercook.kOpFunction, kVoid, kMain, 0, kFunctionType),
        Op(kOpLabel, kEntry),
        Op(shadercook.kOpVariable, kUintPointer, kLocal, kStorageClassFunction),
    ]


def Module(body: list[tuple[int, ...]], bound: int, int64: bool = False, sampling: bool = False) -> bytes:
    words = [kMagic, kVersion13, 0, bound, 0]
    for instruction in Head(int64, sampling) + body + [Op(kOpReturn), Op(kOpFunctionEnd)]:
        words.extend(instruction)
    return b"".join(word.to_bytes(4, "little") for word in words)


def AtomicAdd(result: int, value: int) -> tuple[int, ...]:
    return Op(kOpAtomicIAdd, kInt, result, kWorkgroupInt, kUint2, kUint0, value)


def Bound(spv: bytes) -> int:
    return int.from_bytes(spv[kBoundWord * 4:(kBoundWord + 1) * 4], "little")


class WmiTests(unittest.TestCase):
    # An audit hook sees each query and each process, and cannot be removed: the search runs in its own interpreter.
    def test_the_search_for_a_tool_starts_no_query_and_no_process(self):
        search = ("import sys; sys.dont_write_bytecode = True; sys.path.insert(0, sys.argv[1]); import shadercook; "
                  "seen = []; sys.addaudithook(lambda name, _: seen.append(name)); shadercook.FindTool('naga', None); "
                  "print([name for name in seen if name in ('_wmi.exec_query', 'subprocess.Popen')])")
        result = subprocess.run([sys.executable, "-I", "-c", search, str(Path(shadercook.__file__).parent)],
                                capture_output=True, text=True, check=True)
        self.assertEqual(result.stdout.strip(), "[]")

    def test_no_script_of_tools_calls_a_function_of_platform_that_asks_wmi(self):
        asks = {"system", "node", "release", "version", "machine", "processor", "uname", "platform", "win32_ver"}
        repository = Path(__file__).resolve().parents[2]
        # Not a walk of the folder: Tools/emsdk/setup.sh installs an SDK with thousands of scripts below it.
        scripts = subprocess.run(["git", "-C", str(repository), "ls-files", "-z", "--", "Tools/*.py"],
                                 capture_output=True, encoding="utf-8", check=True).stdout.split("\0")[:-1]
        self.assertIn("Tools/ShaderCook/shadercook.py", scripts)
        found = [f"{script}:{node.lineno}" for script in scripts
                 for node in ast.walk(ast.parse((repository / script).read_text(encoding="utf-8")))
                 if isinstance(node, ast.ImportFrom) and node.module == "platform"
                 or isinstance(node, ast.Attribute) and node.attr in asks
                 and isinstance(node.value, ast.Name) and node.value.id == "platform"]
        self.assertEqual(found, [], "use sys.platform or os.uname()")


class CountBitsInTheOperandsTypeTests(unittest.TestCase):
    def assertRewritten(self, before: list, after: list, bound: int) -> None:
        patched = shadercook.CountBitsInTheOperandsType(Module(before, bound))
        self.assertEqual(Bound(patched), bound + 1, "the new count's id must raise the header's id bound")
        self.assertEqual(patched, Module(after, bound + 1))

    def test_a_uint_count_into_an_int_atomic_is_counted_as_uint_and_bitcast_in_place(self):
        load, count, atomic = kFirstBodyId, kFirstBodyId + 1, kFirstBodyId + 2
        new = kFirstBodyId + 3
        self.assertRewritten(
            [Op(kOpLoad, kUint, load, kLocal), Op(shadercook.kOpBitCount, kInt, count, load),
             AtomicAdd(atomic, count)],
            [Op(kOpLoad, kUint, load, kLocal), Op(shadercook.kOpBitCount, kUint, new, load),
             Op(shadercook.kOpBitcast, kInt, count, new), AtomicAdd(atomic, count)],
            new)

    def test_a_vector_operand_is_counted_in_its_vector_type(self):
        count, sum_, new = kFirstBodyId, kFirstBodyId + 1, kFirstBodyId + 2
        self.assertRewritten(
            [Op(shadercook.kOpBitCount, kV2Int, count, kV2UintConstant), Op(kOpIAdd, kV2Int, sum_, count, count)],
            [Op(shadercook.kOpBitCount, kV2Uint, new, kV2UintConstant),
             Op(shadercook.kOpBitcast, kV2Int, count, new), Op(kOpIAdd, kV2Int, sum_, count, count)],
            new)

    def test_a_spec_constant_operand_is_counted_in_its_type(self):
        count, atomic, new = kFirstBodyId, kFirstBodyId + 1, kFirstBodyId + 2
        self.assertRewritten(
            [Op(shadercook.kOpBitCount, kInt, count, kSpecUint), AtomicAdd(atomic, count)],
            [Op(shadercook.kOpBitCount, kUint, new, kSpecUint), Op(shadercook.kOpBitcast, kInt, count, new),
             AtomicAdd(atomic, count)],
            new)

    def test_a_module_whose_count_types_agree_comes_back_unchanged(self):
        spv = Module([Op(shadercook.kOpBitCount, kUint, kFirstBodyId, kUint5)], kFirstBodyId + 1)
        self.assertEqual(shadercook.CountBitsInTheOperandsType(spv), spv)

    def test_a_64_bit_operand_is_left_alone_because_a_bitcast_cannot_change_the_width(self):
        spv = Module([Op(shadercook.kOpBitCount, kInt, kFirstBodyId, kUlong5)], kFirstBodyId + 1, int64=True)
        self.assertEqual(shadercook.CountBitsInTheOperandsType(spv), spv)


def LoadImageAndSampler(image: int, sampler: int) -> list[tuple[int, ...]]:
    return [Op(kOpLoad, kImage, image, kImageVariable), Op(kOpLoad, kSampler, sampler, kSamplerVariable)]


def MakeSampledImage(result: int, image: int, sampler: int) -> tuple[int, ...]:
    return Op(shadercook.kOpSampledImage, kSampledImage, result, image, sampler)


def Sample(result: int, sampled: int) -> tuple[int, ...]:
    return Op(kOpImageSampleImplicitLod, kV4Float, result, sampled, kV2FloatHalf)


class MakeSampledImagesInTheirReadersBlockTests(unittest.TestCase):
    def assertRewritten(self, before: list, after: list, bound: int) -> None:
        patched = shadercook.MakeSampledImagesInTheirReadersBlock(Module(before, bound, sampling=True))
        self.assertEqual(Bound(patched), bound + 1, "the new sampled image's id must raise the header's id bound")
        self.assertEqual(patched, Module(after, bound + 1, sampling=True))

    def test_a_sample_in_a_later_block_gets_a_sampled_image_of_its_own_block(self):
        image, sampler, sampled, later, color = range(kFirstSamplingId, kFirstSamplingId + 5)
        new = kFirstSamplingId + 5
        self.assertRewritten(
            [*LoadImageAndSampler(image, sampler), MakeSampledImage(sampled, image, sampler),
             Op(kOpBranch, later), Op(kOpLabel, later), Sample(color, sampled)],
            [*LoadImageAndSampler(image, sampler),
             Op(kOpBranch, later), Op(kOpLabel, later), MakeSampledImage(new, image, sampler), Sample(color, new)],
            new)

    def test_the_reads_of_one_later_block_share_one_new_sampled_image_and_a_read_in_place_keeps_the_original(self):
        image, sampler, sampled, later, first, second, third = range(kFirstSamplingId, kFirstSamplingId + 7)
        new = kFirstSamplingId + 7
        self.assertRewritten(
            [*LoadImageAndSampler(image, sampler), MakeSampledImage(sampled, image, sampler), Sample(first, sampled),
             Op(kOpBranch, later), Op(kOpLabel, later), Sample(second, sampled), Sample(third, sampled)],
            [*LoadImageAndSampler(image, sampler), MakeSampledImage(sampled, image, sampler), Sample(first, sampled),
             Op(kOpBranch, later), Op(kOpLabel, later), MakeSampledImage(new, image, sampler),
             Sample(second, new), Sample(third, new)],
            new)

    def test_a_module_whose_sampled_images_are_read_in_their_own_block_comes_back_unchanged(self):
        image, sampler, sampled, later, color = range(kFirstSamplingId, kFirstSamplingId + 5)
        spv = Module([Op(kOpBranch, later), Op(kOpLabel, later), *LoadImageAndSampler(image, sampler),
                      MakeSampledImage(sampled, image, sampler), Sample(color, sampled)],
                     kFirstSamplingId + 5, sampling=True)
        self.assertEqual(shadercook.MakeSampledImagesInTheirReadersBlock(spv), spv)


kCookTools = ("glslc", "spirv-opt", "spirv-val", "naga")
kFoundCookTools = {name: shadercook.FindTool(name, None) for name in kCookTools}
kMissingCookTools = [name for name, path in kFoundCookTools.items() if path is None]
# CTest reports this exit code as SKIPPED (SKIP_RETURN_CODE).
kCannotRun = 125

# Each shader gives one pass of the cook a module to change.
kBitCountIntoAnAtomic = """#version 450
layout(local_size_x = 64) in;
layout(std430, set = 0, binding = 0) buffer Counts { int total; uint values[]; };
void main() { atomicAdd(total, bitCount(values[gl_GlobalInvocationID.x])); }
"""
kLateSeparateSampler = """#version 450
layout(set = 0, binding = 0) uniform sampler2D combined;
layout(set = 0, binding = 1) uniform texture3D volume;
layout(set = 0, binding = 2) uniform sampler separate;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main() { color = texture(combined, uv) + texture(sampler3D(volume, separate), uv.xyx); }
"""
kLateSeparateArrayImage = """#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(set = 0, binding = 0) uniform sampler2DArray combined;
layout(set = 0, binding = 1) uniform texture2DArray layers;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main() { color = texture(combined, vec3(uv, 0.0)) + texelFetch(layers, ivec3(ivec2(gl_FragCoord.xy), 1), 0).r; }
"""
kCombinedSampler = """#version 450
layout(set = 0, binding = 0) uniform sampler2D combined;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main() { color = texture(combined, uv); }
"""
# GLSL evaluates the sampler argument first, so the loop of the inlined coordinate function comes
# between the sampler's load and the sample.
kSampleAfterALoop = """#version 450
layout(set = 0, binding = 0) uniform sampler2D lut;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
vec2 Halve(vec2 at, int times) {
    for (int i = 0; i < times; ++i)
        at *= 0.5;
    return at;
}
void main() { color = texture(lut, Halve(uv, int(uv.y * 4.0))); }
"""
kWriteOnlyBuffer = """#version 450
layout(local_size_x = 64) in;
layout(std430, set = 0, binding = 0) writeonly buffer Out { uint values[]; };
void main() { values[gl_GlobalInvocationID.x] = gl_GlobalInvocationID.x; }
"""


kRealCountBits = shadercook.CountBitsInTheOperandsType


def LeavesTheBoundUnraised(spv: bytes) -> bytes:
    """The bit count pass with the header's id bound left as it was, so a later pass reuses the new id."""
    patched = kRealCountBits(spv)
    return patched[:kBoundWord * 4] + spv[kBoundWord * 4:(kBoundWord + 1) * 4] + patched[(kBoundWord + 1) * 4:]


def Validate(spv: bytes) -> subprocess.CompletedProcess:
    with tempfile.TemporaryDirectory() as folder:
        module = Path(folder) / "module.spv"
        module.write_bytes(spv)
        return shadercook.Run([kFoundCookTools["spirv-val"], "--target-env", "vulkan1.1", module])


@unittest.skipIf(kMissingCookTools, f"{', '.join(kMissingCookTools)} not found the way the cook finds its tools. "
                 "Fix: put the Vulkan SDK's bin folder on PATH and run toolchain/setup.py for naga")
class TheCookValidatesTheModuleItsPassesWroteTests(unittest.TestCase):
    def Cook(self, glsl: str, stage: str) -> None:
        with tempfile.TemporaryDirectory() as folder:
            scratch = Path(folder)
            source = scratch / ("shader." + {"compute": "comp", "fragment": "frag"}[stage])
            source.write_text(glsl)
            shadercook.CookFile(source, stage, kFoundCookTools["glslc"], kFoundCookTools["naga"], None, False,
                                [], [], scratch / "shader.wgsl", scratch)

    def assertPassWritesAValidModule(self, name: str, glsl: str, stage: str, input_is_valid: bool = True) -> None:
        """Cooks the shader, then checks that the pass changed its module and that the change validates."""
        real = getattr(shadercook, name)
        calls = []

        def Record(spv: bytes):
            result = real(spv)
            calls.append((spv, result[0] if isinstance(result, tuple) else result))
            return result

        with mock.patch.object(shadercook, name, Record):
            self.Cook(glsl, stage)
        (before, after), = calls
        self.assertNotEqual(before, after, f"the shader must give {name} a module to change")
        self.assertEqual(Validate(before).returncode == 0, input_is_valid)
        validated = Validate(after)
        self.assertEqual(validated.returncode, 0, validated.stderr or validated.stdout)

    def test_a_pass_that_leaves_the_id_bound_unraised_fails_the_cook_with_the_validators_message(self):
        with mock.patch.object(shadercook, "CountBitsInTheOperandsType", LeavesTheBoundUnraised):
            with self.assertRaises(shadercook.CookError) as raised:
                self.Cook(kBitCountIntoAnAtomic, "compute")
        self.assertIn("is defined more than once", str(raised.exception))
        self.assertIn("shader.comp", str(raised.exception))
        self.assertIn("Report it with this shader's source and this text", str(raised.exception))

    def test_the_split_checks_the_compilers_module_in_the_environment_of_the_validator(self):
        calls = []
        real = shadercook.Run

        def Record(argv):
            calls.append([str(arg) for arg in argv])
            return real(argv)

        with mock.patch.object(shadercook, "Run", Record):
            self.Cook(kBitCountIntoAnAtomic, "compute")
        split, = [argv for argv in calls if "--split-combined-image-sampler" in argv]
        validation, = [argv for argv in calls if Path(argv[0]).name.startswith("spirv-val")]
        self.assertIn("--target-env=vulkan1.1", split)
        self.assertEqual(validation[validation.index("--target-env") + 1], "vulkan1.1")

    def test_the_same_shader_cooks_with_the_pass_as_it_is(self):
        self.Cook(kBitCountIntoAnAtomic, "compute")

    def test_the_sampler_type_hoist_writes_a_valid_module(self):
        self.assertPassWritesAValidModule("HoistSamplerTypes", kLateSeparateSampler, "fragment", input_is_valid=False)

    def test_the_pointer_hoist_writes_a_valid_module(self):
        self.assertPassWritesAValidModule("HoistForwardReferencedPointers", kLateSeparateArrayImage, "fragment",
                                          input_is_valid=False)

    def test_the_sampler_binding_renumber_writes_a_valid_module(self):
        self.assertPassWritesAValidModule("RenumberSamplerBindings", kCombinedSampler, "fragment")

    def test_the_non_readable_strip_writes_a_valid_module(self):
        self.assertPassWritesAValidModule("StripStorageBufferNonReadable", kWriteOnlyBuffer, "compute")

    def test_the_atomic_operand_copy_writes_a_valid_module(self):
        self.assertPassWritesAValidModule("CopyAtomicOperandsIntoTheirBlock", kBitCountIntoAnAtomic, "compute")

    def test_the_bit_count_pass_writes_a_valid_module(self):
        self.assertPassWritesAValidModule("CountBitsInTheOperandsType", kBitCountIntoAnAtomic, "compute")

    def test_the_sampled_image_pass_makes_a_split_module_valid(self):
        self.assertPassWritesAValidModule("MakeSampledImagesInTheirReadersBlock", kSampleAfterALoop, "fragment",
                                          input_is_valid=False)


if __name__ == "__main__":
    result = unittest.main(exit=False).result
    if not result.wasSuccessful():
        sys.exit(1)
    sys.exit(kCannotRun if result.skipped else 0)
