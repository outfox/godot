// Exports this project, serves it with an unpacked web template and runs it in headless Chrome with WebGPU.
// node run.mjs --editor <Godot editor> --template <directory with godot.js and godot.wasm>
// Set CHROME to the browser executable when it is not in the default location.
import { spawn, spawnSync } from 'node:child_process';
import { copyFileSync, mkdirSync, mkdtempSync, readFileSync, readdirSync, rmSync } from 'node:fs';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { parseArgs } from 'node:util';

const { values: args } = parseArgs({ options: { editor: { type: 'string' }, template: { type: 'string' } } });
if (!args.editor || !args.template) {
	console.error('Usage: node run.mjs --editor <Godot editor> --template <unpacked web template>');
	process.exit(2);
}
const here = import.meta.dirname;
const chromePath = process.env.CHROME || {
	win32: 'C:/Program Files/Google/Chrome/Application/chrome.exe',
	darwin: '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
}[process.platform] || 'google-chrome';
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// Export from a copy, so the editor's import cache stays out of the checkout.
const work = mkdtempSync(join(tmpdir(), 'web-readback-'));
const project = join(work, 'project');
const site = join(work, 'site');
mkdirSync(project);
mkdirSync(site);
for (const name of ['project.godot', 'main.tscn', 'readback.gd', 'export_presets.cfg']) {
	copyFileSync(join(here, name), join(project, name));
}
const exported = spawnSync(args.editor, ['--headless', '--path', project, '--export-pack', 'Web', join(site, 'readback.pck')], { stdio: 'ignore' });
if (exported.status !== 0) {
	console.error(`Export failed with status ${exported.status}`);
	process.exit(1);
}
for (const name of readdirSync(args.template).filter((n) => /^godot\..*(js|wasm)$/.test(n))) {
	copyFileSync(join(args.template, name), join(site, name));
}
copyFileSync(join(here, 'index.html'), join(site, 'index.html'));

const types = { '.html': 'text/html', '.js': 'text/javascript', '.wasm': 'application/wasm' };
const server = createServer((req, res) => {
	const name = new URL(req.url, 'http://localhost').pathname.slice(1) || 'index.html';
	try {
		const body = readFileSync(join(site, name.replace(/[\\/]/g, '')));
		// Threaded templates need cross-origin isolation for SharedArrayBuffer.
		res.writeHead(200, {
			'Content-Type': types[name.slice(name.lastIndexOf('.'))] || 'application/octet-stream',
			'Cross-Origin-Opener-Policy': 'same-origin',
			'Cross-Origin-Embedder-Policy': 'require-corp',
		}).end(body);
	} catch {
		res.writeHead(404).end();
	}
}).listen(0, '127.0.0.1');
await new Promise((resolve) => server.once('listening', resolve));

const debugPort = 9300 + Math.floor(Math.random() * 600);
const chrome = spawn(chromePath, ['--headless=new', '--enable-unsafe-webgpu', `--remote-debugging-port=${debugPort}`,
	`--user-data-dir=${join(work, 'chrome')}`, '--no-first-run', 'about:blank'], { stdio: 'ignore' }).on('error', () => {});
let page;
for (let i = 0; i < 100 && !page; i++) {
	await sleep(200);
	try {
		page = (await (await fetch(`http://127.0.0.1:${debugPort}/json`)).json()).find((t) => t.type === 'page');
	} catch {
		// Chrome is still starting.
	}
}
const cleanUp = async () => {
	chrome.kill();
	server.close();
	await sleep(500);
	rmSync(work, { recursive: true, force: true, maxRetries: 5 });
};
if (!page) {
	console.error(`Chrome at ${chromePath} exposed no page for remote debugging`);
	await cleanUp();
	process.exit(1);
}
const socket = new WebSocket(page.webSocketDebuggerUrl);
await new Promise((resolve) => socket.addEventListener('open', resolve));
let nextId = 0;
const pending = new Map();
socket.addEventListener('message', (event) => {
	const message = JSON.parse(event.data);
	pending.get(message.id)?.(message.result);
	pending.delete(message.id);
});
const send = (method, params) => new Promise((resolve) => {
	pending.set(++nextId, resolve);
	socket.send(JSON.stringify({ id: nextId, method, params }));
});
await send('Page.navigate', { url: `http://127.0.0.1:${server.address().port}/` });

let log = [];
for (const start = Date.now(); Date.now() - start < 120000 && !log.some((l) => /READBACK_TEST_|START_FAILED/.test(l));) {
	await sleep(500);
	log = (await send('Runtime.evaluate', { expression: 'window.godotLog || []', returnByValue: true })).result.value;
}
console.log(log.join('\n'));
socket.close();
await cleanUp();
process.exit(log.includes('READBACK_TEST_PASSED') ? 0 : 1);
