#!/usr/bin/env node
// Check (and optionally regenerate) shader_corpus .spv fixtures against their GLSL sources.
//
// Usage:
//   node check_fixtures.mjs                    # Structural check + compile-and-diff if glslangValidator is on PATH
//   node check_fixtures.mjs --require-glslang  # Fail if glslangValidator is missing
//   node check_fixtures.mjs --update           # Recompile all GLSL fixtures to .spv

import { spawnSync } from "child_process";
import { mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync } from "fs";
import { tmpdir } from "os";
import { basename, extname, join } from "path";
import { REPO_ROOT } from "../tint_cli.mjs";

const FIXTURES_DIR = join(REPO_ROOT, "drivers", "webgpu", "tests", "shader_corpus", "fixtures");
const SPIRV_MAGIC = 0x07230203;
const SPIRV_1_3 = 0x00010300;
const OP_ENTRY_POINT = 15;
const STAGE_MODEL = { ".vert": 0, ".frag": 4, ".comp": 5 };

const args = new Set(process.argv.slice(2));
const update = args.has("--update");
const requireGlslang = args.has("--require-glslang") || update;

function inspectSpirv(buf) {
  if (buf.length < 20 || buf.length % 4 !== 0) {
    return { ok: false, reason: `invalid length ${buf.length}` };
  }
  const magic = buf.readUInt32LE(0);
  const version = buf.readUInt32LE(4);
  if (magic !== SPIRV_MAGIC) {
    return { ok: false, reason: `bad magic 0x${magic.toString(16)}` };
  }
  if (version !== SPIRV_1_3) {
    return { ok: false, reason: `expected SPIR-V 1.3 (0x10300), got 0x${version.toString(16)}` };
  }
  const words = buf.length / 4;
  const models = [];
  for (let pos = 5; pos < words;) {
    const header = buf.readUInt32LE(pos * 4);
    const wc = header >>> 16;
    const op = header & 0xffff;
    if (wc === 0 || pos + wc > words) {
      return { ok: false, reason: `truncated instruction at word ${pos}` };
    }
    if (op === OP_ENTRY_POINT && wc >= 4) {
      models.push(buf.readUInt32LE((pos + 1) * 4));
    }
    pos += wc;
  }
  return { ok: true, models };
}

function hasGlslang() {
  const probe = spawnSync("glslangValidator", ["--version"], { encoding: "utf-8" });
  return !probe.error && probe.status === 0;
}

const entries = readdirSync(FIXTURES_DIR).sort();
const sources = new Map();
const spvs = new Set();
let errors = 0;

for (const name of entries) {
  const ext = extname(name);
  const stem = basename(name, ext);
  if (ext in STAGE_MODEL) {
    if (sources.has(stem)) {
      console.error(`FAIL: duplicate GLSL fixture stem '${stem}'`);
      errors++;
    }
    sources.set(stem, name);
  } else if (ext === ".spv") {
    spvs.add(stem);
  }
}

for (const [stem, src] of sources) {
  if (!spvs.has(stem)) {
    console.error(`FAIL: missing compiled fixture ${stem}.spv for ${src}`);
    errors++;
  }
}
for (const stem of spvs) {
  if (!sources.has(stem)) {
    console.error(`FAIL: orphan compiled fixture ${stem}.spv has no GLSL source`);
    errors++;
  }
}

for (const [stem, src] of sources) {
  if (!spvs.has(stem)) {
    continue;
  }
  const spvPath = join(FIXTURES_DIR, `${stem}.spv`);
  const info = inspectSpirv(readFileSync(spvPath));
  if (!info.ok) {
    console.error(`FAIL: ${stem}.spv is malformed (${info.reason})`);
    errors++;
    continue;
  }
  const expectedModel = STAGE_MODEL[extname(src)];
  if (!info.models.includes(expectedModel)) {
    console.error(`FAIL: ${stem}.spv entry point model [${info.models}] does not match ${src} (${expectedModel})`);
    errors++;
  }
}

const glslangAvailable = hasGlslang();
if (!glslangAvailable) {
  if (requireGlslang) {
    console.error("FAIL: glslangValidator not found on PATH");
    process.exit(1);
  }
  console.log(`Structural check passed for ${sources.size} fixtures (glslangValidator not on PATH; compile-and-diff skipped).`);
} else {
  const scratch = mkdtempSync(join(tmpdir(), "webgpu_spv_check_"));
  try {
    let drifted = 0;
    for (const [stem, src] of sources) {
      const srcPath = join(FIXTURES_DIR, src);
      const spvPath = join(FIXTURES_DIR, `${stem}.spv`);
      const outPath = join(scratch, `${stem}.spv`);
      const res = spawnSync("glslangValidator", ["-V", "--target-env", "vulkan1.1", srcPath, "-o", outPath], {
        encoding: "utf-8",
      });
      if (res.status !== 0) {
        console.error(`FAIL: glslangValidator failed on ${src}:\n${res.stdout}${res.stderr}`);
        errors++;
        continue;
      }
      const fresh = readFileSync(outPath);
      if (update) {
        writeFileSync(spvPath, fresh);
        continue;
      }
      const committed = spvs.has(stem) ? readFileSync(spvPath) : Buffer.alloc(0);
      if (!fresh.equals(committed)) {
        console.error(`DRIFT: ${stem}.spv differs from freshly compiled ${src} (${committed.length} vs ${fresh.length} bytes)`);
        drifted++;
        errors++;
      }
    }
    if (update) {
      console.log(`Updated ${sources.size} .spv fixtures.`);
    } else if (drifted === 0 && errors === 0) {
      console.log(`All ${sources.size} .spv fixtures match freshly compiled GLSL.`);
    } else if (drifted > 0) {
      console.error("Run `node drivers/webgpu/tests/preprocessing_tests/check_fixtures.mjs --update` or compile_fixtures.sh to refresh.");
    }
  } finally {
    rmSync(scratch, { recursive: true, force: true });
  }
}

if (errors > 0) {
  process.exit(1);
}
