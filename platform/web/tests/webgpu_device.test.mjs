import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../js/engine/webgpu_device.js', import.meta.url), 'utf8');

function createHarness(adapter, { windowTarget = new EventTarget() } = {}) {
	const context = vm.createContext({
		console: { info() {}, error() {}, warn() {} },
		navigator: {
			gpu: {
				requestAdapter: () => Promise.resolve(adapter),
			},
		},
		window: windowTarget,
		GPUBufferUsage: { MAP_READ: 1, COPY_SRC: 4, COPY_DST: 8, STORAGE: 128 },
		GPUMapMode: { READ: 1 },
	});
	vm.runInContext(source, context);
	return { requestDevice: context.godotRequestWebGPUDevice, windowTarget };
}

test('godotRequestWebGPUDevice does not mutate caller descriptor and preserves limit overrides', async () => {
	let receivedDescriptor = null;
	const device = {
		lost: new Promise(() => {}),
		addEventListener() {},
		destroy() {},
	};
	const adapter = {
		features: new Set(['depth32float-stencil8', 'float32-filterable']),
		limits: { maxStorageBuffersPerShaderStage: 16, maxBindGroups: 8 },
		requestDevice(desc) {
			receivedDescriptor = desc;
			return Promise.resolve(device);
		},
	};
	const { requestDevice } = createHarness(adapter);
	const callerDescriptor = {
		label: 'custom',
		requiredFeatures: ['depth32float-stencil8'],
		requiredLimits: { maxBindGroups: 4 },
	};
	const snapshot = structuredClone(callerDescriptor);

	await requestDevice(undefined, callerDescriptor, false);
	assert.deepEqual(callerDescriptor, snapshot);
	assert.equal(receivedDescriptor.label, 'custom');
	assert.deepEqual([...receivedDescriptor.requiredFeatures].sort(), ['depth32float-stencil8', 'float32-filterable']);
	assert.equal(receivedDescriptor.requiredLimits.maxStorageBuffersPerShaderStage, 16);
	assert.equal(receivedDescriptor.requiredLimits.maxBindGroups, 4);
});

test('godotRequestWebGPUDevice removes pagehide listener on device loss and skips it on self-test failure', async () => {
	let resolveLost;
	let destroys = 0;
	const listeners = new Set();
	const windowTarget = {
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
	const device = {
		lost: new Promise((resolve) => {
			resolveLost = resolve;
		}),
		addEventListener() {},
		destroy() {
			destroys++;
		},
	};
	const adapter = {
		features: new Set(),
		limits: {},
		requestDevice: () => Promise.resolve(device),
	};

	const { requestDevice } = createHarness(adapter, { windowTarget });
	await requestDevice(undefined, undefined, false);
	assert.equal(listeners.size, 1);

	resolveLost({ reason: 'destroyed', message: '' });
	await Promise.resolve();
	assert.equal(listeners.size, 0);

	// Failing double-precision self-test destroys device and never leaks a pagehide listener.
	const failingDevice = {
		lost: new Promise(() => {}),
		addEventListener() {},
		destroy() {
			destroys++;
		},
		createBuffer() {
			throw new Error('self-test boom');
		},
	};
	const failingAdapter = {
		features: new Set(),
		limits: {},
		requestDevice: () => Promise.resolve(failingDevice),
	};
	const h2 = createHarness(failingAdapter, { windowTarget });
	await assert.rejects(h2.requestDevice(undefined, undefined, true), /self-test boom/);
	assert.equal(listeners.size, 0);
	assert.equal(destroys, 1);
});
