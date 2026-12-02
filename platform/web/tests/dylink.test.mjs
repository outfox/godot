import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../js/libs/library_godot_dylink.js', import.meta.url), 'utf8');

const I32 = 0x7f;

function uleb(value) {
	const out = [];
	let v = value >>> 0;
	do {
		let byte = v & 0x7f;
		v >>>= 7;
		if (v) {
			byte |= 0x80;
		}
		out.push(byte);
	} while (v);
	return out;
}

function sleb(value) {
	const out = [];
	let v = value | 0;
	for (;;) {
		const byte = v & 0x7f;
		v >>= 7;
		if ((v === 0 && (byte & 0x40) === 0) || (v === -1 && (byte & 0x40) !== 0)) {
			out.push(byte);
			return out;
		}
		out.push(byte | 0x80);
	}
}

function encStr(text) {
	const bytes = [...Buffer.from(text, 'utf8')];
	return [...uleb(bytes.length), ...bytes];
}

function section(id, body) {
	return [id, ...uleb(body.length), ...body];
}

function dylinkSection({
	memorySize = 0,
	memoryAlign = 0,
	tableSize = 0,
	tableAlign = 0,
	needed = [],
	exportInfo = [],
	importInfo = [],
	extraSubsections = [],
} = {}) {
	const subs = [];
	const memPayload = [...uleb(memorySize), ...uleb(memoryAlign), ...uleb(tableSize), ...uleb(tableAlign)];
	subs.push(1, ...uleb(memPayload.length), ...memPayload);
	if (needed.length) {
		const payload = [...uleb(needed.length), ...needed.flatMap(encStr)];
		subs.push(2, ...uleb(payload.length), ...payload);
	}
	if (exportInfo.length) {
		const payload = [...uleb(exportInfo.length), ...exportInfo.flatMap(([name, flags]) => [...encStr(name), ...uleb(flags)])];
		subs.push(3, ...uleb(payload.length), ...payload);
	}
	if (importInfo.length) {
		const payload = [
			...uleb(importInfo.length),
			...importInfo.flatMap(([mod, name, flags]) => [...encStr(mod), ...encStr(name), ...uleb(flags)]),
		];
		subs.push(4, ...uleb(payload.length), ...payload);
	}
	for (const [type, payload] of extraSubsections) {
		subs.push(type, ...uleb(payload.length), ...payload);
	}
	return section(0, [...encStr('dylink.0'), ...subs]);
}

function buildWasm({
	dylink = {},
	types = [],
	imports = [],
	funcs = [],
	globals = [],
	exports = [],
	bodies = [],
} = {}) {
	const bytes = [0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00];
	if (dylink !== null) {
		bytes.push(...dylinkSection(dylink));
	}
	if (types.length) {
		const payload = [
			...uleb(types.length),
			...types.flatMap(([params, results]) => [0x60, ...uleb(params.length), ...params, ...uleb(results.length), ...results]),
		];
		bytes.push(...section(1, payload));
	}
	if (imports.length) {
		const payload = [
			...uleb(imports.length),
			...imports.flatMap((imp) => {
				if (imp.kind === 'func') {
					return [...encStr(imp.module), ...encStr(imp.name), 0x00, ...uleb(imp.type)];
				}
				if (imp.kind === 'table') {
					return [...encStr(imp.module), ...encStr(imp.name), 0x01, 0x70, 0x00, ...uleb(imp.min || 0)];
				}
				if (imp.kind === 'memory') {
					return [...encStr(imp.module), ...encStr(imp.name), 0x02, 0x00, ...uleb(imp.min || 0)];
				}
				if (imp.kind === 'global') {
					return [...encStr(imp.module), ...encStr(imp.name), 0x03, imp.type ?? I32, imp.mutable ? 1 : 0];
				}
				if (imp.kind === 'tag') {
					return [...encStr(imp.module), ...encStr(imp.name), 0x04, 0x00, ...uleb(imp.type)];
				}
				throw new Error(`unknown import kind: ${imp.kind}`);
			}),
		];
		bytes.push(...section(2, payload));
	}
	if (funcs.length) {
		bytes.push(...section(3, [...uleb(funcs.length), ...funcs.flatMap(uleb)]));
	}
	if (globals.length) {
		const payload = [
			...uleb(globals.length),
			...globals.flatMap((g) => [g.type ?? I32, g.mutable ? 1 : 0, 0x41, ...sleb(g.value), 0x0b]),
		];
		bytes.push(...section(6, payload));
	}
	if (exports.length) {
		const kindMap = { func: 0x00, global: 0x03, tag: 0x04 };
		const payload = [
			...uleb(exports.length),
			...exports.flatMap(([name, kind, idx]) => [...encStr(name), kindMap[kind], ...uleb(idx)]),
		];
		bytes.push(...section(7, payload));
	}
	if (bodies.length) {
		const payload = [
			...uleb(bodies.length),
			...bodies.flatMap((body) => [...uleb(body.length + 2), 0x00, ...body, 0x0b]),
		];
		bytes.push(...section(10, payload));
	}
	return new Uint8Array(bytes);
}

// Create an isolated Emscripten runtime context for library_godot_dylink.js.
function createRuntime({
	tableInitial = 1,
	tableOccupiedAt = null,
	wasmExports = {},
	wasmImports = {},
	Module = {},
	failMallocAfter = Infinity,
} = {}) {
	const library = {};
	vm.runInNewContext(source, {
		autoAddDeps() {},
		addToLibrary(obj) {
			Object.assign(library, obj);
		},
	});

	const wasmMemory = new WebAssembly.Memory({ initial: 32 });
	const heap = new Uint8Array(wasmMemory.buffer);
	const wasmTable = new WebAssembly.Table({ initial: tableInitial, element: 'anyfunc' });
	if (tableOccupiedAt !== null) {
		const dummy = new WebAssembly.Instance(new WebAssembly.Module(buildWasm({
			dylink: null,
			types: [[[], []]],
			funcs: [0],
			exports: [['f', 'func', 0]],
			bodies: [[]],
		}))).exports.f;
		wasmTable.set(tableOccupiedAt, dummy);
	}

	let nextAlloc = 256;
	let mallocCalls = 0;
	const errors = [];
	const tableUpdates = [];
	const functionsInTableMap = new WeakMap();
	const decoder = new TextDecoder();
	const encoder = new TextEncoder();

	function _malloc(size) {
		mallocCalls++;
		if (mallocCalls > failMallocAfter) {
			return 0;
		}
		const ptr = nextAlloc;
		nextAlloc += Math.max(size, 1);
		return ptr;
	}

	function writeString(text) {
		const bytes = encoder.encode(text);
		const ptr = _malloc(bytes.length + 1);
		heap.set(bytes, ptr);
		heap[ptr + bytes.length] = 0;
		return ptr;
	}

	function readString(ptr) {
		let end = ptr;
		while (end < heap.length && heap[end] !== 0) {
			end++;
		}
		return decoder.decode(heap.subarray(ptr, end));
	}

	const context = vm.createContext({
		WebAssembly,
		HEAPU8: heap,
		wasmMemory,
		wasmTable,
		wasmExports,
		wasmImports,
		Module,
		functionsInTableMap,
		_malloc,
		// Emscripten 6 zeroMemory returns the heap instead of the pointer.
		zeroMemory(ptr, size) {
			heap.fill(0, ptr, ptr + size);
			return heap;
		},
		alignMemory(size, align) {
			return Math.ceil(size / align) * align;
		},
		addFunction(fn) {
			if (functionsInTableMap.has(fn)) {
				return functionsInTableMap.get(fn);
			}
			const index = wasmTable.length;
			wasmTable.grow(1);
			wasmTable.set(index, fn);
			functionsInTableMap.set(fn, index);
			return index;
		},
		updateTableMap(offset, count) {
			tableUpdates.push([offset, count]);
			for (let i = offset; i < offset + count; i++) {
				const fn = wasmTable.get(i);
				if (fn) {
					functionsInTableMap.set(fn, i);
				}
			}
		},
		UTF8ArrayToString(arr, idx, maxBytes) {
			return decoder.decode(arr.subarray(idx, idx + maxBytes));
		},
		UTF8ToString: readString,
		stringToNewUTF8: writeString,
		err(msg) {
			errors.push(msg);
		},
	});

	const emit = (fn) => vm.runInContext(`(${fn})`, context);
	context.GodotDylink = {};
	for (const [key, value] of Object.entries(library.$GodotDylink)) {
		context.GodotDylink[key] = typeof value === 'function' ? emit(value) : structuredClone(value);
	}
	const api = {
		open: emit(library.godot_js_dylink_open),
		threadLoad: emit(library.godot_js_dylink_thread_load),
		symbol: emit(library.godot_js_dylink_symbol),
		close: emit(library.godot_js_dylink_close),
		error: emit(library.godot_js_dylink_error),
	};

	function openBytes(name, wasmBytes) {
		const namePtr = writeString(name);
		const bufPtr = _malloc(wasmBytes.length);
		heap.set(wasmBytes, bufPtr);
		return api.open(namePtr, bufPtr, wasmBytes.length);
	}

	function threadLoadBytes(index, name, wasmBytes, layoutStr = null) {
		const namePtr = writeString(name);
		const bufPtr = _malloc(wasmBytes.length);
		heap.set(wasmBytes, bufPtr);
		const layoutPtr = layoutStr ? writeString(layoutStr) : 0;
		return api.threadLoad(index, namePtr, bufPtr, wasmBytes.length, layoutPtr);
	}

	return {
		dylink: context.GodotDylink,
		api,
		wasmMemory,
		wasmTable,
		heap,
		errors,
		tableUpdates,
		writeString,
		readString,
		openBytes,
		threadLoadBytes,
		getMallocCalls: () => mallocCalls,
	};
}

test('metadata parses memory, table, needed, weak imports, TLS exports, and skips unknown subsections', () => {
	const { dylink } = createRuntime();
	const bytes = buildWasm({
		dylink: {
			memorySize: 300,
			memoryAlign: 4,
			tableSize: 130,
			needed: ['libdep.wasm'],
			exportInfo: [['tls_var', 0x100], ['plain_var', 0x0]],
			importInfo: [['env', 'weak_sym', 0x1], ['env', 'strong_sym', 0x0]],
			extraSubsections: [[99, [1, 2, 3, 4]]],
		},
	});
	const meta = dylink.metadata(new WebAssembly.Module(bytes));
	assert.equal(meta.memorySize, 300);
	assert.equal(meta.memoryAlign, 4);
	assert.equal(meta.tableSize, 130);
	assert.deepEqual([...meta.needed], ['libdep.wasm']);
	assert.deepEqual([...meta.tls], ['tls_var']);
	assert.deepEqual([...meta.weak], ['weak_sym']);
});

test('load rejects modules missing dylink.0 or exporting thread-local symbols', () => {
	const rt = createRuntime();
	const plain = buildWasm({ dylink: null });
	assert.equal(rt.openBytes('plain.wasm', plain), 0);
	assert.match(rt.readString(rt.api.error()), /no dylink\.0 section/);

	const tls = buildWasm({ dylink: { exportInfo: [['tl', 0x100]] } });
	assert.equal(rt.openBytes('tls.wasm', tls), 0);
	assert.match(rt.readString(rt.api.error()), /thread-local exports are not supported/);
});

test('single-threaded load relocates data, runs lifecycle hooks, resolves symbols, and refcounts close', () => {
	const events = [];
	const rt = createRuntime({
		wasmExports: {
			record(tag) {
				events.push(tag);
			},
		},
	});
	// Module imports memory, __memory_base, __stack_pointer, record; exports data global, lifecycle hooks, and func.
	const bytes = buildWasm({
		dylink: { memorySize: 32, memoryAlign: 4, tableSize: 2 },
		types: [
			[[I32], []], // 0: (i32) -> ()
			[[I32, I32], []], // 1: (i32, i32) -> ()
			[[], []], // 2: () -> ()
			[[], [I32]], // 3: () -> i32
		],
		imports: [
			{ kind: 'memory', module: 'env', name: 'memory' },
			{ kind: 'global', module: 'env', name: '__memory_base', type: I32, mutable: false },
			{ kind: 'global', module: 'env', name: '__stack_pointer', type: I32, mutable: true },
			{ kind: 'func', module: 'env', name: 'record', type: 0 },
		],
		funcs: [1, 2, 2, 3],
		globals: [{ type: I32, mutable: false, value: 8 }],
		exports: [
			['data_sym', 'global', 2],
			['__set_stack_limits', 'func', 1],
			['__wasm_apply_data_relocs', 'func', 2],
			['__wasm_call_ctors', 'func', 3],
			['get_base', 'func', 4],
		],
		bodies: [
			[0x41, ...sleb(1), 0x10, 0], // __set_stack_limits: record(1)
			[0x41, ...sleb(2), 0x10, 0], // __wasm_apply_data_relocs: record(2)
			[0x41, ...sleb(3), 0x10, 0], // __wasm_call_ctors: record(3)
			[0x23, 0], // get_base: global.get __memory_base
		],
	});

	const handle = rt.openBytes('ext.wasm', bytes);
	assert.equal(handle, 1);
	assert.deepEqual(events, [1, 2, 3]);

	const fnSlot = rt.api.symbol(handle, rt.writeString('get_base'));
	assert.ok(fnSlot > 0);
	const memBase = rt.wasmTable.get(fnSlot)();
	assert.equal(memBase % 16, 0);
	assert.equal(rt.api.symbol(handle, rt.writeString('data_sym')), memBase + 8);
	// Same function keeps the same table index.
	assert.equal(rt.api.symbol(handle, rt.writeString('get_base')), fnSlot);

	// Reopening increments refcount without re-running constructors.
	assert.equal(rt.openBytes('ext.wasm', bytes), handle);
	assert.deepEqual(events, [1, 2, 3]);

	rt.api.close(handle);
	assert.equal(rt.api.symbol(handle, rt.writeString('get_base')), fnSlot);
	rt.api.close(handle);
	assert.equal(rt.api.symbol(handle, rt.writeString('get_base')), 0);
	assert.match(rt.readString(rt.api.error()), /invalid library handle/);
});

test('resolves mainSymbol, needed libraries, GOT priority, weak symbols, and deferred errors', () => {
	const rt = createRuntime({
		wasmExports: { main_data: new WebAssembly.Global({ value: 'i32', mutable: false }, 4096) },
		wasmImports: { imported_fn: () => 11 },
		Module: { _mod_fn: () => 22 },
	});

	const depBytes = buildWasm({
		dylink: { memorySize: 16, memoryAlign: 3 },
		types: [[[], [I32]]],
		funcs: [0],
		globals: [{ type: I32, mutable: false, value: 4 }],
		exports: [
			['dep_fn', 'func', 0],
			['shared_data', 'global', 0],
		],
		bodies: [[0x41, ...sleb(33)]],
	});

	const consumerBytes = buildWasm({
		dylink: {
			needed: ['dep.wasm'],
			importInfo: [
				['env', 'weak_missing_fn', 0x1],
				['GOT.mem', 'weak_missing_data', 0x1],
			],
		},
		types: [[[], [I32]]],
		imports: [
			{ kind: 'func', module: 'env', name: 'imported_fn', type: 0 },
			{ kind: 'func', module: 'wasi_snapshot_preview1', name: 'mod_fn', type: 0 },
			{ kind: 'func', module: 'env', name: 'dep_fn', type: 0 },
			{ kind: 'func', module: 'env', name: 'weak_missing_fn', type: 0 },
			{ kind: 'func', module: 'env', name: 'strong_missing_fn', type: 0 },
			{ kind: 'func', module: 'env', name: 'self_fn', type: 0 },
			{ kind: 'global', module: 'GOT.mem', name: 'main_data', type: I32, mutable: true },
			{ kind: 'global', module: 'GOT.mem', name: 'shared_data', type: I32, mutable: true },
			{ kind: 'global', module: 'GOT.mem', name: 'weak_missing_data', type: I32, mutable: true },
		],
		funcs: [0, 0, 0, 0, 0],
		globals: [{ type: I32, mutable: false, value: 12 }],
		exports: [
			['self_fn', 'func', 6],
			['shared_data', 'global', 3], // Own definition overrides dep.wasm's shared_data.
			['sum_calls', 'func', 7],
			['call_missing', 'func', 8],
			['read_got', 'func', 9],
			['read_weak_got', 'func', 10],
		],
		bodies: [
			[0x41, ...sleb(44)], // self_fn
			[0x10, 0, 0x10, 1, 0x6a, 0x10, 2, 0x6a, 0x10, 5, 0x6a], // imported_fn + mod_fn + dep_fn + self_fn
			[0x10, 4], // strong_missing_fn
			[0x23, 0, 0x23, 1, 0x6a], // main_data + own shared_data (memoryBase=0 -> 12)
			[0x23, 2], // weak_missing_data -> 0
		],
	});

	// Loading consumer before its needed library fails clearly.
	assert.equal(rt.openBytes('consumer.wasm', consumerBytes), 0);
	assert.match(rt.readString(rt.api.error()), /needs 'dep\.wasm', which is not loaded/);

	assert.equal(rt.openBytes('dep.wasm', depBytes), 1);
	const handle = rt.openBytes('consumer.wasm', consumerBytes);
	assert.equal(handle, 2);

	// Only strong_missing_fn is reported; weak_missing_fn is silent and self_fn resolves lazily.
	assert.equal(rt.errors.length, 1);
	assert.match(rt.errors[0], /strong_missing_fn/);
	assert.doesNotMatch(rt.errors[0], /weak_missing_fn/);

	const call = (name) => rt.wasmTable.get(rt.api.symbol(handle, rt.writeString(name)))();
	assert.equal(call('sum_calls'), 11 + 22 + 33 + 44);
	assert.equal(call('read_got'), 4096 + 12);
	assert.equal(call('read_weak_got'), 0);
	assert.throws(() => call('call_missing'), /called 'strong_missing_fn'/);
});

test('GOT validation rejects unresolved strong symbols, type mismatches, and unsupported import modules', () => {
	const rt = createRuntime({
		wasmExports: {
			not_a_func: new WebAssembly.Global({ value: 'i32', mutable: false }, 7),
			not_a_data: () => 0,
		},
	});

	for (const [label, imports, pattern] of [
		['missing GOT.mem', [{ kind: 'global', module: 'GOT.mem', name: 'absent', type: I32, mutable: true }], /unresolved data symbol 'absent'/],
		['missing GOT.func', [{ kind: 'global', module: 'GOT.func', name: 'absent', type: I32, mutable: true }], /unresolved function symbol 'absent'/],
		['GOT.func non-function', [{ kind: 'global', module: 'GOT.func', name: 'not_a_func', type: I32, mutable: true }], /is not a function/],
		['GOT.mem non-number', [{ kind: 'global', module: 'GOT.mem', name: 'not_a_data', type: I32, mutable: true }], /is not a data address/],
		['bad module', [{ kind: 'global', module: 'other', name: 'x', type: I32, mutable: false }], /unsupported import module 'other'/],
		['unresolved global', [{ kind: 'global', module: 'env', name: 'toString', type: I32, mutable: false }], /unresolved global import 'toString'/],
	]) {
		const bytes = buildWasm({ imports });
		assert.equal(rt.openBytes(`${label}.wasm`, bytes), 0, label);
		assert.match(rt.readString(rt.api.error()), pattern, label);
	}
});

test('shared threaded load shares memory layout and function table slots across threads', () => {
	let ctorCalls = 0;
	let relocCalls = 0;
	const hostCb = new WebAssembly.Instance(new WebAssembly.Module(buildWasm({
		dylink: null,
		types: [[[], [I32]]],
		funcs: [0],
		exports: [['cb', 'func', 0]],
		bodies: [[0x41, ...sleb(99)]],
	}))).exports.cb;
	const hostExports = {
		on_reloc: () => {
			relocCalls++;
		},
		on_ctor: () => {
			ctorCalls++;
		},
		host_cb: hostCb,
	};

	const bytes = buildWasm({
		dylink: { memorySize: 32, memoryAlign: 4, tableSize: 1 },
		types: [
			[[], []],
			[[], [I32]],
		],
		imports: [
			{ kind: 'table', module: 'env', name: '__indirect_function_table', min: 1 },
			{ kind: 'global', module: 'env', name: '__memory_base', type: I32, mutable: false },
			{ kind: 'global', module: 'env', name: '__table_base', type: I32, mutable: false },
			{ kind: 'global', module: 'GOT.func', name: 'host_cb', type: I32, mutable: true },
			{ kind: 'func', module: 'env', name: 'on_reloc', type: 0 },
			{ kind: 'func', module: 'env', name: 'on_ctor', type: 0 },
		],
		funcs: [0, 0, 1, 1],
		exports: [
			['__wasm_apply_data_relocs', 'func', 2],
			['__wasm_call_ctors', 'func', 3],
			['get_host_cb_slot', 'func', 4],
			['get_mem_base', 'func', 5],
		],
		bodies: [
			[0x10, 0], // on_reloc
			[0x10, 1], // on_ctor
			[0x23, 2], // global.get GOT.func.host_cb
			[0x23, 0], // global.get __memory_base
		],
	});

	// Thread 1: table slots 1..15 are reserved for side modules; slot 16 is the first main-module function.
	const t1 = createRuntime({ tableInitial: 20, tableOccupiedAt: 16, wasmExports: hostExports });
	const layoutPtr = t1.threadLoadBytes(0, 'shared.wasm', bytes, null);
	assert.ok(layoutPtr > 0, t1.readString(t1.api.error()));
	const layoutJson = t1.readString(layoutPtr);
	const layout = JSON.parse(layoutJson);
	assert.equal(layout.tableBase, 1);
	assert.equal(layout.tableEnd, 16);
	assert.equal(ctorCalls, 1);
	assert.equal(relocCalls, 1);

	const t1Slot = t1.api.symbol(1, t1.writeString('get_host_cb_slot'));
	const t1GotSlot = t1.wasmTable.get(t1Slot)();
	assert.equal(t1.wasmTable.get(t1GotSlot)(), 99);

	// Calling threadLoad again on the same worker reuses the existing instance.
	const mallocBefore = t1.getMallocCalls();
	assert.equal(t1.dylink.load('shared.wasm', bytes, { index: 0, layout }), 1);
	assert.equal(t1.getMallocCalls(), mallocBefore);

	// Thread 2 instantiates at the same layout without re-allocating data or re-running ctors/relocs.
	const t2 = createRuntime({ tableInitial: 20, tableOccupiedAt: 16, wasmExports: hostExports });
	const res2 = t2.threadLoadBytes(0, 'shared.wasm', bytes, layoutJson);
	assert.ok(res2 > 0);
	assert.equal(ctorCalls, 1);
	assert.equal(relocCalls, 1);

	const t2Slot = t2.api.symbol(1, t2.writeString('get_host_cb_slot'));
	assert.equal(t2Slot, t1Slot);
	assert.equal(t2.wasmTable.get(t2Slot)(), t1GotSlot);
	assert.equal(t2.wasmTable.get(t1GotSlot)(), 99);

	const t2MemBase = t2.wasmTable.get(t2.api.symbol(1, t2.writeString('get_mem_base')))();
	assert.equal(t2MemBase, layout.memoryBase);
});

test('shared threaded load enforces reserved table bounds and reports occupied slots', () => {
	const bytes = buildWasm({
		dylink: { tableSize: 2 },
		types: [[[], []]],
		funcs: [0, 0],
		exports: [['a', 'func', 0], ['b', 'func', 1]],
		bodies: [[], []],
	});

	// Only slots 1..2 are free before main module slot 3, but module needs 2 + 2 = 4 slots.
	const small = createRuntime({ tableInitial: 5, tableOccupiedAt: 3 });
	assert.equal(small.threadLoadBytes(0, 'big.wasm', bytes, null), 0);
	assert.match(small.readString(small.api.error()), /TwoDogWebSideModuleTableSlots/);

	// Secondary thread with slot 2 already occupied fails and logs an error.
	const layout = JSON.stringify({ memoryBase: 0, tableBase: 1, tableSize: 4, tableEnd: 10 });
	const occupied = createRuntime({ tableInitial: 12, tableOccupiedAt: 2 });
	assert.equal(occupied.threadLoadBytes(0, 'big.wasm', bytes, layout), 0);
	assert.match(occupied.readString(occupied.api.error()), /table slot 2 is already in use/);
	assert.equal(occupied.errors.length, 1);
});

test('tag imports share main-module tags or fall back to private tags, and OOM reports an error', () => {
	const sharedTag = new WebAssembly.Tag({ parameters: ['i32'] });
	const rt = createRuntime({ wasmExports: { __cpp_exception: sharedTag } });
	const bytes = buildWasm({
		types: [[[I32], []]],
		imports: [
			{ kind: 'tag', module: 'env', name: '__cpp_exception', type: 0 },
			{ kind: 'tag', module: 'env', name: 'private_tag', type: 0 },
		],
		exports: [
			['shared_tag', 'tag', 0],
			['private_tag', 'tag', 1],
		],
	});
	const handle = rt.openBytes('tags.wasm', bytes);
	assert.equal(handle, 1);
	const exports = rt.dylink.libs[handle].exports;
	assert.equal(exports.shared_tag, sharedTag);
	assert.ok(exports.private_tag instanceof WebAssembly.Tag);
	assert.notEqual(exports.private_tag, sharedTag);

	const oom = createRuntime({ failMallocAfter: 2 });
	const withMem = buildWasm({ dylink: { memorySize: 16 } });
	assert.equal(oom.openBytes('oom.wasm', withMem), 0);
	assert.match(oom.readString(oom.api.error()), /out of memory/);
});

test('dedupes libraries by full path while resolving needed entries by basename', () => {
	const rt = createRuntime();
	const makeMod = (retVal, needed = []) => buildWasm({
		dylink: { needed },
		types: [[[], [I32]]],
		funcs: [0],
		exports: [['id', 'func', 0]],
		bodies: [[0x41, ...sleb(retVal)]],
	});
	const depBytes = makeMod(10);
	const aBytes = makeMod(1, ['dep.wasm']);
	const bBytes = makeMod(2, ['dep.wasm']);

	const depHandle = rt.openBytes('res://deps/dep.wasm', depBytes);
	assert.equal(depHandle, 1);

	const aHandle = rt.openBytes('res://addons/a/ext.wasm', aBytes);
	const bHandle = rt.openBytes('res://addons/b/ext.wasm', bBytes);
	assert.notEqual(aHandle, bHandle);
	assert.equal(rt.openBytes('res://addons/a/ext.wasm', aBytes), aHandle);

	const callId = (h) => rt.wasmTable.get(rt.api.symbol(h, rt.writeString('id')))();
	assert.equal(callId(aHandle), 1);
	assert.equal(callId(bHandle), 2);
});

test('needed lookup prefers dependent-relative path and rejects ambiguous basenames regardless of load order', () => {
	const makeDep = (retVal) => buildWasm({
		types: [[[], [I32]]],
		funcs: [0],
		exports: [['dep_val', 'func', 0]],
		bodies: [[0x41, ...sleb(retVal)]],
	});
	const makeConsumer = (needed) => buildWasm({
		dylink: { needed },
		types: [[[], [I32]]],
		imports: [{ kind: 'func', module: 'env', name: 'dep_val', type: 0 }],
		funcs: [0],
		exports: [['call_dep', 'func', 1]],
		bodies: [[0x10, 0]],
	});

	for (const order of [['a', 'b'], ['b', 'a']]) {
		const rt = createRuntime();
		const depBytes = { a: makeDep(11), b: makeDep(22) };
		for (const dir of order) {
			assert.ok(rt.openBytes(`res://addons/${dir}/libdep.wasm`, depBytes[dir]) > 0);
		}

		const aHandle = rt.openBytes('res://addons/a/ext.wasm', makeConsumer(['libdep.wasm']));
		const bHandle = rt.openBytes('res://addons/b/ext.wasm', makeConsumer(['libdep.wasm']));
		assert.ok(aHandle > 0, rt.readString(rt.api.error()));
		assert.ok(bHandle > 0, rt.readString(rt.api.error()));

		const callDep = (h) => rt.wasmTable.get(rt.api.symbol(h, rt.writeString('call_dep')))();
		assert.equal(callDep(aHandle), 11);
		assert.equal(callDep(bHandle), 22);

		// A consumer in another directory has no relative match, so two same-basename deps must fail as ambiguous.
		assert.equal(rt.openBytes('res://addons/c/ext.wasm', makeConsumer(['libdep.wasm'])), 0);
		assert.match(rt.readString(rt.api.error()), /ambiguous dependency 'libdep\.wasm'/);

		// An exact path resolves cleanly even when multiple basenames are loaded.
		const exactHandle = rt.openBytes('res://addons/c/exact.wasm', makeConsumer(['res://addons/b/libdep.wasm']));
		assert.ok(exactHandle > 0, rt.readString(rt.api.error()));
		assert.equal(callDep(exactHandle), 22);
	}
});

test('tableAlign aligns __table_base in single-threaded and shared threaded loads', () => {
	const bytes = buildWasm({
		dylink: { tableSize: 2, tableAlign: 3 },
		types: [[[], [I32]]],
		imports: [
			{ kind: 'table', module: 'env', name: '__indirect_function_table', min: 1 },
			{ kind: 'global', module: 'env', name: '__table_base', type: I32, mutable: false },
		],
		funcs: [0],
		exports: [['get_table_base', 'func', 0]],
		bodies: [[0x23, 0]],
	});

	const st = createRuntime({ tableInitial: 3 });
	const meta = st.dylink.metadata(new WebAssembly.Module(bytes));
	assert.equal(meta.tableAlign, 3);
	const handle = st.openBytes('aligned.wasm', bytes);
	assert.equal(handle, 1);
	const stBase = st.wasmTable.get(st.api.symbol(handle, st.writeString('get_table_base')))();
	assert.equal(stBase, 8);
	assert.ok(st.wasmTable.length >= 10);

	const mt = createRuntime({ tableInitial: 20, tableOccupiedAt: 16 });
	const layoutPtr = mt.threadLoadBytes(0, 'aligned.wasm', bytes, null);
	assert.ok(layoutPtr > 0, mt.readString(mt.api.error()));
	const layout = JSON.parse(mt.readString(layoutPtr));
	assert.equal(layout.tableBase, 8);
});

test('$GodotDylink__deps includes UTF8ToString and conditional Emscripten library symbols', () => {
	const loadLib = (systemSyms) => {
		const library = {};
		vm.runInNewContext(source, {
			autoAddDeps() {},
			addToLibrary(obj) {
				Object.assign(library, obj);
			},
			LibraryManager: { library: { ...systemSyms } },
		});
		return library.$GodotDylink__deps;
	};

	const stDeps = loadLib({ $wasmMemory: 'memory' });
	assert.ok(stDeps.includes('$UTF8ToString'));
	assert.ok(stDeps.includes('$wasmMemory'));
	assert.ok(!stDeps.includes('$PThread'));

	const mtDeps = loadLib({ $PThread: {}, $wasmMemory: 'memory', $wasmExports: {}, $wasmImports: {} });
	assert.ok(mtDeps.includes('$PThread'));
	assert.ok(mtDeps.includes('$wasmMemory'));
	assert.ok(mtDeps.includes('$wasmExports'));
	assert.ok(mtDeps.includes('$wasmImports'));
});
