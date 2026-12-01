import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import vm from 'node:vm';

const configSource = readFileSync(new URL('../js/engine/config.js', import.meta.url), 'utf8');
const engineSource = readFileSync(new URL('../js/engine/engine.js', import.meta.url), 'utf8');
const featuresSource = readFileSync(new URL('../js/engine/features.js', import.meta.url), 'utf8');

function loadEngine(gpu) {
	const calls = [];
	const warnings = [];
	class HTMLCanvasElement {}
	const canvas = new HTMLCanvasElement();
	const context = vm.createContext({
		Response,
		console: { ...console, warn: (...args) => warnings.push(args) },
		window: {},
		navigator: { gpu, language: 'en-US' },
		HTMLCanvasElement,
		document: { getElementsByTagName: () => [canvas] },
		requestAnimationFrame() {},
		Preloader: class {
			preloadedFiles = [];
			loadPromise() {
				return Promise.resolve(new Response(new Uint8Array()));
			}
			preload() {
				return Promise.resolve();
			}
			setProgressFunc() {}
		},
		godotRequestWebGPUDevice() {
			return Promise.reject(new Error('no adapter'));
		},
		Godot() {
			return Promise.resolve({
				initFS: () => Promise.resolve(),
				initConfig() {},
				callMain(args) {
					calls.push([...args]);
				},
			});
		},
	});
	vm.runInContext(
		`${configSource}\n${featuresSource}\n${engineSource
			.replaceAll('___GODOT_THREADS_ENABLED', 'false')
			.replace('___GODOT_WEBGPU_UNAVAILABLE_REASON___', '""')
			.replace('___GODOT_DOUBLE_PRECISION___', 'false')}`,
		context
	);
	return {
		Engine: context.window.Engine,
		fallbackArgs: context.godotWebGPUFallbackArgs,
		calls,
		warnings,
	};
}

test('godotWebGPUFallbackArgs prepends WebGL Compatibility flags for empty and plain args', () => {
	const { fallbackArgs } = loadEngine(undefined);
	assert.deepEqual(
		[...fallbackArgs([])],
		['--rendering-driver', 'opengl3', '--rendering-method', 'gl_compatibility']
	);
	assert.deepEqual(
		[...fallbackArgs(['--main-pack', 'game.pck', '--verbose'])],
		['--rendering-driver', 'opengl3', '--rendering-method', 'gl_compatibility', '--main-pack', 'game.pck', '--verbose']
	);
});

test('godotWebGPUFallbackArgs strips repeated driver and method flags without mutating input', () => {
	const { fallbackArgs } = loadEngine(undefined);
	const input = [
		'--verbose',
		'--rendering-driver', 'webgpu',
		'--rendering-method', 'forward_plus',
		'--main-pack', 'game.pck',
		'--rendering-driver', 'webgpu',
		'--rendering-method', 'mobile',
	];
	const snapshot = [...input];
	assert.deepEqual(
		[...fallbackArgs(input)],
		['--rendering-driver', 'opengl3', '--rendering-method', 'gl_compatibility', '--verbose', '--main-pack', 'game.pck']
	);
	assert.deepEqual(input, snapshot);
});

for (const separator of ['--', '++']) {
	test(`godotWebGPUFallbackArgs preserves user arguments after ${separator}`, () => {
		const { fallbackArgs } = loadEngine(undefined);
		assert.deepEqual(
			[...fallbackArgs([
				'--rendering-driver', 'webgpu',
				'--rendering-method', 'mobile',
				separator,
				'--rendering-driver', 'user-driver',
				'--rendering-method', 'user-method',
			])],
			[
				'--rendering-driver', 'opengl3',
				'--rendering-method', 'gl_compatibility',
				separator,
				'--rendering-driver', 'user-driver',
				'--rendering-method', 'user-method',
			]
		);
	});
}

test('godotWebGPUFallbackArgs handles trailing driver or method flag without a value', () => {
	const { fallbackArgs } = loadEngine(undefined);
	assert.deepEqual(
		[...fallbackArgs(['--verbose', '--rendering-driver'])],
		['--rendering-driver', 'opengl3', '--rendering-method', 'gl_compatibility', '--verbose']
	);
	assert.deepEqual(
		[...fallbackArgs(['--verbose', '--rendering-method'])],
		['--rendering-driver', 'opengl3', '--rendering-method', 'gl_compatibility', '--verbose']
	);
});

test('Engine.start applies the hoisted fallback helper when WebGPU init falls back', async () => {
	const { Engine, calls, warnings } = loadEngine(undefined);
	const engine = new Engine({ renderingDriver: 'webgpu' });
	await engine.init('godot');
	await engine.start({
		args: ['--main-pack', 'game.pck', '--rendering-driver', 'webgpu', '--rendering-method', 'mobile', '--', '--rendering-driver', 'keep'],
	});
	assert.equal(warnings.length, 1);
	assert.deepEqual(calls, [[
		'--rendering-driver', 'opengl3', '--rendering-method', 'gl_compatibility',
		'--main-pack', 'game.pck', '--', '--rendering-driver', 'keep',
	]]);
});
