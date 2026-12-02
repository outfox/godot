import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import vm from 'node:vm';
import { gzipSync } from 'node:zlib';

const read = (path) => readFileSync(new URL(path, import.meta.url), 'utf8');
const bridgeSource = read('../../../modules/mono/web/mono_bridge.js')
	.replace("await import('./_framework/dotnet.js')", 'await importDotnet()');
const engineSources = `${read('../js/engine/preloader.js')}\n${read('../js/engine/config.js')}`;

// Starts the bridge with the module config the engine builds, and returns the resource loader .NET receives.
// A file entry may be a function returning the entry or a rejected promise; retries run without their 1 s delay.
async function bridgeResourceLoader(config, files, requested, Module = {}) {
	const engine = vm.createContext({
		Response, ReadableStream, DecompressionStream, setTimeout: (fn) => setTimeout(fn, 0), requestAnimationFrame() {},
		fetch(url) {
			requested.push(url);
			const entry = typeof files[url] === 'function' ? files[url]() : files[url];
			if (entry instanceof Promise) {
				return entry;
			}
			const [body, headers] = [entry].flat();
			return Promise.resolve(body ? new Response(body, { headers }) : new Response(null, { status: 404 }));
		},
	});
	vm.runInContext(engineSources, engine);
	const InternalConfig = vm.runInContext('InternalConfig', engine);
	const moduleConfig = new InternalConfig(config).getModuleConfig('game', null);

	let loader = null;
	const dotnet = {
		withModuleConfig() { return this; },
		withConfig() { return this; },
		withResourceLoader(fn) { loader = fn; return this; },
		download: () => Promise.resolve(),
		create: () => Promise.resolve({
			setModuleImports() {},
			getAssemblyExports: () => Promise.resolve({}),
			getConfig: () => ({ mainAssemblyName: 'Game' }),
			runMain() {},
			Module,
		}),
	};
	const bridge = loadBridge({ importDotnet: () => Promise.resolve({ dotnet }) });
	await vm.runInContext('Godot', bridge)(moduleConfig);
	return loader;
}

function loadBridge(globals) {
	const bridge = vm.createContext({ Response, ...globals });
	vm.runInContext(bridgeSource, bridge);
	return bridge;
}

const bytes = async (response) => [...new Uint8Array(await (await response).arrayBuffer())];

test('the bridge loads .NET binaries through the preloader: decoded, inflated, HTML fallback and progress', async () => {
	const requested = [];
	const progress = [];
	const load = await bridgeResourceLoader({ precompressedSuffix: '.gz', onDotnetProgress: (n) => progress.push(n) }, {
		'_framework/Decoded.wasm.gz': [Uint8Array.of(1, 2, 3), { 'Content-Encoding': 'gzip' }],
		'_framework/Data.dat.gz': gzipSync(Uint8Array.of(4, 5)),
		'_framework/Spa.wasm.gz': ['<html></html>', { 'Content-Type': 'Text/HTML; charset=utf-8' }],
		'_framework/Spa.wasm': Uint8Array.of(6, 7),
	}, requested);

	assert.deepEqual(await bytes(load('assembly', 'Decoded.wasm', '_framework/Decoded.wasm')), [1, 2, 3]);
	assert.deepEqual(await bytes(load('icu', 'Data.dat', '_framework/Data.dat')), [4, 5]);
	assert.deepEqual(await bytes(load('assembly', 'Spa.wasm', '_framework/Spa.wasm')), [6, 7]);
	assert.equal(load('js-module-runtime', 'dotnet.runtime.js', '_framework/dotnet.runtime.js'), null);
	assert.deepEqual(requested, ['_framework/Decoded.wasm.gz', '_framework/Data.dat.gz', '_framework/Spa.wasm.gz', '_framework/Spa.wasm']);
	assert.equal(progress.at(-1), 7);
});

test('the bridge retries a failed download and rejects a file that never arrives', async () => {
	const requested = [];
	let failures = 1;
	const load = await bridgeResourceLoader({ precompressedSuffix: '.gz' }, {
		'_framework/Flaky.wasm.gz': () => (failures-- > 0 ? Promise.reject(new TypeError('network')) : [Uint8Array.of(8), { 'Content-Encoding': 'gzip' }]),
	}, requested);

	assert.deepEqual(await bytes(load('assembly', 'Flaky.wasm', '_framework/Flaky.wasm')), [8]);
	assert.deepEqual(requested, ['_framework/Flaky.wasm.gz', '_framework/Flaky.wasm', '_framework/Flaky.wasm.gz']);
	requested.length = 0;
	await assert.rejects(load('assembly', 'Missing.wasm', '_framework/Missing.wasm'), /Failed loading file '_framework\/Missing.wasm'/);
	assert.equal(requested.length, 8);
});

test('without compression or progress the bridge leaves .NET binaries to the runtime', async () => {
	const requested = [];
	const load = await bridgeResourceLoader({}, {}, requested);
	assert.equal(load('assembly', 'App.wasm', '_framework/App.wasm'), null);
	assert.deepEqual(requested, []);
});

class FakeWorker {
	constructor() {
		this.sent = [];
		this.info = { isDeputy: true };
	}
	postMessage(message) {
		this.sent.push(message);
	}
}

test('a new worker receives the messages posted before it loaded, in order, then posts directly', async () => {
	let finishLoad;
	const Module = { PThread: { loadWasmModuleToWorker: () => new Promise((resolve) => { finishLoad = resolve; }) } };
	await bridgeResourceLoader({}, {}, [], Module);
	const worker = new FakeWorker();
	const loaded = Module.PThread.loadWasmModuleToWorker(worker);
	worker.postMessage('run');
	worker.postMessage('second');
	await Promise.resolve();
	assert.deepEqual(worker.sent, []);
	finishLoad();
	await loaded;
	await new Promise((resolve) => setImmediate(resolve));
	assert.deepEqual(worker.sent, ['run', 'second']);
	assert.equal(Object.hasOwn(worker, 'postMessage'), false);
	worker.postMessage('after');
	assert.deepEqual(worker.sent, ['run', 'second', 'after']);
});

test('preparing the WebGPU worker again, also for a new module, replaces its pagehide listener', async () => {
	const pagehide = new Set();
	const window = {
		addEventListener: (type, fn) => type === 'pagehide' && pagehide.add(fn),
		removeEventListener: (type, fn) => type === 'pagehide' && pagehide.delete(fn),
	};
	const Godot = vm.runInContext('Godot', loadBridge({ window, MessageChannel, crypto }));
	const worker = new FakeWorker();
	worker.addEventListener = worker.removeEventListener = () => {};
	// The worker acknowledges the port, then the transferred canvas.
	worker.postMessage = function (message) {
		if (!message['godotWebGPU']) {
			return FakeWorker.prototype.postMessage.call(this, message);
		}
		const port = message['godotWebGPU'];
		port.onmessage = () => port.postMessage(true);
		port.postMessage(true);
	};
	const module = { PThread: { pthreads: { 1: worker } } };
	const canvas = { transferControlToOffscreen: () => new ArrayBuffer(4), setAttribute() {} };

	await Godot.prepareWorkerWebGPU(module, canvas);
	await Godot.prepareWorkerWebGPU(module, canvas);
	// A restarted engine brings a new module.
	await Godot.prepareWorkerWebGPU({ ...module }, canvas);
	assert.equal(pagehide.size, 1);
	[...pagehide][0]();
	assert.equal(JSON.stringify(worker.sent), '[{"godotWebGPUDestroy":true}]');
});
