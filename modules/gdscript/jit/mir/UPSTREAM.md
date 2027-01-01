# Vendored MIR library

- Upstream: https://github.com/vnmakarov/mir
- Pinned commit: b1360f38e4e041b3f79a34e4ddee965214b5eace
- License: MIT (see `LICENSE` in this directory, copied verbatim from upstream)
- Files: `mir.c`, `mir-gen.c` (compiled, see `modules/gdscript/SCsub` thirdparty clone,
  warnings disabled, `MIR_NO_IO`/`MIR_NO_SCAN` defined) plus every header/source those
  two files `#include`: `mir-{x86_64,aarch64}.{c,h}`, `mir-gen-{x86_64,aarch64}.c`,
  `mir-interp.c`, `mir-alloc-default.c`, `mir-code-alloc-default.c`, `real-time.h`,
  `mir.h`, `mir-gen.h`, `mir-dlist.h`, `mir-varr.h`, `mir-htab.h`, `mir-hash.h`,
  `mir-bitmap.h`, `mir-reduce.h`, `mir-alloc.h`, `mir-code-alloc.h`.
- Do not patch vendored files; to update, re-copy from a new upstream commit and
  update the hash above. Excluded: c2mir, llvm2mir, drivers, tests, benchmarks.
