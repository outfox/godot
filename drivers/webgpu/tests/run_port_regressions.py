"""Build and run the 2dog port regressions; without --archive only the header-only checks run.

Works on a clean checkout: generated engine headers are written into the output directory."""

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import os
import subprocess
import sys
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--emscripten", type=Path, required=True)
parser.add_argument("--archive", type=Path)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
root = Path(__file__).resolve().parents[3]
subprocess.run([sys.executable, str(root / "drivers/webgpu/dependencies.py")], check=True)
output = args.output.resolve()
output.mkdir(parents=True, exist_ok=True)
compiler = args.emscripten.resolve() / "em++.py"
driver = root / "drivers/webgpu"
env = os.environ.copy()
common = [
    f"-I{driver / 'tint_cli'}",
    f"-I{driver}",
    f"-I{root}",
    f"-I{root / 'thirdparty/tint'}",
    f"-I{root / 'thirdparty/spirv-tools/include'}",
    f"-I{root / 'thirdparty/spirv-headers-webgpu/include'}",
    "-std=c++20",
    "-fwasm-exceptions",
    "-sSTACK_SIZE=5242880",
    "-sALLOW_MEMORY_GROWTH=1",
    "-sENVIRONMENT=node",
    "-sASSERTIONS=1",
]
archive_tests = (
    "storage_access",
    "binding_array_literals",
    "tint_resource_usage",
    "tint_legacy_parse",
    "shader_edge_cases",
)


def run_checked(cmd):
    subprocess.run(cmd, check=True, env=env)


def build_shared_objects():
    """Compile the 3 C++ units shared by archive tests once instead of once per test binary."""
    obj_dir = output / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    units = [
        (driver / "spirv_preprocess.cpp", obj_dir / "spirv_preprocess.o"),
        (driver / "tint_wrapper.cpp", obj_dir / "tint_wrapper.o"),
        (root / "thirdparty/tint/src/tint/lang/wgsl/inspector/inspector.cc", obj_dir / "inspector.o"),
    ]
    # Keep -std=... and compiler flags; strip only Emscripten -s<SETTING> linker flags.
    compile_flags = [f for f in common if not (f.startswith("-s") and not f.startswith("-std="))]

    def compile_one(src, obj):
        # Always compile fresh once per run so header, flag, or toolchain edits never link stale objects.
        run_checked([sys.executable, str(compiler), "-c", str(src), *compile_flags, "-o", str(obj)])
        return str(obj)

    with ThreadPoolExecutor(max_workers=len(units)) as pool:
        return list(pool.map(lambda pair: compile_one(*pair), units))


# Header-only driver helpers build against the real engine headers instead of the converter shims. The engine
# headers include gdextension_interface.gen.h, which only an engine build generates. Regenerate it on every run, so a
# reused output directory never shadows the current interface.
generated = output / "gen"
sys.path[:0] = [str(root), str(root / "core/extension")]
import make_interface_header  # noqa: E402 (needs the sys.path entries above)

(generated / "core/extension").mkdir(parents=True, exist_ok=True)
make_interface_header.run(
    [str(generated / "core/extension/gdextension_interface.gen.h")],
    [str(root / "core/extension/gdextension_interface.json")],
    None,
)

shared_objs = []
if not args.archive:
    print(f"Skipping the archive regressions without --archive: {', '.join(archive_tests)}")
else:
    shared_objs = build_shared_objects()

archive_path = str(args.archive.resolve()) if args.archive else ""
port = root / "thirdparty/emdawnwebgpu/emdawnwebgpu.port.py"

jobs = []
for name in archive_tests if args.archive else ():
    sources = [str(root / f"drivers/webgpu/tests/{name}_test.cpp")]
    if name != "tint_legacy_parse":
        sources.extend(shared_objs)
    target = output / f"{name}.js"
    jobs.append((
        name,
        [sys.executable, str(compiler), *sources, archive_path, *common, "-o", str(target)],
        target,
    ))

jobs.append((
    "shader_portability",
    [
        sys.executable,
        str(compiler),
        str(root / "drivers/webgpu/tests/shader_portability_test.cpp"),
        f"-I{root}",
        "-std=c++17",
        "-sENVIRONMENT=node",
        "-sASSERTIONS=1",
        "-o",
        str(output / "shader_portability.js"),
    ],
    output / "shader_portability.js",
))

jobs.append((
    "texel_convert",
    [
        sys.executable,
        str(compiler),
        str(root / "drivers/webgpu/tests/texel_convert_test.cpp"),
        f"-I{generated}",
        f"-I{root}",
        f"-I{root / 'platform/web'}",
        f"-I{driver}",
        f"--use-port={port}",
        "-std=c++17",
        "-DWEBGPU_ENABLED",
        "-sENVIRONMENT=node",
        "-sASSERTIONS=1",
        "-o",
        str(output / "texel_convert.js"),
    ],
    output / "texel_convert.js",
))


def build_and_run(name, cmd, target):
    run_checked(cmd)
    run_checked(["node", str(target)])
    return name


workers = min(len(jobs), os.cpu_count() or 4)
with ThreadPoolExecutor(max_workers=workers) as pool:
    futures = {pool.submit(build_and_run, name, cmd, target): name for name, cmd, target in jobs}
    for future in as_completed(futures):
        future.result()
