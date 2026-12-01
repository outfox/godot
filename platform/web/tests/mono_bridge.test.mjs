import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import { gzipSync } from 'node:zlib';
import vm from 'node:vm';

const bridgeSource = readFileSync(new URL('../../../modules/mono/web/mono_bridge.js', import.meta.url), 'utf8');
const preloaderSource = readFileSync(new URL('../js/engine/preloader.js', import.meta.url), 'utf8');

function loadBridge(dotnetModule, windowObj = undefined, extraGlobals = {}) {
	// Replace dynamic import('./_framework/dotnet.js') with injected mock for isolated Node testing.
	const patched = bridgeSource.replace(
		"await import('./_framework/dotnet.js')",
		'await __mockImportDotnet()'
	);
	const context = vm.createContext({
		Response,
		MessageChannel,
		crypto,
		window: windowObj,
		__mockImportDotnet: () => Promise.resolve({ dotnet: dotnetModule }),
		...extraGlobals,
	});
	vm.runInContext(`${patched}\nthis.Godot = Godot;`, context);
	return context.Godot;
}

test('mono_bridge delegates binary resources to godotLoadResource and avoids double-inflation', async () => {
	let capturedLoader = null;
	const dotnetMock = {
		withModuleConfig() {
			return this;
		},
		withConfig() {
			return this;
		},
		withResourceLoader(fn) {
			capturedLoader = fn;
			return this;
		},
		download: () => Promise.resolve(),
		create: () => Promise.resolve({
			setModuleImports() {},
			getAssemblyExports: () => Promise.resolve({}),
			getConfig: () => ({ mainAssemblyName: 'Game' }),
			runMain() {},
			Module: {},
		}),
	};

	const requested = [];
	const files = {
		'_framework/App.wasm.gz': [Uint8Array.of(1, 2, 3), { 'Content-Encoding': 'gzip' }],
		'_framework/Data.dat.gz': gzipSync(Uint8Array.of(4, 5)),
		'_framework/Fallback.wasm.gz': ['<html>spa</html>', { 'Content-Type': 'text/html; charset=utf-8' }],
		'_framework/Fallback.wasm': Uint8Array.of(6, 7),
	};
	const pCtx = vm.createContext({
		Response, ReadableStream, DecompressionStream, setTimeout, requestAnimationFrame() {},
		fetch(url) {
			requested.push(url);
			const [body, headers] = [files[url]].flat();
			return Promise.resolve(body ? new Response(body, { headers }) : new Response(null, { status: 404 }));
		},
	});
	vm.runInContext(`${preloaderSource}\nthis.preloader = new Preloader();`, pCtx);

	let bytes = 0;
	const Godot = loadBridge(dotnetMock);
	await Godot({
		locateFile: (p) => p,
		getPreloadedWasm: () => null,
		godotLoadResource: (url) => pCtx.preloader.loadPromise(url, 0, true, '.gz', (n) => {
			bytes += n;
		}),
	});

	const r1 = await capturedLoader('assembly', 'App.wasm', '_framework/App.wasm');
	assert.deepEqual([...new Uint8Array(await r1.arrayBuffer())], [1, 2, 3]);
	const r2 = await capturedLoader('icu', 'Data.dat', '_framework/Data.dat');
	assert.deepEqual([...new Uint8Array(await r2.arrayBuffer())], [4, 5]);
	const r3 = await capturedLoader('assembly', 'Fallback.wasm', '_framework/Fallback.wasm');
	assert.deepEqual([...new Uint8Array(await r3.arrayBuffer())], [6, 7]);
	// JS resources still bypass binary loader.
	assert.equal(capturedLoader('js-module-runtime', 'dotnet.runtime.js', '_framework/dotnet.runtime.js'), null);
	assert.equal(bytes, 7);
	assert.deepEqual(requested, [
		'_framework/App.wasm.gz',
		'_framework/Data.dat.gz',
		'_framework/Fallback.wasm.gz',
		'_framework/Fallback.wasm',
	]);
});

test('mono_bridge drops postMessage wrapper after worker loads while preserving message order', async () => {
	let resolveLoad;
	const pthreads = {
		loadWasmModuleToWorker: () => new Promise((resolve) => {
			resolveLoad = resolve;
		}),
	};
	const dotnetMock = {
		withModuleConfig() {
			return this;
		},
		withConfig() {
			return this;
		},
		withResourceLoader() {
			return this;
		},
		download: () => Promise.resolve(),
		create: () => Promise.resolve({
			setModuleImports() {},
			getAssemblyExports: () => Promise.resolve({}),
			getConfig: () => ({ mainAssemblyName: 'Game' }),
			runMain() {},
			Module: { PThread: pthreads },
		}),
	};

	const Godot = loadBridge(dotnetMock);
	await Godot({ locateFile: (p) => p, getPreloadedWasm: () => null });

	const posted = [];
	class FakeWorker {
		postMessage(msg) {
			posted.push(msg);
		}
	}
	const worker = new FakeWorker();
	const origPost = FakeWorker.prototype.postMessage;

	const loaded = pthreads.loadWasmModuleToWorker(worker);
	assert.notEqual(worker.postMessage, origPost);
	worker.postMessage('queued-1');
	worker.postMessage('queued-2');
	assert.deepEqual(posted, []);

	const afterThen = loaded.then(() => {
		assert.equal(worker.postMessage, origPost);
		assert.equal(Object.hasOwn(worker, 'postMessage'), false);
		worker.postMessage('direct-3');
	});
	resolveLoad();
	await afterThen;
	assert.deepEqual(posted, ['queued-1', 'queued-2', 'direct-3']);
});

test('prepareWorkerWebGPU cleans up its pagehide listener on module exit and repeated calls', async () => {
	const listeners = new Set();
	const windowObj = {
		addEventListener(type, fn) {
			if (type === 'pagehide') {
				listeners.add(fn);
			}
		},
		removeEventListener(type, fn) {
			if (type === 'pagehide') {
				listeners.delete(fn);
			}
		},
	};
	class MockMessageChannel {
		constructor() {
			this.port1 = {
				postMessage: (data) => queueMicrotask(() => this.port2.onmessage?.({ data })),
				close() {},
			};
			this.port2 = {
				postMessage: (data) => queueMicrotask(() => this.port1.onmessage?.({ data })),
				close() {},
			};
		}
	}
	const Godot = loadBridge({}, windowObj, { MessageChannel: MockMessageChannel });

	const destroyed = [];
	const worker = {
		info: { isDeputy: true },
		addEventListener() {},
		removeEventListener() {},
		postMessage(msg) {
			if (msg.godotWebGPU) {
				const port = msg.godotWebGPU;
				port.onmessage = () => {
					port.postMessage(true);
					port.close();
				};
				port.postMessage(true);
			} else if (msg.godotWebGPUDestroy) {
				destroyed.push(true);
			}
		},
	};
	let prevExitCalls = 0;
	const origOnExit = () => {
		prevExitCalls++;
	};
	const module = {
		PThread: { pthreads: { 1: worker } },
		onExit: origOnExit,
	};
	const makeCanvas = () => ({
		setAttribute() {},
		transferControlToOffscreen: () => ({ width: 320, height: 240 }),
	});

	await Godot.prepareWorkerWebGPU(module, makeCanvas());
	assert.equal(listeners.size, 1);

	// Repeated prepare replaces the previous listener instead of accumulating.
	await Godot.prepareWorkerWebGPU(module, makeCanvas());
	assert.equal(listeners.size, 1);

	// Module exit removes the pagehide listener and restores original onExit.
	module.onExit(0);
	assert.equal(listeners.size, 0);
	assert.equal(prevExitCalls, 1);
	assert.equal(module.onExit, origOnExit);
	assert.equal(destroyed.length, 0);
});
