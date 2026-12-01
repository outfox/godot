#!/usr/bin/env node
// Check (and optionally regenerate) shader_corpus .spv fixtures against their GLSL sources.
//
// Usage:
//   node check_fixtures.mjs                    # Structural check + semantic compile-and-diff if glslangValidator is on PATH
//   node check_fixtures.mjs --require-glslang  # Fail if glslangValidator is missing
//   node check_fixtures.mjs --strict           # Also require exact byte-for-byte .spv equality
//   node check_fixtures.mjs --update           # Recompile all GLSL fixtures to .spv

import { spawnSync } from "child_process";
import { mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync } from "fs";
import { tmpdir } from "os";
import { basename, extname, join, resolve } from "path";
import { fileURLToPath } from "url";
import { REPO_ROOT } from "../tint_cli.mjs";

const FIXTURES_DIR = join(REPO_ROOT, "drivers", "webgpu", "tests", "shader_corpus", "fixtures");
const SPIRV_MAGIC = 0x07230203;
const SPIRV_1_3 = 0x00010300;
const OP_ENTRY_POINT = 15;
const OP_TYPE_IMAGE = 25;
const OP_TYPE_SAMPLER = 26;
const OP_TYPE_SAMPLED_IMAGE = 27;
const OP_CONSTANT_TRUE = 41;
const OP_CONSTANT_FALSE = 42;
const OP_CONSTANT = 43;
const OP_SPEC_CONSTANT_TRUE = 48;
const OP_SPEC_CONSTANT_FALSE = 49;
const OP_SPEC_CONSTANT = 50;
const OP_SPEC_CONSTANT_OP = 52;
const OP_DECORATE = 71;
const OP_MEMBER_DECORATE = 72;
const DECO_SPEC_ID = 1;
const DECO_BINDING = 33;
const DECO_DESCRIPTOR_SET = 34;
// Non-semantic debug/source opcodes excluded from the normalized opcode stream.
const DEBUG_OPCODES = new Set([0, 2, 3, 4, 5, 6, 7, 8, 317, 330]);
const STAGE_MODEL = { ".vert": 0, ".frag": 4, ".comp": 5 };

const args = new Set(process.argv.slice(2));
const update = args.has("--update");
const strict = args.has("--strict");
const requireGlslang = args.has("--require-glslang") || update;

function compareTuples(a, b) {
  const len = Math.min(a.length, b.length);
  for (let i = 0; i < len; i++) {
    if (a[i] !== b[i]) {
      return a[i] < b[i] ? -1 : 1;
    }
  }
  return a.length - b.length;
}

function decodeSpirvString(buf, startWord, endWord) {
  const slice = buf.subarray(startWord * 4, endWord * 4);
  const nul = slice.indexOf(0);
  return (nul === -1 ? slice : slice.subarray(0, nul)).toString("utf-8");
}

function readWords(buf, startWord, endWord) {
  const out = [];
  for (let i = startWord; i < endWord; i++) {
    out.push(buf.readUInt32LE(i * 4));
  }
  return out;
}

export function parseSpirvSummary(buf) {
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
  const entryPoints = [];
  const sets = new Map();
  const bindings = new Map();
  const specIdsByTarget = new Map();
  const decorations = [];
  const memberDecorations = [];
  const constants = [];
  const rawSpecConstants = [];
  const opcodes = [];
  let handleTypes = 0;

  for (let pos = 5; pos < words;) {
    const header = buf.readUInt32LE(pos * 4);
    const wc = header >>> 16;
    const op = header & 0xffff;
    if (wc === 0 || pos + wc > words) {
      return { ok: false, reason: `truncated instruction at word ${pos}` };
    }
    if (!DEBUG_OPCODES.has(op)) {
      opcodes.push(op);
    }
    if (op === OP_ENTRY_POINT && wc >= 4) {
      const model = buf.readUInt32LE((pos + 1) * 4);
      models.push(model);
      entryPoints.push([model, decodeSpirvString(buf, pos + 3, pos + wc)]);
    } else if (op === OP_TYPE_IMAGE || op === OP_TYPE_SAMPLER || op === OP_TYPE_SAMPLED_IMAGE) {
      handleTypes++;
    } else if (op === OP_DECORATE && wc >= 3) {
      const target = buf.readUInt32LE((pos + 1) * 4);
      const deco = buf.readUInt32LE((pos + 2) * 4);
      decorations.push(readWords(buf, pos + 2, pos + wc));
      if (wc >= 4) {
        const val = buf.readUInt32LE((pos + 3) * 4);
        if (deco === DECO_DESCRIPTOR_SET) {
          sets.set(target, val);
        } else if (deco === DECO_BINDING) {
          bindings.set(target, val);
        } else if (deco === DECO_SPEC_ID) {
          specIdsByTarget.set(target, val);
        }
      }
    } else if (op === OP_MEMBER_DECORATE && wc >= 4) {
      memberDecorations.push(readWords(buf, pos + 2, pos + wc));
    } else if ((op === OP_CONSTANT_TRUE || op === OP_CONSTANT_FALSE) && wc >= 3) {
      constants.push([op]);
    } else if (op === OP_CONSTANT && wc >= 4) {
      constants.push([op, ...readWords(buf, pos + 3, pos + wc)]);
    } else if ((op === OP_SPEC_CONSTANT_TRUE || op === OP_SPEC_CONSTANT_FALSE) && wc >= 3) {
      rawSpecConstants.push([buf.readUInt32LE((pos + 2) * 4), op, []]);
    } else if (op === OP_SPEC_CONSTANT && wc >= 4) {
      rawSpecConstants.push([buf.readUInt32LE((pos + 2) * 4), op, readWords(buf, pos + 3, pos + wc)]);
    } else if (op === OP_SPEC_CONSTANT_OP && wc >= 4) {
      rawSpecConstants.push([buf.readUInt32LE((pos + 2) * 4), op, [buf.readUInt32LE((pos + 3) * 4)]]);
    }
    pos += wc;
  }

  const bindingPairs = [];
  for (const [target, binding] of bindings) {
    if (sets.has(target)) {
      bindingPairs.push([sets.get(target), binding]);
    }
  }
  const specConstants = rawSpecConstants.map(([target, op, lits]) => [
    specIdsByTarget.has(target) ? specIdsByTarget.get(target) : -1,
    op,
    ...lits,
  ]);
  const specIds = [...new Set(specIdsByTarget.values())].sort((a, b) => a - b);

  return {
    ok: true,
    summary: {
      version,
      models: models.sort((a, b) => a - b),
      entry_points: entryPoints.sort(compareTuples),
      bindings: bindingPairs.sort(compareTuples),
      spec_ids: specIds,
      handle_types: handleTypes,
      decorations: decorations.sort(compareTuples),
      member_decorations: memberDecorations.sort(compareTuples),
      constants: constants.sort(compareTuples),
      spec_constants: specConstants.sort(compareTuples),
      opcodes,
    },
  };
}

function hasGlslang() {
  const probe = spawnSync("glslangValidator", ["--version"], { encoding: "utf-8" });
  return !probe.error && probe.status === 0;
}

function runCli() {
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
    const info = parseSpirvSummary(readFileSync(spvPath));
    if (!info.ok) {
      console.error(`FAIL: ${stem}.spv is malformed (${info.reason})`);
      errors++;
      continue;
    }
    const expectedModel = STAGE_MODEL[extname(src)];
    if (!info.summary.models.includes(expectedModel)) {
      console.error(`FAIL: ${stem}.spv entry point model [${info.summary.models}] does not match ${src} (${expectedModel})`);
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
        const committedInfo = parseSpirvSummary(committed);
        const freshInfo = parseSpirvSummary(fresh);
        if (!committedInfo.ok || !freshInfo.ok) {
          console.error(
            `FAIL: ${stem}.spv summary error (committed=${committedInfo.ok ? "ok" : committedInfo.reason}, fresh=${freshInfo.ok ? "ok" : freshInfo.reason})`,
          );
          drifted++;
          errors++;
        } else if (JSON.stringify(committedInfo.summary) !== JSON.stringify(freshInfo.summary)) {
          const diffFields = Object.keys(freshInfo.summary).filter(
            (k) => JSON.stringify(committedInfo.summary[k]) !== JSON.stringify(freshInfo.summary[k]),
          );
          console.error(`DRIFT: ${stem}.spv semantic summary differs from freshly compiled ${src} (fields: ${diffFields.join(", ")})`);
          drifted++;
          errors++;
        } else if (strict && !fresh.equals(committed)) {
          console.error(`DRIFT: ${stem}.spv byte drift from freshly compiled ${src} (${committed.length} vs ${fresh.length} bytes)`);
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
}

const isMain = process.argv[1] && (
  process.platform === "win32"
    ? resolve(process.argv[1]).toLowerCase() === fileURLToPath(import.meta.url).toLowerCase()
    : resolve(process.argv[1]) === fileURLToPath(import.meta.url)
);
if (isMain) {
  runCli();
}
