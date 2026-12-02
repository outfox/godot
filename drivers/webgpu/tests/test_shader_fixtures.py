import os
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

FIXTURES_DIR = Path(__file__).resolve().parent / "shader_corpus/fixtures"
SPIRV_MAGIC = 0x07230203
SPIRV_1_3 = 0x00010300
STAGE_MODEL = {".vert": 0, ".frag": 4, ".comp": 5}
OP_ENTRY_POINT = 15
OP_TYPE_IMAGE = 25
OP_TYPE_SAMPLER = 26
OP_TYPE_SAMPLED_IMAGE = 27
OP_CONSTANT_TRUE = 41
OP_CONSTANT_FALSE = 42
OP_CONSTANT = 43
OP_SPEC_CONSTANT_TRUE = 48
OP_SPEC_CONSTANT_FALSE = 49
OP_SPEC_CONSTANT = 50
OP_SPEC_CONSTANT_OP = 52
OP_DECORATE = 71
OP_MEMBER_DECORATE = 72
DECO_SPEC_ID = 1
DECO_BINDING = 33
DECO_DESCRIPTOR_SET = 34
# Non-semantic debug/source opcodes excluded from the normalized opcode stream.
DEBUG_OPCODES = frozenset({0, 2, 3, 4, 5, 6, 7, 8, 317, 330})


def _decode_spirv_string(words, start, end):
    raw = struct.pack(f"<{end - start}I", *words[start:end])
    nul = raw.find(b"\x00")
    if nul != -1:
        raw = raw[:nul]
    return raw.decode("utf-8", errors="replace")


def parse_spirv_summary(data):
    if len(data) < 20 or len(data) % 4 != 0:
        raise AssertionError(f"Invalid SPIR-V byte length: {len(data)}")
    words = struct.unpack(f"<{len(data) // 4}I", data)
    if words[0] != SPIRV_MAGIC:
        raise AssertionError(f"Invalid SPIR-V magic: 0x{words[0]:08x}")
    if words[1] != SPIRV_1_3:
        raise AssertionError(f"Expected SPIR-V 1.3 (0x10300), got 0x{words[1]:08x}")
    pos = 5
    models = []
    entry_points = []
    sets = {}
    bindings = {}
    spec_ids_by_target = {}
    decorations = []
    member_decorations = []
    constants = []
    raw_spec_constants = []
    opcodes = []
    handle_types = 0
    while pos < len(words):
        wc = words[pos] >> 16
        op = words[pos] & 0xFFFF
        if wc == 0 or pos + wc > len(words):
            raise AssertionError(f"Truncated SPIR-V instruction at word {pos}")
        if op not in DEBUG_OPCODES:
            opcodes.append(op)
        if op == OP_ENTRY_POINT and wc >= 4:
            model = words[pos + 1]
            models.append(model)
            entry_points.append([model, _decode_spirv_string(words, pos + 3, pos + wc)])
        elif op in (OP_TYPE_IMAGE, OP_TYPE_SAMPLER, OP_TYPE_SAMPLED_IMAGE):
            handle_types += 1
        elif op == OP_DECORATE and wc >= 3:
            target, deco = words[pos + 1], words[pos + 2]
            decorations.append(list(words[pos + 2 : pos + wc]))
            if wc >= 4:
                val = words[pos + 3]
                if deco == DECO_DESCRIPTOR_SET:
                    sets[target] = val
                elif deco == DECO_BINDING:
                    bindings[target] = val
                elif deco == DECO_SPEC_ID:
                    spec_ids_by_target[target] = val
        elif op == OP_MEMBER_DECORATE and wc >= 4:
            member_decorations.append(list(words[pos + 2 : pos + wc]))
        elif op in (OP_CONSTANT_TRUE, OP_CONSTANT_FALSE) and wc >= 3:
            constants.append([op])
        elif op == OP_CONSTANT and wc >= 4:
            constants.append([op, *words[pos + 3 : pos + wc]])
        elif op in (OP_SPEC_CONSTANT_TRUE, OP_SPEC_CONSTANT_FALSE) and wc >= 3:
            raw_spec_constants.append((words[pos + 2], op, []))
        elif op == OP_SPEC_CONSTANT and wc >= 4:
            raw_spec_constants.append((words[pos + 2], op, list(words[pos + 3 : pos + wc])))
        elif op == OP_SPEC_CONSTANT_OP and wc >= 4:
            raw_spec_constants.append((words[pos + 2], op, [words[pos + 3]]))
        pos += wc
    binding_pairs = sorted([sets[k], bindings[k]] for k in bindings if k in sets)
    spec_constants = sorted(
        [spec_ids_by_target.get(target, -1), op, *lits] for target, op, lits in raw_spec_constants
    )
    return {
        "version": words[1],
        "models": sorted(models),
        "entry_points": sorted(entry_points),
        "bindings": binding_pairs,
        "spec_ids": sorted(set(spec_ids_by_target.values())),
        "handle_types": handle_types,
        "decorations": sorted(decorations),
        "member_decorations": sorted(member_decorations),
        "constants": sorted(constants),
        "spec_constants": spec_constants,
        "opcodes": opcodes,
    }


class ShaderFixtureTests(unittest.TestCase):
    def _collect_fixtures(self):
        sources = {}
        spvs = set()
        for entry in sorted(FIXTURES_DIR.iterdir()):
            if entry.suffix in STAGE_MODEL:
                self.assertNotIn(entry.stem, sources, f"Duplicate GLSL stem: {entry.stem}")
                sources[entry.stem] = entry
            elif entry.suffix == ".spv":
                spvs.add(entry.stem)
        return sources, spvs

    def test_glsl_and_spv_fixtures_match_one_to_one(self):
        sources, spvs = self._collect_fixtures()
        self.assertGreater(len(sources), 0)
        self.assertEqual(set(sources.keys()), spvs)

    def test_spv_fixtures_are_well_formed_spirv_1_3(self):
        sources, _ = self._collect_fixtures()
        for stem, src in sources.items():
            summary = parse_spirv_summary((FIXTURES_DIR / f"{stem}.spv").read_bytes())
            self.assertIn(STAGE_MODEL[src.suffix], summary["models"], f"{stem}.spv stage mismatch for {src.name}")
            self.assertTrue(summary["entry_points"], f"{stem}.spv missing entry point")
            self.assertTrue(summary["opcodes"], f"{stem}.spv missing opcode stream")

    def test_summary_tracks_opcodes_and_constants_while_ignoring_debug_metadata(self):
        def inst(op, *operands):
            return [((1 + len(operands)) << 16) | op, *operands]

        def build(generator=1, extra_debug=(), const_val=7, spec_val=42, body_op=128):
            words = [
                SPIRV_MAGIC,
                SPIRV_1_3,
                generator,
                16,
                0,
                *inst(15, 5, 1, 0x6E69616D, 0),  # OpEntryPoint GLCompute %1 "main"
                *extra_debug,
                *inst(OP_DECORATE, 3, DECO_SPEC_ID, 0),
                *inst(OP_CONSTANT, 2, 4, const_val),
                *inst(OP_SPEC_CONSTANT, 2, 3, spec_val),
                *inst(body_op, 2, 5, 4, 3),
            ]
            return struct.pack(f"<{len(words)}I", *words)

        base = parse_spirv_summary(build())
        self.assertEqual(base["entry_points"], [[5, "main"]])
        self.assertEqual(base["constants"], [[OP_CONSTANT, 7]])
        self.assertEqual(base["spec_constants"], [[0, OP_SPEC_CONSTANT, 42]])
        # Different generator ID and extra OpName debug metadata keep the summary identical.
        self.assertEqual(base, parse_spirv_summary(build(generator=99, extra_debug=inst(5, 1, 0x00666F6F))))
        # Changing constant literal, spec default, or body opcode alters the summary.
        self.assertNotEqual(base, parse_spirv_summary(build(const_val=8)))
        self.assertNotEqual(base, parse_spirv_summary(build(spec_val=43)))
        self.assertNotEqual(base, parse_spirv_summary(build(body_op=130)))

    def test_glsl_sources_match_committed_spv_when_glslang_available(self):
        glslang = shutil.which("glslangValidator")
        require_glslang = os.environ.get("WEBGPU_REQUIRE_GLSLANG", "") not in ("", "0") or os.environ.get("CI", "") not in ("", "0")
        if not glslang:
            if require_glslang:
                self.fail("glslangValidator is required in CI (set WEBGPU_REQUIRE_GLSLANG=0 locally to skip)")
            self.skipTest("glslangValidator not found on PATH")
        strict = os.environ.get("WEBGPU_STRICT_SPV_DIFF", "") not in ("", "0")
        sources, _ = self._collect_fixtures()
        with tempfile.TemporaryDirectory() as tmp:
            for stem, src in sources.items():
                out = Path(tmp) / f"{stem}.spv"
                result = subprocess.run(
                    [glslang, "-V", "--target-env", "vulkan1.1", str(src), "-o", str(out)],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(result.returncode, 0, f"{src.name} failed to compile:\n{result.stdout}{result.stderr}")
                fresh = out.read_bytes()
                committed = (FIXTURES_DIR / f"{stem}.spv").read_bytes()
                self.assertEqual(
                    parse_spirv_summary(committed),
                    parse_spirv_summary(fresh),
                    f"{stem}.spv drifted from {src.name}; run compile_fixtures.sh",
                )
                if strict:
                    self.assertEqual(committed, fresh, f"{stem}.spv byte drift from {src.name}")


if __name__ == "__main__":
    unittest.main()
