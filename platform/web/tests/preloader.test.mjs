import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import { gzipSync } from 'node:zlib';
import vm from 'node:vm';

const source = readFileSync(new URL('../js/engine/preloader.js', import.meta.url), 'utf8');

// files maps a URL to its body, or to [body, headers].
function load(files) {
	const requested = [];
	const context = vm.createContext({
		Response, ReadableStream, DecompressionStream, setTimeout, requestAnimationFrame() {},
		fetch(url) {
			requested.push(url);
			const [body, headers] = [files[url]].flat();
			return Promise.resolve(body ? new Response(body, { headers }) : new Response(null, { status: 404 }));
		},
	});
	vm.runInContext(`${source}\nthis.preloader = new Preloader();`, context);
	return { preloader: context.preloader, requested };
}

function settle(promise) {
	return Promise.race([promise, new Promise((_, reject) => {
		setTimeout(() => reject(new Error('hung')), 3000).unref();
	})]);
}

for (const raw of [false, true]) {
	test(`a precompressed response the browser already inflated is used as it is (raw=${raw})`, async () => {
		const { preloader, requested } = load({
			'game.wasm.gz': [Uint8Array.of(5, 6, 7), { 'Content-Encoding': 'gzip' }],
		});
		const result = await settle(preloader.loadPromise('game.wasm', 3, raw, '.gz'));
		const buffer = raw ? await result.arrayBuffer() : result;
		assert.deepEqual([...new Uint8Array(buffer)], [5, 6, 7]);
		assert.deepEqual(requested, ['game.wasm.gz']);
	});
}

test('a buffered load falls back to the plain file when the precompressed body does not inflate', async () => {
	const { preloader, requested } = load({
		'game.pck.gz': Uint8Array.of(1, 2, 3, 4),
		'game.pck': Uint8Array.of(5, 6, 7),
	});
	const result = await settle(preloader.loadPromise('game.pck', 3, false, '.gz'));
	assert.deepEqual([...new Uint8Array(result)], [5, 6, 7]);
	assert.deepEqual(requested, ['game.pck.gz', 'game.pck']);
});

test('a streamed load reports a precompressed body that does not inflate instead of hanging', async () => {
	const { preloader } = load({ 'game.wasm.gz': Uint8Array.of(1, 2, 3, 4) });
	const response = await settle(preloader.loadPromise('game.wasm', 3, true, '.gz'));
	await assert.rejects(settle(response.arrayBuffer()), (error) => error.message !== 'hung');
});

test('a valid precompressed response is inflated and no plain file is requested', async () => {
	const { preloader, requested } = load({ 'game.wasm.gz': gzipSync(Uint8Array.of(5, 6, 7)) });
	const result = await preloader.loadPromise('game.wasm', 3, false, '.gz');
	assert.deepEqual([...new Uint8Array(result)], [5, 6, 7]);
	assert.deepEqual(requested, ['game.wasm.gz']);
});

for (const raw of [false, true]) {
	for (const extraHeaders of [{}, { 'Content-Encoding': 'gzip' }]) {
		test(`a precompressed text/html fallback loads the plain file (raw=${raw}, encoded=${!!extraHeaders['Content-Encoding']})`, async () => {
			const { preloader, requested } = load({
				'game.wasm.gz': ['<!doctype html><html></html>', { 'Content-Type': 'text/html; charset=utf-8', ...extraHeaders }],
				'game.wasm': Uint8Array.of(0, 97, 115, 109),
			});
			const result = await settle(preloader.loadPromise('game.wasm', 4, raw, '.gz'));
			const buffer = raw ? await result.arrayBuffer() : result;
			assert.deepEqual([...new Uint8Array(buffer)], [0, 97, 115, 109]);
			assert.deepEqual(requested, ['game.wasm.gz', 'game.wasm']);
		});
	}
}

test('loadPromise reports inflated byte counts to an optional onBytes callback', async () => {
	const { preloader } = load({
		'a.wasm.gz': gzipSync(Uint8Array.of(1, 2, 3, 4)),
		'b.dat.gz': [Uint8Array.of(5, 6), { 'Content-Encoding': 'gzip' }],
	});
	let total = 0;
	const onBytes = (n) => {
		total += n;
	};
	const a = await settle(preloader.loadPromise('a.wasm', 0, true, '.gz', onBytes));
	assert.deepEqual([...new Uint8Array(await a.arrayBuffer())], [1, 2, 3, 4]);
	const b = await settle(preloader.loadPromise('b.dat', 0, true, '.gz', onBytes));
	assert.deepEqual([...new Uint8Array(await b.arrayBuffer())], [5, 6]);
	assert.equal(total, 6);
});
