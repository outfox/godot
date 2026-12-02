# 2dog 4.8 consolidated fix plan

This branch targets `2dog-4.8`. It keeps the incremental fixes and regression tests from the stack through #38, incorporates the follow-up corrections, and takes the applicable implementation and test cases from #34. The numbers below correspond to the original fork audit.

[Individual PR #34](https://github.com/outfox/godot/pull/34) · [Stack tip #38](https://github.com/outfox/godot/pull/38) · [Follow-up #40](https://github.com/outfox/godot/pull/40)

| Item | Implementation or disposition |
| --- | --- |
| 0 | The target already contains upstream `277de86547`. The stack and target share that merge result. |
| 1 | Use upstream inherited-scene resource identity. Tests cover both the cached external resource and the local-to-scene exception. |
| 2 | Validate the original and renamed ZIP path before writing. Reject absolute paths, traversal, backslashes, and empty names. Use the engine’s length-aware filename reader. Reject incomplete entries, CRC failures and write errors. |
| 3 | Negative or non-finite host deltas report an error and leave the instance running. The C host verifies that each invalid call leaves the frame count unchanged and the next valid iteration advances it. |
| 4 | Resolve managed `_framework/` files alongside the executable, including a root URL and nested deployments. |
| 5 | The generated initializer resets the script bridge on restart before looking up scripts. The generator test initializes twice and checks that scripts are registered again. |
| 6–8 | The threaded managed link wraps futex waits. The SDK enables Wasm longjmp and removes the no-op stub. Browser defaults preserve explicit project settings and support paths with spaces. |
| 9–10 | Keep a texture alive through asynchronous delivery. Use block-rounded mip extents, slice offsets and the correct aspect. Reject depth/stencil formats with no complete portable byte representation at both readback entry points. |
| 11–12 | Split Mobile batches when lightmap specular use differs. On macOS, propagate startup failure from embedded and headless import/export. |
| 13 | The dump validator understands current stage names and rejects an unexpected pass. A fresh Forward+ dump exercised Tonemap variants 1 and 3. WebGPU disables FP16, so a separate Vulkan dump supplied both FSR modes. Tint reproduced the expected FP16 failure for variant 0 and converted variant 1. |
| 14–18 | Invalidate bind groups on a subpass change, retain the requested buffer size, check short SPIR-V instructions, stop failed conversion passes, and publish disk-cache entries only after a successful write. |
| 19–22 | Disable unused Web ubershader variants. Allocate three lightmap/shadowmask pairs for the compact Mobile layout so it fits the 16-texture minimum, with stable shader bake constants across adapters. Resolve Forward+ fallback before shadow storage creation and apply the compact storage-buffer requirement only where needed. |
| 23–25 | Validate external handle, format and presentation compatibility and document ownership for shared handles and views. Export the Vulkan FD after view creation. Report the D3D12 adapter LUID and missing limits. |
| 26–30 | Use one format table for WGSL storage declarations, texture creation and reflected bindings. Release consumed readbacks, retain SPIR-V for stages that need specialization fallback, unlink pipeline prewarm work in constant time, and remove invalid verbose JavaScript. |
| 31 | The device smoke queues two distinct texture payloads, frees both RIDs, and checks delivery order and bytes. On Web it also checks empty data on the first buffer request and the payload on a subsequent request. |
| 32–36 | Share desktop libgodot lifecycle and validation, preserve hidden-window behavior on macOS and X11, respect the host’s crash handler, route errors through core on MinGW, and release setup-phase singletons on failure. |
| 37–39 | Resolve the raw project path before simplifying symlinks. Clear iOS callbacks on termination, report failed start, bound argv construction, and process Windows raw input before the unfiltered peek. |
| 40–44 | Clear the ResourceUID scan callback when its owner dies. Restore invalid-method errors, resolve editor gizmo nodes by ID, test host timing and server registration, and document the required initialization callback. |
| 45–48 | Restore the prior XR callback and keep the exit hook across sessions. Route managed and native assets through the preloader, including HTML fallback and already-decoded responses. Resolve side modules by full path, local directory or unambiguous basename. |
| 49–51 | Run export notification before extraction, write relocatable managed linker paths, and restrict host assembly reuse by simple name to Android. |
| 52–53 | CI runs the two header-level WebGPU port regressions from a clean checkout, browser startup and dylink tests. Include the SPIRV-Headers revision in the SPIRV-Tools cache key. |
| 54–56 | The MSAA test records failures and checks the effective sample count returned by RD. Test the local Tint patches and regenerate and compare the checked-in SPIR-V fixtures in CI. |
| 57 | Use the SDK’s DisableRuntimeMarshalling property. Emit one attribute even when general assembly-info generation is disabled, honor explicit opt-outs, and include marshal-ilgen when the SDK cannot guarantee the attribute. The four engine assemblies retain their attributes. |
| 58–60 | Share attachment, view, specialization, visibility, strip and push-constant bind-group code. Reuse the original group entries when adding the ring buffer so binding details survive. Remove the dead SPIR-V pass, fuzz targets, unused MSAA wrappers and unused host/SDK helpers. |
| 61 | Close the hostfxr context on error and inline its error constants. Delete the orphaned props and redundant marshalling source. Retain LibGodotBridge, LibGodotMain and WebTrampolines while the host/source consumers still depend on them. |
| 62–63 | Drop the fork lockfile and translation churn, fix ownership rules and clean up worker listeners, dylink synchronization, table alignment and dependencies. Keep caller device limits, snapshots and depth-copy variants scoped to their users. Closure receives the public helper externs. |
| 64 | The upstream candidate list, including both item 73 fixes, is tracked in [outfox/2dog#113](https://github.com/outfox/2dog/issues/113). |
| 65 | Validate staging copies before modifying the destination. Pipeline disposal runs during RD frame cleanup. The browser prewarm queue unlinks its entries under the mutex before device-thread creation. The two emdawn patches have distinct effects. The threaded port probe passed with Wasm BigInt enabled, including 64-bit size/usage getters, readback on the requesting thread and concurrent bind-group creation. The native rollover probe reads the resulting pixel for both direct and indirect 16-bit strips after 8192 draws. |
| 66 | Rewrite only the WGSL storage format token and share format selection with reflection. The native and browser probes run in different runtimes. Shader-baker mutex contention has no measured regression here. The RD draw graph calls fixed-count indirect draws. Its two count-buffer driver hooks have no caller. Barrier lowering and Tint build definitions remain subject to the existing converter fixtures. |
| 67 | Exercise embedded extension initialization in doctests and the public shared-library ABI in a Linux C host. The fixture checks startup failure recovery, callback order, project overrides, invalid deltas, invalid destruction and two sessions in one process. |
| 68–69 | Use the common host-pack flag and the managed exporter’s project detection, including a project without a solution. Preserve hosted-editor C# pack and patch exports. Ordinary and host-marked Web PCK/ZIP files embed extension libraries and dependencies. Full HTML exports ship both beside the pack. |
| 70–73 | Document the Windows DLL lifetime and Android registration contract. Apply the host extension directory fallback to dependencies. Guard the released Android SDK pipe and keep the Path3D gizmo camera as an ObjectID. |
| 74–77 | Warn when the .NET build defers Emscripten version checks, gate shader baking on RD, cache the converter by its dependency manifest, and share WebGPU frame pacing between the executable template and embedded host. |
| 78 | Threaded or double-precision plain exports carry one device helper before the Wasm factory. Managed packages retain a helper in each independently loadable artifact. Preserve the helper entry points through Closure and use the same device import property as emdawn. |

The original audit parked export UI changes for an editor running inside a host. They remain a separate product decision. The rejected reports in the source audit do not introduce new fork behavior.

## Verification

- Windows Mono editor and managed assemblies built. The Godot doctests, all 50 managed tests and all 75 browser/validator Node tests passed. Twelve SDK build configurations covered .NET 10 and 11 marshalling.
- Native RTX 3080 checks covered lit pixels, binding arrays, readback, both 16-bit strip rollover paths, Mobile MSAA at the 16-texture limit, Forward+ MSAA, mixed-stage specialization and adjacent opaque lightmap batches.
- Chrome ran the production threaded, double-precision, Closure-optimized template with WebGPU. Delaying GPU queue and pipeline completions in separate runs held the engine frame for 14 browser animation ticks. Both runs resumed after release and reached frame 60. The readback probe verified callback order and the one-request buffer lag. A separate pthread test passed with Wasm BigInt enabled.
- All 318 stages from the Forward+ WebGPU dump converted. The converter passed 229 preprocessing checks, 19 regenerated fixtures matched byte for byte, and both Emscripten header-level port tests passed.
- The threaded .NET 11 browser publish link completed using the application's native linker response files. The packaged PNG decoder returned a normal error for a truncated image under Wasm longjmp.
- Linux template and editor shared libraries passed the C host tests in WSL, including raw and simplified project paths and import followed by export in one process. X11 foreground checks passed under Xvfb. The Windows Mono editor passed all five Web GDExtension export cases, rejected a damaged archive, and rejected an ordinary Web pack for a C# project containing only its project file.
- macOS hidden-window and iOS simulator lifecycle tests are wired into CI. Android dependency selection was exercised in a host-side managed test. Local verification did not include Apple or Android devices or D3D12.
