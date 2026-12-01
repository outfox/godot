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
OP_NAME = 5
OP_ENTRY_POINT = 15
OP_TYPE_IMAGE = 25
OP_TYPE_SAMPLER = 26
OP_TYPE_SAMPLED_IMAGE = 27
OP_DECORATE = 71
DECO_SPEC_ID = 1
DECO_BINDING = 33
DECO_DESCRIPTOR_SET = 34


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
    sets = {}
    bindings = {}
    spec_ids = set()
    handle_types = 0
    while pos < len(words):
        wc = words[pos] >> 16
        op = words[pos] & 0xFFFF
        if wc == 0 or pos + wc > len(words):
            raise AssertionError(f"Truncated SPIR-V instruction at word {pos}")
        if op == OP_ENTRY_POINT and wc >= 4:
            models.append(words[pos + 1])
        elif op in (OP_TYPE_IMAGE, OP_TYPE_SAMPLER, OP_TYPE_SAMPLED_IMAGE):
            handle_types += 1
        elif op == OP_DECORATE and wc >= 4:
            target, deco, val = words[pos + 1], words[pos + 2], words[pos + 3]
            if deco == DECO_DESCRIPTOR_SET:
                sets[target] = val
            elif deco == DECO_BINDING:
                bindings[target] = val
            elif deco == DECO_SPEC_ID:
                spec_ids.add(val)
        pos += wc
    binding_pairs = sorted((sets[k], bindings[k]) for k in bindings if k in sets)
    return {
        "models": sorted(models),
        "bindings": binding_pairs,
        "spec_ids": sorted(spec_ids),
        "handle_types": handle_types,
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

    def test_glsl_sources_match_committed_spv_when_glslang_available(self):
        glslang = shutil.which("glslangValidator")
        if not glslang:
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
