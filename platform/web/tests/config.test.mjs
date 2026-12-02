import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../js/engine/config.js', import.meta.url), 'utf8');

function locateFileFor(loadPath, initConfig = {}) {
	const context = vm.createContext({});
	vm.runInContext(`${source}\nthis.InternalConfig = InternalConfig;`, context);
	const config = new context.InternalConfig(initConfig);
	return config.getModuleConfig(loadPath, new Response()).locateFile;
}

test('locateFile resolves .NET _framework assets relative to a bare executable path', () => {
	const locateFile = locateFileFor('godot');
	assert.equal(locateFile('dotnet.js'), '_framework/dotnet.js');
	assert.equal(locateFile('dotnet.runtime.js'), '_framework/dotnet.runtime.js');
	assert.equal(locateFile('dotnet.native.wasm'), 'godot.wasm');
});

test('locateFile resolves .NET _framework assets relative to nested and dot-relative paths', () => {
	for (const [loadPath, expectedPrefix] of [
		['./game', './_framework/'],
		['assets/game', 'assets/_framework/'],
		['a/b/c/game', 'a/b/c/_framework/'],
		['/sub/game', '/sub/_framework/'],
		['/game', '/_framework/'],
	]) {
		const locateFile = locateFileFor(loadPath);
		assert.equal(locateFile('dotnet.js'), `${expectedPrefix}dotnet.js`);
		assert.equal(locateFile('dotnet.native.wasm'), `${loadPath}.wasm`);
	}
});

test('locateFile maps Godot artifacts and leaves unrelated paths unchanged', () => {
	const locateFile = locateFileFor('sub/mygame');
	assert.equal(locateFile('godot.js'), 'sub/mygame.js');
	assert.equal(locateFile('godot.wasm'), 'sub/mygame.wasm');
	assert.equal(locateFile('godot.side.wasm'), 'sub/mygame.side.wasm');
	assert.equal(locateFile('godot.audio.worklet.js'), 'sub/mygame.audio.worklet.js');
	assert.equal(locateFile('godot.audio.position.worklet.js'), 'sub/mygame.audio.position.worklet.js');
	assert.equal(locateFile('custom.wasm'), 'custom.wasm');
});
