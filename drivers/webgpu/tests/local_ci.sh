#!/usr/bin/env bash
# Focused port checks; the compiler suite requires bin/tint_convert_cli (drivers/webgpu/tint_cli/build.sh).
set -euo pipefail
cd "$(dirname "$0")/../../.."

CXX="${CXX:-c++}"
for tool in uv node "$CXX"; do
    command -v "$tool" >/dev/null || { echo "Missing required tool: $tool" >&2; exit 1; }
done

uv run --no-project python -m unittest discover -s drivers/webgpu/tests -p 'test_*.py' -v
node --test drivers/webgpu/tests/engine_boot.test.mjs
node --test drivers/webgpu/tests/validate_spirv_dump.test.mjs
node drivers/webgpu/tests/preprocessing_tests/run_tests.mjs

tmp_dir="$(mktemp -d)"
trap 'rm -rf "$tmp_dir"' EXIT
if command -v cygpath >/dev/null 2>&1; then
    tmp_dir="$(cygpath -m "$tmp_dir")"
fi

"$CXX" -std=c++17 -I. drivers/webgpu/tests/shader_portability_test.cpp -o "$tmp_dir/shader_portability_test"
"$tmp_dir/shader_portability_test"

webgpu_include="thirdparty/emdawnwebgpu/webgpu/include"
if [[ ! -f "$webgpu_include/webgpu/webgpu.h" ]]; then
    echo "Missing WebGPU header: $webgpu_include/webgpu/webgpu.h (run drivers/webgpu/dependencies.py)" >&2
    exit 1
fi
case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*) platform_include="platform/windows" ;;
    *) platform_include="platform/linuxbsd" ;;
esac
mkdir -p "$tmp_dir/gen/core/extension"
if [[ ! -f core/extension/gdextension_interface.gen.h ]]; then
    uv run --no-project python -c 'import sys; sys.path[:0] = [".", "core/extension"]; import make_interface_header; make_interface_header.run([sys.argv[1]], ["core/extension/gdextension_interface.json"], None)' \
        "$tmp_dir/gen/core/extension/gdextension_interface.gen.h"
fi
"$CXX" -std=c++17 -DWEBGPU_ENABLED -I"$tmp_dir/gen" -I. -I"$platform_include" -Idrivers/webgpu -I"$webgpu_include" \
    drivers/webgpu/tests/texel_convert_test.cpp -o "$tmp_dir/texel_convert_test"
"$tmp_dir/texel_convert_test"
