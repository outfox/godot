import assert from 'node:assert/strict';
import { test } from 'node:test';
import { baselineName, findXpasses } from './shader_corpus/validate_spirv_dump.mjs';

test('baselineName maps GODOT_DUMP_SPIRV filenames to expected_failures keys', () => {
	assert.equal(baselineName('TonemapShaderRD_1.deadbeef.Fragment.spv'), 'TonemapShaderRD:1.frag.spv');
	assert.equal(baselineName('FsrUpscaleShaderRD_0.0123abcd.Compute.spv'), 'FsrUpscaleShaderRD:0.comp.spv');
	assert.equal(
		baselineName('SceneForwardMobileShaderRD_12.abcdef01.Vertex.spv'),
		'SceneForwardMobileShaderRD:12.vert.spv',
	);
	assert.equal(baselineName('unrecognized_name.spv'), 'unrecognized_name.spv');
});

test('findXpasses reports XPASS only when every version sharing a baseline key converts', () => {
	const expected = new Set(['TonemapShaderRD:1.frag.spv', 'FsrUpscaleShaderRD:0.comp.spv']);
	const outcomes = new Map([
		['TonemapShaderRD:1.frag.spv', { fails: 0 }],
		['FsrUpscaleShaderRD:0.comp.spv', { fails: 1 }],
		['CopyShaderRD:0.frag.spv', { fails: 0 }],
	]);
	assert.deepEqual(findXpasses(outcomes, expected), ['TonemapShaderRD:1.frag.spv']);
});
