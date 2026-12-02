// 2dog: the .NET 10 toolchain's clang emits Wasm SjLj calls that its compiler-rt (emscripten 3.1.56) lacks.
// Same logic as later compiler-rt: setjmp records its label and frame; only that frame's catch takes the longjmp.
const WasmSetJmp = {
	__wasm_setjmp_sig: 'vpip',
	__wasm_setjmp: function (env, label, func_invocation_id) {
		HEAPU32[env >> 2] = func_invocation_id;
		HEAPU32[(env >> 2) + 1] = label;
	},

	__wasm_setjmp_test_sig: 'ipp',
	__wasm_setjmp_test: function (env, func_invocation_id) {
		return HEAPU32[env >> 2] === func_invocation_id ? HEAPU32[(env >> 2) + 1] : 0;
	},
};

addToLibrary(WasmSetJmp);
