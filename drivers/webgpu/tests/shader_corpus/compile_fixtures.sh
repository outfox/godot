#!/bin/bash
# Compile all GLSL shader fixtures to SPIR-V 1.3 for Vulkan 1.1, the targets Godot uses for WebGPU shaders.
# Requires: glslangValidator (from glslang or Vulkan SDK)
# Usage: ./compile_fixtures.sh          # rewrite the .spv files
#        ./compile_fixtures.sh --check  # compile to a temporary directory and fail if the .spv files differ

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
FIXTURES_DIR="$SCRIPT_DIR/fixtures"
OUT_DIR="$FIXTURES_DIR"
CHECK=false

case "${1:-}" in
    "") ;;
    --check)
        [ "$#" -eq 1 ] || { echo "Usage: $0 [--check]" >&2; exit 2; }
        CHECK=true
        ;;
    *) echo "Usage: $0 [--check]" >&2; exit 2 ;;
esac

if ! command -v glslangValidator &> /dev/null; then
    echo "ERROR: glslangValidator not found."
    echo "Install glslang (brew install glslang / apt install glslang-tools) or Vulkan SDK."
    exit 1
fi

if [ "$CHECK" = true ]; then
    OUT_DIR="$(mktemp -d)"
    trap 'rm -rf "$OUT_DIR"' EXIT
fi

echo "Compiling GLSL shaders to SPIR-V..."
echo ""

count=0
errors=0
stale=0
orphans=0

shopt -s nullglob
for src in "$FIXTURES_DIR"/*.vert "$FIXTURES_DIR"/*.frag "$FIXTURES_DIR"/*.comp; do
    name="$(basename "$src")"
    base="${name%.*}"
    out="$OUT_DIR/${base}.spv"

    printf "  %-35s" "$name"
    if glslangValidator -V --target-env vulkan1.1 "$src" -o "$out" --quiet 2>/dev/null; then
        if [ "$CHECK" = true ] && ! cmp -s "$out" "$FIXTURES_DIR/${base}.spv"; then
            echo "STALE"
            stale=$((stale + 1))
        else
            echo "OK  ($(wc -c < "$out" | tr -d ' ') bytes)"
        fi
        count=$((count + 1))
    else
        echo "FAIL"
        glslangValidator -V --target-env vulkan1.1 "$src" -o "$out" || true
        errors=$((errors + 1))
    fi
done

if [ "$CHECK" = true ]; then
    # A .spv without a source cannot be regenerated, so it can drift unnoticed.
    for spv in "$FIXTURES_DIR"/*.spv; do
        stem="${spv%.spv}"
        if [ ! -e "$stem.vert" ] && [ ! -e "$stem.frag" ] && [ ! -e "$stem.comp" ]; then
            echo "  $(basename "$spv")  ORPHAN (no GLSL source)"
            orphans=$((orphans + 1))
        fi
    done
fi

echo ""
echo "Compiled $count shaders, $errors errors."

failed=0
if [ $errors -gt 0 ]; then
    echo "$errors GLSL shader(s) failed to compile; fix the shader source(s) above." >&2
    failed=1
fi
if [ $stale -gt 0 ]; then
    echo "$stale fixture(s) differ from the GLSL sources; run compile_fixtures.sh and commit the result." >&2
    failed=1
fi
if [ $orphans -gt 0 ]; then
    echo "$orphans orphan .spv fixture(s) have no matching GLSL source; remove them or add their source." >&2
    failed=1
fi
exit $failed
