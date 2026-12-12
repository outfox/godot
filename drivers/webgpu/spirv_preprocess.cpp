/**************************************************************************/
/*  spirv_preprocess.cpp                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "spirv_preprocess.h"

#include "core/error/error_macros.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"

#include <spirv-tools/libspirv.h>
#include <spirv-tools/optimizer.hpp>
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp>

#include <cfloat>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <map>
#include <vector>

namespace spirv_preprocess {

static constexpr const char *MALFORMED_SPIRV = "Malformed SPIR-V module; leaving it unchanged.";

static inline uint32_t read_word(const uint8_t *p_data, uint32_t p_index) {
	uint32_t word;
	memcpy(&word, p_data + p_index * 4, 4); // Little-endian hosts only, like the rest of Godot.
	return word;
}

static inline void write_word(uint8_t *p_data, uint32_t p_index, uint32_t p_word) {
	memcpy(p_data + p_index * 4, &p_word, 4);
}

static inline void push_word(Vector<uint8_t> &r_out, uint32_t p_word) {
	const int64_t size = r_out.size();
	r_out.resize(size + 4);
	memcpy(r_out.ptrw() + size, &p_word, 4);
}

static void push_inst(Vector<uint8_t> &r_out, spv::Op p_op, std::initializer_list<uint32_t> p_operands) {
	push_word(r_out, (uint32_t(p_operands.size() + 1) << 16) | p_op);
	for (uint32_t operand : p_operands) {
		push_word(r_out, operand);
	}
}

static inline void append_bytes(Vector<uint8_t> &r_out, const uint8_t *p_src, int64_t p_offset, int64_t p_count) {
	const int64_t size = r_out.size();
	r_out.resize(size + p_count);
	memcpy(r_out.ptrw() + size, p_src + p_offset, p_count);
}

// Header, alignment and instruction word counts; every pass checks this before walking a module.
static bool is_well_formed(const Vector<uint8_t> &p_bytes) {
	if (p_bytes.size() < 20 || p_bytes.size() % 4 != 0 || read_word(p_bytes.ptr(), 0) != spv::MagicNumber) {
		return false;
	}
	const uint32_t total = uint32_t(p_bytes.size() / 4);
	for (uint32_t pos = 5; pos < total;) {
		const uint32_t count = read_word(p_bytes.ptr(), pos) >> 16;
		if (count == 0 || count > total - pos) {
			return false;
		}
		pos += count;
	}
	return true;
}

// Iterates the instructions of a module that passed is_well_formed.
struct SpirvView {
	const uint8_t *data;
	uint32_t word_count;

	explicit SpirvView(const Vector<uint8_t> &p_bytes) :
			data(p_bytes.ptr()), word_count(uint32_t(p_bytes.size() / 4)) {}
	uint32_t word(uint32_t p_index) const { return read_word(data, p_index); }

	struct Inst {
		const SpirvView *view;
		uint32_t pos;
		uint32_t count() const { return view->word(pos) >> 16; }
		uint16_t op() const { return view->word(pos) & 0xffff; }
		// Operand words, 0 past the end of the instruction.
		uint32_t operator[](uint32_t p_index) const { return p_index < count() ? view->word(pos + p_index) : 0; }
	};
	struct Iterator {
		Inst inst;
		Inst operator*() const { return inst; }
		Iterator &operator++() {
			inst.pos += inst.count();
			return *this;
		}
		bool operator!=(const Iterator &p_other) const { return inst.pos != p_other.inst.pos; }
	};
	Iterator begin() const { return { { this, 5 } }; }
	Iterator end() const { return { { this, word_count } }; }
};
using Inst = SpirvView::Inst;

static inline void append_inst(Vector<uint8_t> &r_out, const Inst &p_inst) {
	append_bytes(r_out, p_inst.view->data, p_inst.pos * 4, p_inst.count() * 4);
}

// Instructions that precede annotations; injected decorations go before the first other instruction.
static bool is_before_annotations(uint16_t p_op) {
	switch (p_op) {
		case spv::OpSourceContinued:
		case spv::OpSource:
		case spv::OpSourceExtension:
		case spv::OpName:
		case spv::OpMemberName:
		case spv::OpString:
		case spv::OpExtension:
		case spv::OpExtInstImport:
		case spv::OpMemoryModel:
		case spv::OpEntryPoint:
		case spv::OpExecutionMode:
		case spv::OpCapability:
		case spv::OpModuleProcessed:
		case spv::OpExecutionModeId:
			return true;
		default:
			return false;
	}
}

// Rewrites one opcode to another with the same operand layout.
static Vector<uint8_t> replace_opcode(const Vector<uint8_t> &p_bytes, spv::Op p_from, spv::Op p_to) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	Vector<uint8_t> out = p_bytes; // Copied on the first write.
	for (const Inst inst : SpirvView(p_bytes)) {
		if (inst.op() == p_from) {
			write_word(out.ptrw(), inst.pos, (inst.count() << 16) | p_to);
		}
	}
	return out;
}

// Copies the module without the instructions p_strip selects, or returns it unchanged when none match.
template <typename F>
static Vector<uint8_t> strip_instructions(const Vector<uint8_t> &p_bytes, F p_strip) {
	Vector<uint8_t> out;
	bool stripped = false;
	for (const Inst inst : SpirvView(p_bytes)) {
		if (p_strip(inst)) {
			if (!stripped) {
				append_bytes(out, p_bytes.ptr(), 0, inst.pos * 4);
				stripped = true;
			}
		} else if (stripped) {
			append_inst(out, inst);
		}
	}
	return stripped ? out : p_bytes;
}

Vector<uint8_t> run_pipeline(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), Vector<uint8_t>(), "Malformed SPIR-V module; skipping the WebGPU preprocessing pipeline.");
	// Flattening first lets the split treat arrays of combined samplers as plain combined samplers.
	using Pass = Vector<uint8_t> (*)(const Vector<uint8_t> &);
	static const Pass passes[] = {
		freeze_and_inline, rewrite_terminate_invocation, rewrite_float_classification,
		flatten_binding_arrays, split_combined_samplers, convert_push_constants_to_storage_buffers,
		promote_function_variables, fix_depth2_images,
		negate_position_y, strip_restrict_decoration, strip_memory_barrier, fix_nonfinite_literals,
		normalize_storage_buffer_access, infer_readonly_storage
	};
	Vector<uint8_t> code = p_bytes;
	for (const Pass pass : passes) {
		code = pass(code);
		if (code.is_empty()) {
			return code;
		}
	}
	return code;
}

bool requires_specialization_freeze(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), false, MALFORMED_SPIRV);
	HashSet<uint32_t> spec_ids;
	for (const Inst inst : SpirvView(p_bytes)) {
		if (inst.op() == spv::OpSpecConstant || inst.op() == spv::OpSpecConstantOp) {
			spec_ids.insert(inst[2]);
		}
		if (inst.op() == spv::OpSpecConstantComposite ||
				(inst.op() == spv::OpSpecConstantOp && (inst[3] == spv::OpCompositeInsert || inst[3] == spv::OpVectorShuffle || inst[3] == spv::OpSelect)) ||
				(inst.op() == spv::OpTypeArray && spec_ids.has(inst[3]))) {
			return true;
		}
	}
	return false;
}

Vector<uint8_t> freeze_and_inline(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	spvtools::Optimizer optimizer(SPV_ENV_UNIVERSAL_1_6);
	optimizer.SetMessageConsumer([](spv_message_level_t p_level, const char *, const spv_position_t &, const char *p_message) {
		if (p_level <= SPV_MSG_ERROR) {
			ERR_PRINT(p_message);
		}
	});
	// The driver patches specialization values into the defaults first. Merged returns let helpers inline.
	// DXC miscompiles row-major matrices in struct inout arguments; inline before Tint emits those calls.
	// Preserve scalar SpecIds as WGSL overrides; only unsupported composite operations need freezing.
	if (requires_specialization_freeze(p_bytes)) {
		optimizer.RegisterPass(spvtools::CreateFreezeSpecConstantValuePass());
	}
	optimizer.RegisterPass(spvtools::CreateFoldSpecConstantOpAndCompositePass())
			.RegisterPass(spvtools::CreateMergeReturnPass())
			.RegisterPass(spvtools::CreateInlineExhaustivePass())
			.RegisterPass(spvtools::CreateDeadBranchElimPass())
			.RegisterPass(spvtools::CreateCFGCleanupPass())
			.RegisterPass(spvtools::CreateEliminateDeadFunctionsPass());
	std::vector<uint32_t> words;
	const bool optimized = optimizer.Run(reinterpret_cast<const uint32_t *>(p_bytes.ptr()), p_bytes.size() / 4, &words);
	ERR_FAIL_COND_V_MSG(!optimized, Vector<uint8_t>(), "SPIRV-Tools could not freeze specialization constants or inline shader calls.");
	Vector<uint8_t> out;
	out.resize(words.size() * 4);
	memcpy(out.ptrw(), words.data(), out.size());
	return out;
}

Vector<uint8_t> promote_function_variables(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	spvtools::Optimizer optimizer(SPV_ENV_UNIVERSAL_1_6);
	optimizer.SetMessageConsumer([](spv_message_level_t p_level, const char *, const spv_position_t &, const char *p_message) {
		if (p_level <= SPV_MSG_ERROR) {
			ERR_PRINT(p_message);
		}
	});
	// SSA rewrite and access-chain conversion are left out: Tint turns their phis and matrix inserts into variables.
	optimizer.RegisterPass(spvtools::CreateLocalSingleBlockLoadStoreElimPass())
			.RegisterPass(spvtools::CreateLocalSingleStoreElimPass())
			.RegisterPass(spvtools::CreateAggressiveDCEPass(true))
			.RegisterPass(spvtools::CreateScalarReplacementPass(0))
			.RegisterPass(spvtools::CreateLocalSingleBlockLoadStoreElimPass())
			.RegisterPass(spvtools::CreateLocalSingleStoreElimPass())
			.RegisterPass(spvtools::CreateAggressiveDCEPass(true));
	// Unused resources and specialization constants stay: layouts and pipelines still name them.
	spvtools::OptimizerOptions options;
	options.set_preserve_bindings(true);
	options.set_preserve_spec_constants(true);
	std::vector<uint32_t> words;
	const bool optimized = optimizer.Run(reinterpret_cast<const uint32_t *>(p_bytes.ptr()), p_bytes.size() / 4, &words, options);
	// Without promotion only Safari's variable limit can still reject the shader; other browsers keep it.
	ERR_FAIL_COND_V_MSG(!optimized, p_bytes, "SPIRV-Tools could not promote function variables.");
	Vector<uint8_t> out;
	out.resize(words.size() * 4);
	memcpy(out.ptrw(), words.data(), out.size());
	return out;
}

Vector<uint8_t> rewrite_terminate_invocation(const Vector<uint8_t> &p_bytes) {
	return replace_opcode(p_bytes, spv::OpTerminateInvocation, spv::OpKill);
}

Vector<uint8_t> rewrite_float_classification(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	HashMap<uint32_t, uint32_t> float_widths, vector_elements, vector_lengths, value_types;
	bool needed = false;
	uint32_t uint_type = 0;
	for (const Inst inst : SpirvView(p_bytes)) {
		if (inst.op() == spv::OpTypeFloat) {
			float_widths[inst[1]] = inst[2];
		} else if (inst.op() == spv::OpTypeVector) {
			vector_elements[inst[1]] = inst[2];
			vector_lengths[inst[1]] = inst[3];
		} else if (inst.op() == spv::OpTypeInt && inst[2] == 32 && inst[3] == 0) {
			uint_type = inst[1];
		}
		needed |= inst.op() == spv::OpIsNan || inst.op() == spv::OpIsInf;
	}
	if (!needed) {
		return p_bytes;
	}
	for (const Inst inst : SpirvView(p_bytes)) {
		if (inst.count() >= 3 && (float_widths.has(inst[1]) || vector_elements.has(inst[1]))) {
			value_types[inst[2]] = inst[1];
		}
	}
	uint32_t next_id = read_word(p_bytes.ptr(), 3);
	Vector<uint8_t> declarations;
	if (!uint_type) {
		uint_type = next_id++;
		push_inst(declarations, spv::OpTypeInt, { uint_type, 32, 0 });
	}
	const uint32_t abs_mask = next_id++, infinity = next_id++;
	push_inst(declarations, spv::OpConstant, { uint_type, abs_mask, 0x7fffffffu });
	push_inst(declarations, spv::OpConstant, { uint_type, infinity, 0x7f800000u });
	HashMap<uint32_t, uint32_t> uint_vectors, masks, infinities;
	uint_vectors[1] = uint_type;
	masks[1] = abs_mask;
	infinities[1] = infinity;
	for (const KeyValue<uint32_t, uint32_t> &element : vector_elements) {
		if (element.value == uint_type) {
			uint_vectors[vector_lengths[element.key]] = element.key;
		}
	}
	Vector<uint8_t> body;
	bool in_function = false;
	for (const Inst inst : SpirvView(p_bytes)) {
		in_function |= inst.op() == spv::OpFunction;
		if (!in_function) {
			continue;
		}
		if (inst.op() != spv::OpIsNan && inst.op() != spv::OpIsInf) {
			append_inst(body, inst);
			continue;
		}
		const uint32_t type = value_types[inst[3]];
		const uint32_t count = vector_lengths.has(type) ? vector_lengths[type] : 1;
		const uint32_t scalar = vector_elements.has(type) ? vector_elements[type] : type;
		ERR_FAIL_COND_V_MSG(float_widths[scalar] != 32, Vector<uint8_t>(), "WebGPU float classification requires 32-bit floats.");
		if (!uint_vectors.has(count)) {
			uint_vectors[count] = next_id++;
			push_inst(declarations, spv::OpTypeVector, { uint_vectors[count], uint_type, count });
		}
		if (!masks.has(count)) {
			for (uint32_t constant : { abs_mask, infinity }) {
				const uint32_t id = next_id++;
				(constant == abs_mask ? masks : infinities)[count] = id;
				push_word(declarations, ((count + 3) << 16) | spv::OpConstantComposite);
				push_word(declarations, uint_vectors[count]);
				push_word(declarations, id);
				for (uint32_t component = 0; component < count; component++) {
					push_word(declarations, constant);
				}
			}
		}
		const uint32_t bits = next_id++, magnitude = next_id++;
		push_inst(body, spv::OpBitcast, { uint_vectors[count], bits, inst[3] });
		push_inst(body, spv::OpBitwiseAnd, { uint_vectors[count], magnitude, bits, masks[count] });
		push_inst(body, inst.op() == spv::OpIsNan ? spv::OpUGreaterThan : spv::OpIEqual, { inst[1], inst[2], magnitude, infinities[count] });
	}
	Vector<uint8_t> out;
	append_bytes(out, p_bytes.ptr(), 0, 20);
	write_word(out.ptrw(), 3, next_id);
	for (const Inst inst : SpirvView(p_bytes)) {
		if (inst.op() == spv::OpFunction) {
			break;
		}
		append_inst(out, inst);
	}
	append_bytes(out, declarations.ptr(), 0, declarations.size());
	append_bytes(out, body.ptr(), 0, body.size());
	return out;
}

Vector<uint8_t> remap_bindings(const Vector<uint8_t> &p_bytes, const BindingMap &p_bindings) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	HashMap<uint32_t, uint32_t> sets;
	for (const Inst inst : SpirvView(p_bytes)) {
		if (inst.op() == spv::OpDecorate && inst[2] == spv::DecorationDescriptorSet) {
			sets[inst[1]] = inst[3];
		}
	}
	Vector<uint8_t> out = p_bytes;
	for (const Inst inst : SpirvView(p_bytes)) {
		if (inst.op() == spv::OpDecorate && inst.count() >= 4 && inst[2] == spv::DecorationBinding && sets.has(inst[1])) {
			const uint32_t *binding = p_bindings.getptr((uint64_t(sets[inst[1]]) << 32) | inst[3]);
			if (binding) {
				write_word(out.ptrw(), inst.pos + 3, *binding);
			}
		}
	}
	return out;
}

Vector<uint8_t> flatten_binding_arrays(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	HashSet<uint32_t> handles;
	HashMap<uint32_t, uint32_t> constants, lengths, pointees, variables, sets, bindings;
	for (const Inst inst : SpirvView(p_bytes)) {
		switch (inst.op()) {
			case spv::OpTypeImage:
			case spv::OpTypeSampler:
			case spv::OpTypeSampledImage:
				handles.insert(inst[1]);
				break;
			case spv::OpConstant:
				constants[inst[2]] = inst[3];
				break;
			case spv::OpTypeArray:
				if (handles.has(inst[2])) {
					lengths[inst[1]] = constants[inst[3]];
				}
				break;
			case spv::OpTypeRuntimeArray:
				ERR_FAIL_COND_V_MSG(handles.has(inst[2]), Vector<uint8_t>(), "WebGPU requires fixed-size texture and sampler arrays.");
				break;
			case spv::OpTypePointer:
				pointees[inst[1]] = inst[3];
				break;
			case spv::OpVariable:
				variables[inst[2]] = inst[1];
				break;
			case spv::OpDecorate:
				if (inst[2] == spv::DecorationDescriptorSet) {
					sets[inst[1]] = inst[3];
				} else if (inst[2] == spv::DecorationBinding) {
					bindings[inst[1]] = inst[3];
				}
				break;
			default:
				break;
		}
	}
	if (lengths.is_empty()) {
		return p_bytes;
	}
	// Reserve consecutive bindings before SPIRV-Tools expands each descriptor array.
	// This is idempotent when the driver already reserved space using both stages' reflection.
	std::map<uint32_t, std::map<uint32_t, uint32_t>> ranges;
	for (const KeyValue<uint32_t, uint32_t> &binding : bindings) {
		if (!sets.has(binding.key) || !variables.has(binding.key)) {
			continue;
		}
		const uint32_t *length = lengths.getptr(pointees[variables[binding.key]]);
		ranges[sets[binding.key]][binding.value] = length ? *length : 1;
	}
	BindingMap mapping;
	for (const auto &set : ranges) {
		uint32_t next = 0;
		for (const auto &binding : set.second) {
			next = std::max(next, binding.first);
			mapping[(uint64_t(set.first) << 32) | binding.first] = next;
			next += binding.second;
			ERR_FAIL_COND_V_MSG(next * 2 >= PUSH_CONSTANT_BINDING, Vector<uint8_t>(), "WebGPU descriptor arrays exceed the binding range.");
		}
	}
	Vector<uint8_t> input = remap_bindings(p_bytes, mapping);
	spvtools::Optimizer optimizer(SPV_ENV_UNIVERSAL_1_6);
	optimizer.SetMessageConsumer([](spv_message_level_t p_level, const char *, const spv_position_t &, const char *p_message) {
		if (p_level <= SPV_MSG_ERROR) {
			ERR_PRINT(p_message);
		}
	});
	optimizer.RegisterPass(spvtools::CreateReplaceDescArrayAccessUsingVarIndexPass())
			.RegisterPass(spvtools::CreateAggressiveDCEPass())
			.RegisterPass(spvtools::CreateDescriptorArrayScalarReplacementPass())
			.RegisterPass(spvtools::CreateCFGCleanupPass());
	std::vector<uint32_t> words;
	const bool optimized = optimizer.Run(reinterpret_cast<const uint32_t *>(input.ptr()), input.size() / 4, &words);
	ERR_FAIL_COND_V_MSG(!optimized, Vector<uint8_t>(), "SPIRV-Tools could not lower descriptor arrays to individual bindings.");
	Vector<uint8_t> out;
	out.resize(words.size() * 4);
	memcpy(out.ptrw(), words.data(), out.size());
	// Scalar replacement leaves unused handle-array types, which Tint still rejects.
	HashSet<uint32_t> removed_types;
	for (const KeyValue<uint32_t, uint32_t> &length : lengths) {
		removed_types.insert(length.key);
	}
	for (const KeyValue<uint32_t, uint32_t> &pointee : pointees) {
		if (lengths.has(pointee.value)) {
			removed_types.insert(pointee.key);
		}
	}
	return strip_instructions(out, [&](const Inst &inst) {
		return ((inst.op() == spv::OpTypeArray || inst.op() == spv::OpTypePointer) && removed_types.has(inst[1])) ||
				((inst.op() == spv::OpName || inst.op() == spv::OpDecorate) && removed_types.has(inst[1]));
	});
}

Vector<uint8_t> split_combined_samplers(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	const SpirvView code(p_bytes);

	struct Split {
		uint32_t var;
		uint32_t image_type;
		uint32_t sampled_image_type;
		uint32_t set;
		uint32_t binding;
		bool multisampled;
		uint32_t image_ptr_type = 0;
		uint32_t sampler_var = 0;
	};
	HashSet<uint32_t> multisampled_images;
	HashMap<uint32_t, uint32_t> sampled_image_types; // Sampled image type -> image type.
	HashMap<uint32_t, uint32_t> uniform_constant_ptrs; // Pointer type -> pointee.
	Vector<uint32_t> uniform_constant_vars;
	HashMap<uint32_t, uint32_t> var_types;
	HashMap<uint32_t, uint32_t> sets;
	HashMap<uint32_t, uint32_t> bindings;
	HashSet<uint32_t> call_arguments;
	uint32_t sampler_type = 0;
	for (const Inst inst : code) {
		switch (inst.op()) {
			case spv::OpTypeImage:
				if (inst[6] == 1) {
					multisampled_images.insert(inst[1]);
				}
				break;
			case spv::OpTypeSampledImage:
				sampled_image_types.insert(inst[1], inst[2]);
				break;
			case spv::OpTypeSampler:
				sampler_type = inst[1];
				break;
			case spv::OpTypePointer:
				if (inst[2] == spv::StorageClassUniformConstant) {
					uniform_constant_ptrs.insert(inst[1], inst[3]);
				}
				break;
			case spv::OpVariable:
				if (inst[3] == spv::StorageClassUniformConstant) {
					uniform_constant_vars.push_back(inst[2]);
					var_types.insert(inst[2], inst[1]);
				}
				break;
			case spv::OpDecorate:
				if (inst.count() >= 4 && inst[2] == spv::DecorationDescriptorSet) {
					sets.insert(inst[1], inst[3]);
				} else if (inst.count() >= 4 && inst[2] == spv::DecorationBinding) {
					ERR_FAIL_COND_V_MSG(inst[3] >= PUSH_CONSTANT_BINDING / 2, Vector<uint8_t>(), "Binding too high to double below the WebGPU push-constant binding.");
					bindings.insert(inst[1], inst[3]);
				}
				break;
			case spv::OpFunctionCall:
				for (uint32_t i = 4; i < inst.count(); i++) {
					call_arguments.insert(inst[i]);
				}
				break;
			default:
				break;
		}
	}

	uint32_t next_id = code.word(3);
	Vector<Split> splits;
	HashMap<uint32_t, int> split_of_var;
	HashMap<uint32_t, uint32_t> image_ptr_types; // Image type -> new UniformConstant pointer.
	bool needs_sampler = false;
	for (uint32_t var : uniform_constant_vars) {
		const uint32_t *pointee = uniform_constant_ptrs.getptr(var_types[var]);
		const uint32_t *image = pointee ? sampled_image_types.getptr(*pointee) : nullptr;
		if (!image || !sets.has(var) || !bindings.has(var)) {
			continue;
		}
		ERR_FAIL_COND_V_MSG(call_arguments.has(var), Vector<uint8_t>(), "A combined image sampler is passed to a function that was not inlined.");
		Split split = { var, *image, *pointee, sets[var], bindings[var], multisampled_images.has(*image) };
		needs_sampler = needs_sampler || !split.multisampled;
		split_of_var.insert(var, int(splits.size()));
		splits.push_back(split);
	}
	const bool new_sampler_type = needs_sampler && sampler_type == 0;
	if (new_sampler_type) {
		sampler_type = next_id++;
	}
	const uint32_t sampler_ptr_type = needs_sampler ? next_id++ : 0;
	for (Split &split : splits) {
		if (!image_ptr_types.has(split.image_type)) {
			image_ptr_types.insert(split.image_type, next_id++);
		}
		split.image_ptr_type = image_ptr_types[split.image_type];
		if (!split.multisampled) {
			split.sampler_var = next_id++;
		}
	}

	// Combined-sampler loads -> split index, for OpImage on multisampled loads.
	HashMap<uint32_t, int> split_of_load;
	struct SampledLoad {
		uint32_t block;
		uint32_t image;
		uint32_t sampler;
		uint32_t type;
	};
	HashMap<uint32_t, SampledLoad> sampled_loads;
	uint32_t block = 0;
	Vector<uint8_t> out;
	append_bytes(out, code.data, 0, 20);
	bool decorations_injected = false;
	bool variables_injected = false;
	for (const Inst inst : code) {
		const uint16_t op = inst.op();
		if (!decorations_injected && !is_before_annotations(op)) {
			decorations_injected = true;
			for (const Split &split : splits) {
				if (split.sampler_var) {
					push_inst(out, spv::OpDecorate, { split.sampler_var, spv::DecorationDescriptorSet, split.set });
					push_inst(out, spv::OpDecorate, { split.sampler_var, spv::DecorationBinding, split.binding * 2 });
				}
			}
		}
		if (op == spv::OpFunction && !variables_injected) {
			variables_injected = true;
			if (new_sampler_type) {
				push_inst(out, spv::OpTypeSampler, { sampler_type });
			}
			if (sampler_ptr_type) {
				push_inst(out, spv::OpTypePointer, { sampler_ptr_type, spv::StorageClassUniformConstant, sampler_type });
			}
			for (const Split &split : splits) {
				if (split.sampler_var) {
					push_inst(out, spv::OpVariable, { sampler_ptr_type, split.sampler_var, spv::StorageClassUniformConstant });
				}
			}
		}

		if (op == spv::OpLabel) {
			block = inst[1];
		}
		const int *split_index = nullptr;
		switch (op) {
			case spv::OpEntryPoint: {
				// SPIR-V 1.4+ interfaces list every global: add the sampler next to its image.
				push_word(out, 0); // Patched below.
				const int64_t start = out.size() / 4 - 1;
				uint32_t i = 1;
				for (; i < inst.count(); i++) {
					push_word(out, inst[i]);
					if (i >= 3 && (inst[i] >> 24) == 0) {
						break; // Last word of the name.
					}
				}
				for (i++; i < inst.count(); i++) {
					push_word(out, inst[i]);
					split_index = split_of_var.getptr(inst[i]);
					if (split_index && splits[*split_index].sampler_var) {
						push_word(out, splits[*split_index].sampler_var);
					}
				}
				write_word(out.ptrw(), uint32_t(start), (uint32_t(out.size() / 4 - start) << 16) | spv::OpEntryPoint);
				continue;
			}
			case spv::OpDecorate:
				if (inst.count() >= 4 && inst[2] == spv::DecorationBinding) {
					split_index = split_of_var.getptr(inst[1]);
					const bool image_of_split = split_index && splits[*split_index].sampler_var;
					push_inst(out, spv::OpDecorate, { inst[1], spv::DecorationBinding, inst[3] * 2 + (image_of_split ? 1 : 0) });
					continue;
				}
				if (inst[2] == spv::DecorationNonWritable && split_of_var.has(inst[1])) {
					continue;
				}
				break;
			case spv::OpVariable:
				split_index = split_of_var.getptr(inst[2]);
				if (split_index) {
					// A pointer to the image, so Tint does not split it again into bindings the layout lacks.
					push_inst(out, spv::OpVariable, { splits[*split_index].image_ptr_type, inst[2], inst[3] });
					continue;
				}
				break;
			case spv::OpLoad:
				split_index = split_of_var.getptr(inst[3]);
				if (split_index) {
					const Split &split = splits[*split_index];
					if (split.multisampled) {
						push_inst(out, spv::OpLoad, { split.image_type, inst[2], split.var });
					} else {
						const uint32_t image = next_id++;
						const uint32_t sampler = next_id++;
						push_inst(out, spv::OpLoad, { split.image_type, image, split.var });
						push_inst(out, spv::OpLoad, { sampler_type, sampler, split.sampler_var });
						push_inst(out, spv::OpSampledImage, { split.sampled_image_type, inst[2], image, sampler });
						sampled_loads.insert(inst[2], { block, image, sampler, split.sampled_image_type });
					}
					split_of_load.insert(inst[2], *split_index);
					continue;
				}
				break;
			case spv::OpImage:
				split_index = split_of_load.getptr(inst[3]);
				if (split_index && splits[*split_index].multisampled) {
					// The load already produced the image.
					push_inst(out, spv::OpCopyObject, { inst[1], inst[2], inst[3] });
					continue;
				}
				break;
			default:
				break;
		}
		// Combined OpLoad values may cross blocks; OpSampledImage values must be consumed in their own block.
		if ((op >= spv::OpImageSampleImplicitLod && op <= spv::OpImageDrefGather) || op == spv::OpImage || op == spv::OpImageQueryLod) {
			const SampledLoad *load = sampled_loads.getptr(inst[3]);
			if (load && load->block != block) {
				const uint32_t sampled = next_id++;
				push_inst(out, spv::OpSampledImage, { load->type, sampled, load->image, load->sampler });
				const int64_t start = out.size();
				append_inst(out, inst);
				write_word(out.ptrw() + start, 3, sampled);
				continue;
			}
		}
		append_inst(out, inst);
		// Image pointers must follow their image type and precede the variables using them.
		if (op == spv::OpTypeImage) {
			const uint32_t *image_ptr_type = image_ptr_types.getptr(inst[1]);
			if (image_ptr_type) {
				push_inst(out, spv::OpTypePointer, { *image_ptr_type, spv::StorageClassUniformConstant, inst[1] });
			}
		}
	}
	write_word(out.ptrw(), 3, next_id);
	return out;
}

Vector<uint8_t> convert_push_constants_to_storage_buffers(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	const SpirvView code(p_bytes);
	Vector<uint32_t> push_constants;
	for (const Inst inst : code) {
		if (inst.op() == spv::OpVariable && inst[3] == spv::StorageClassPushConstant) {
			push_constants.push_back(inst[2]);
		}
	}
	if (push_constants.is_empty()) {
		return p_bytes;
	}

	Vector<uint8_t> out;
	append_bytes(out, code.data, 0, 20);
	bool decorations_injected = false;
	for (const Inst inst : code) {
		const uint16_t op = inst.op();
		if (!decorations_injected && !is_before_annotations(op)) {
			decorations_injected = true;
			for (uint32_t var : push_constants) {
				push_inst(out, spv::OpDecorate, { var, spv::DecorationDescriptorSet, PUSH_CONSTANT_SET });
				push_inst(out, spv::OpDecorate, { var, spv::DecorationBinding, PUSH_CONSTANT_BINDING });
				push_inst(out, spv::OpDecorate, { var, spv::DecorationNonWritable });
			}
		}
		if (op == spv::OpDecorate && (inst[2] == spv::DecorationDescriptorSet || inst[2] == spv::DecorationBinding) &&
				push_constants.has(inst[1])) {
			continue;
		}
		// Pointer types also cover access-chain results into the push constants.
		if ((op == spv::OpTypePointer && inst[2] == spv::StorageClassPushConstant) ||
				(op == spv::OpVariable && inst[3] == spv::StorageClassPushConstant)) {
			const uint32_t storage_class_index = op == spv::OpTypePointer ? 2 : 3;
			const int64_t start = out.size();
			append_inst(out, inst);
			write_word(out.ptrw() + start, storage_class_index, spv::StorageClassStorageBuffer);
			continue;
		}
		append_inst(out, inst);
	}
	return out;
}

const char *unsupported_feature(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), nullptr, MALFORMED_SPIRV);
	for (const Inst inst : SpirvView(p_bytes)) {
		if (inst.op() == spv::OpImageTexelPointer) {
			return "image atomics";
		}
		// A declared storage image without a format fails even if this variant never accesses it.
		if (inst.op() == spv::OpTypeImage && inst.count() >= 9 && inst[7] == 2 && inst[8] == spv::ImageFormatUnknown && inst[3] != spv::DimSubpassData) {
			return "storage images without a format";
		}
		if (inst.op() != spv::OpCapability) {
			continue;
		}
		switch (inst[1]) {
			case spv::CapabilityFloat16:
			case spv::CapabilityInt16:
			case spv::CapabilityInt8:
			case spv::CapabilityStorageBuffer16BitAccess:
			case spv::CapabilityUniformAndStorageBuffer16BitAccess:
			case spv::CapabilityStoragePushConstant16:
			case spv::CapabilityStorageInputOutput16:
				return "8- or 16-bit types";
			default:
				break;
		}
	}
	return nullptr;
}

Vector<uint8_t> fix_depth2_images(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	Vector<uint8_t> out = p_bytes; // Copied on the first write.
	for (const Inst inst : SpirvView(p_bytes)) {
		if (inst.op() == spv::OpTypeImage && inst.count() >= 9 && inst[4] == 2) {
			write_word(out.ptrw(), inst.pos + 4, 1);
		}
	}
	return out;
}

Vector<uint8_t> negate_position_y(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	const SpirvView code(p_bytes);

	// gl_Position is either a decorated variable or a member of a decorated output block.
	uint32_t vertex_function = 0;
	uint32_t position_var = 0;
	uint32_t position_struct = 0;
	uint32_t position_member = 0;
	uint32_t output_var = 0;
	uint32_t float_type = 0;
	uint32_t int_type = 0;
	HashSet<uint32_t> int_types;
	HashMap<uint32_t, uint32_t> small_int_constants; // Value -> constant.
	HashMap<uint32_t, uint32_t> output_ptr_pointees;
	for (const Inst inst : code) {
		switch (inst.op()) {
			case spv::OpEntryPoint:
				if (inst[1] == spv::ExecutionModelVertex) {
					vertex_function = inst[2];
				}
				break;
			case spv::OpDecorate:
				if (inst[2] == spv::DecorationBuiltIn && inst[3] == spv::BuiltInPosition) {
					position_var = inst[1];
				}
				break;
			case spv::OpMemberDecorate:
				if (inst[3] == spv::DecorationBuiltIn && inst[4] == spv::BuiltInPosition) {
					position_struct = inst[1];
					position_member = inst[2];
				}
				break;
			case spv::OpTypeInt:
				int_types.insert(inst[1]);
				if (!int_type && inst[2] == 32) {
					int_type = inst[1];
				}
				break;
			case spv::OpTypeFloat:
				if (inst[2] == 32) {
					float_type = inst[1];
				}
				break;
			case spv::OpTypePointer:
				if (inst[2] == spv::StorageClassOutput) {
					output_ptr_pointees.insert(inst[1], inst[3]);
				}
				break;
			case spv::OpVariable:
				if (!output_var && !position_var && inst[3] == spv::StorageClassOutput) {
					const uint32_t *pointee = output_ptr_pointees.getptr(inst[1]);
					if (pointee && *pointee == position_struct) {
						output_var = inst[2];
					}
				}
				break;
			case spv::OpConstant:
				// Integer type check: 0.0f has the same bits as 0.
				if (inst[3] <= 4 && int_types.has(inst[1])) {
					small_int_constants.insert(inst[3], inst[2]);
				}
				break;
			default:
				break;
		}
	}
	if (position_var) {
		output_var = position_var;
	}
	if (!vertex_function || !output_var || !float_type) {
		return p_bytes;
	}

	uint32_t next_id = code.word(3);
	const bool new_int_type = !int_type;
	if (new_int_type) {
		int_type = next_id++;
	}
	const uint32_t ptr_float = next_id++;
	const bool member = !position_var;
	const uint32_t *existing_member = small_int_constants.getptr(position_member);
	const uint32_t member_constant = !member ? 0 : existing_member ? *existing_member
																   : next_id++;
	const uint32_t *existing_one = small_int_constants.getptr(1);
	const uint32_t one_constant = existing_one ? *existing_one : next_id++;

	Vector<uint8_t> out;
	append_bytes(out, code.data, 0, 20);
	bool types_injected = false;
	bool in_vertex_function = false;
	for (const Inst inst : code) {
		const uint16_t op = inst.op();
		if (op == spv::OpFunction) {
			if (!types_injected) {
				types_injected = true;
				if (new_int_type) {
					push_inst(out, spv::OpTypeInt, { int_type, 32, 0 });
				}
				push_inst(out, spv::OpTypePointer, { ptr_float, spv::StorageClassOutput, float_type });
				if (member && !existing_member) {
					push_inst(out, spv::OpConstant, { int_type, member_constant, position_member });
				}
				if (!existing_one) {
					push_inst(out, spv::OpConstant, { int_type, one_constant, 1 });
				}
			}
			in_vertex_function = inst[2] == vertex_function;
		} else if (op == spv::OpFunctionEnd) {
			in_vertex_function = false;
		} else if (in_vertex_function && (op == spv::OpReturn || op == spv::OpReturnValue)) {
			const uint32_t y = next_id++;
			const uint32_t loaded = next_id++;
			const uint32_t negated = next_id++;
			if (member) {
				push_inst(out, spv::OpAccessChain, { ptr_float, y, output_var, member_constant, one_constant });
			} else {
				push_inst(out, spv::OpAccessChain, { ptr_float, y, output_var, one_constant });
			}
			push_inst(out, spv::OpLoad, { float_type, loaded, y });
			push_inst(out, spv::OpFNegate, { float_type, negated, loaded });
			push_inst(out, spv::OpStore, { y, negated });
		}
		append_inst(out, inst);
	}
	write_word(out.ptrw(), 3, next_id);
	return out;
}

Vector<uint8_t> strip_restrict_decoration(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	return strip_instructions(p_bytes, [](const Inst &p_inst) {
		const uint32_t decoration = p_inst.op() == spv::OpDecorate ? p_inst[2] : p_inst.op() == spv::OpMemberDecorate ? p_inst[3]
																													  : UINT32_MAX;
		return decoration == spv::DecorationRestrict || decoration == spv::DecorationVolatile || decoration == spv::DecorationInputAttachmentIndex;
	});
}

Vector<uint8_t> strip_memory_barrier(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	return strip_instructions(p_bytes, [](const Inst &p_inst) { return p_inst.op() == spv::OpMemoryBarrier; });
}

Vector<uint8_t> fix_nonfinite_literals(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);

	struct VecType {
		uint32_t elem_type = 0;
		uint32_t count = 0;
	};
	struct IntType {
		uint32_t width = 0;
		bool is_signed = false;
	};
	struct ConstFloat {
		uint32_t count = 0;
		float v[4] = {};
	};
	struct ConstInt {
		uint32_t count = 0;
		uint32_t v[4] = {};
	};
	struct Replacement {
		uint32_t inst_pos = 0;
		uint32_t type_id = 0;
		uint32_t result_id = 0;
		uint32_t scalar_type_id = 0;
		ConstFloat value;
		uint32_t const_id = 0;
	};

	const SpirvView code(p_bytes);
	HashMap<uint32_t, uint32_t> float_widths;
	HashMap<uint32_t, VecType> f32_vec_types;
	HashMap<uint32_t, IntType> int_types;
	HashMap<uint32_t, VecType> i32_vec_types;
	HashSet<uint32_t> glsl_ext_imports;
	HashMap<uint32_t, ConstFloat> known;
	HashMap<uint32_t, ConstInt> known_ints;
	HashMap<uint32_t, bool> known_bools;
	HashMap<uint64_t, uint32_t> existing_f32_consts;
	Vector<Replacement> replacements;

	auto f32_lanes = [&](uint32_t p_type_id, uint32_t *r_scalar_type = nullptr) -> uint32_t {
		if (const uint32_t *width = float_widths.getptr(p_type_id)) {
			if (*width == 32) {
				if (r_scalar_type) {
					*r_scalar_type = p_type_id;
				}
				return 1;
			}
			return 0;
		}
		if (const VecType *vt = f32_vec_types.getptr(p_type_id)) {
			if (r_scalar_type) {
				*r_scalar_type = vt->elem_type;
			}
			return vt->count;
		}
		return 0;
	};

	auto i32_lanes = [&](uint32_t p_type_id) -> uint32_t {
		if (const IntType *it = int_types.getptr(p_type_id)) {
			return it->width == 32 ? 1 : 0;
		}
		if (const VecType *vt = i32_vec_types.getptr(p_type_id)) {
			return vt->count;
		}
		return 0;
	};

	auto clamp_f32 = [](float p_val) -> float {
		if (std::isnan(p_val)) {
			return 0.0f;
		}
		if (!std::isfinite(p_val)) {
			return std::signbit(p_val) ? -FLT_MAX : FLT_MAX;
		}
		return p_val;
	};

	auto safe_fdiv = [](float p_a, float p_b) -> float {
		if (p_b == 0.0f) {
			if (p_a == 0.0f || std::isnan(p_a)) {
				return std::numeric_limits<float>::quiet_NaN();
			}
			return (std::signbit(p_a) ^ std::signbit(p_b)) ? -std::numeric_limits<float>::infinity() : std::numeric_limits<float>::infinity();
		}
		return p_a / p_b;
	};

	auto record_eval = [&](const Inst &p_inst, uint32_t p_scalar_type, const ConstFloat &p_val, bool p_force_replace = false) {
		bool needs_replace = p_force_replace;
		for (uint32_t i = 0; i < p_val.count; i++) {
			if (!std::isfinite(p_val.v[i])) {
				needs_replace = true;
				break;
			}
		}
		if (!needs_replace) {
			known.insert(p_inst[2], p_val);
			return;
		}
		ConstFloat clamped = p_val;
		for (uint32_t i = 0; i < clamped.count; i++) {
			clamped.v[i] = clamp_f32(clamped.v[i]);
		}
		replacements.push_back({ p_inst.pos, p_inst[1], p_inst[2], p_scalar_type, clamped, 0 });
		known.insert(p_inst[2], clamped);
	};

	Vector<uint8_t> out = p_bytes; // Copied on the first write.
	for (const Inst inst : code) {
		switch (inst.op()) {
			case spv::OpExtInstImport:
				if (inst.count() >= 6 && memcmp(code.data + (inst.pos + 2) * 4, "GLSL.std.450", 13) == 0) {
					glsl_ext_imports.insert(inst[1]);
				}
				break;
			case spv::OpTypeFloat:
				float_widths.insert(inst[1], inst[2]);
				break;
			case spv::OpTypeVector: {
				const uint32_t *width = float_widths.getptr(inst[2]);
				if (width && *width == 32 && inst[3] >= 2 && inst[3] <= 4) {
					f32_vec_types.insert(inst[1], { inst[2], inst[3] });
				} else {
					const IntType *it = int_types.getptr(inst[2]);
					if (it && it->width == 32 && inst[3] >= 2 && inst[3] <= 4) {
						i32_vec_types.insert(inst[1], { inst[2], inst[3] });
					}
				}
			} break;
			case spv::OpTypeInt:
				int_types.insert(inst[1], { inst[2], inst[3] != 0 });
				break;
			case spv::OpConstantTrue:
				known_bools.insert(inst[2], true);
				break;
			case spv::OpConstantFalse:
				known_bools.insert(inst[2], false);
				break;
			case spv::OpConstant:
			case spv::OpSpecConstant: {
				if (inst.count() < 4) {
					break;
				}
				const uint32_t *width = float_widths.getptr(inst[1]);
				if (width && *width == 32) {
					float value;
					uint32_t bits = inst[3];
					memcpy(&value, &bits, 4);
					if (!std::isfinite(value)) {
						value = std::signbit(value) ? -FLT_MAX : FLT_MAX;
						memcpy(&bits, &value, 4);
						write_word(out.ptrw(), inst.pos + 3, bits);
					}
					if (inst.op() == spv::OpConstant) {
						known.insert(inst[2], { 1, { value } });
						existing_f32_consts.insert((uint64_t(inst[1]) << 32) | bits, inst[2]);
					}
				} else if (inst.op() == spv::OpConstant) {
					if (i32_lanes(inst[1]) == 1) {
						known_ints.insert(inst[2], { 1, { inst[3] } });
					}
				}
			} break;
			case spv::OpConstantNull: {
				if (const uint32_t lanes = f32_lanes(inst[1])) {
					known.insert(inst[2], { lanes, { 0.0f, 0.0f, 0.0f, 0.0f } });
				} else if (const uint32_t ilanes = i32_lanes(inst[1])) {
					known_ints.insert(inst[2], { ilanes, { 0, 0, 0, 0 } });
				}
			} break;
			case spv::OpConstantComposite: {
				if (const uint32_t lanes = f32_lanes(inst[1]); lanes >= 2 && inst.count() == 3 + lanes) {
					ConstFloat cf{ lanes, {} };
					bool all_known = true;
					for (uint32_t i = 0; i < lanes; i++) {
						const ConstFloat *elem = known.getptr(inst[3 + i]);
						if (!elem || elem->count != 1) {
							all_known = false;
							break;
						}
						cf.v[i] = elem->v[0];
					}
					if (all_known) {
						known.insert(inst[2], cf);
					}
				} else if (const uint32_t ilanes = i32_lanes(inst[1]); ilanes >= 2 && inst.count() == 3 + ilanes) {
					ConstInt ci{ ilanes, {} };
					bool all_known = true;
					for (uint32_t i = 0; i < ilanes; i++) {
						const ConstInt *elem = known_ints.getptr(inst[3 + i]);
						if (!elem || elem->count != 1) {
							all_known = false;
							break;
						}
						ci.v[i] = elem->v[0];
					}
					if (all_known) {
						known_ints.insert(inst[2], ci);
					}
				}
			} break;
			case spv::OpCopyObject: {
				if (const ConstFloat *src = known.getptr(inst[3])) {
					known.insert(inst[2], *src);
				} else if (const ConstInt *iv = known_ints.getptr(inst[3])) {
					known_ints.insert(inst[2], *iv);
				}
			} break;
			case spv::OpCompositeConstruct: {
				if (const uint32_t lanes = f32_lanes(inst[1]); lanes >= 2) {
					ConstFloat cf{ lanes, {} };
					uint32_t cursor = 0;
					bool all_known = true;
					for (uint32_t i = 3; i < inst.count(); i++) {
						const ConstFloat *src = known.getptr(inst[i]);
						if (!src || cursor + src->count > lanes) {
							all_known = false;
							break;
						}
						for (uint32_t j = 0; j < src->count; j++) {
							cf.v[cursor++] = src->v[j];
						}
					}
					if (all_known && cursor == lanes) {
						known.insert(inst[2], cf);
					}
				} else if (const uint32_t ilanes = i32_lanes(inst[1]); ilanes >= 2) {
					ConstInt ci{ ilanes, {} };
					uint32_t cursor = 0;
					bool all_known = true;
					for (uint32_t i = 3; i < inst.count(); i++) {
						const ConstInt *src = known_ints.getptr(inst[i]);
						if (!src || cursor + src->count > ilanes) {
							all_known = false;
							break;
						}
						for (uint32_t j = 0; j < src->count; j++) {
							ci.v[cursor++] = src->v[j];
						}
					}
					if (all_known && cursor == ilanes) {
						known_ints.insert(inst[2], ci);
					}
				}
			} break;
			case spv::OpCompositeExtract: {
				if (inst.count() == 5) {
					const uint32_t idx = inst[4];
					if (const ConstFloat *src = known.getptr(inst[3]); src && idx < src->count) {
						known.insert(inst[2], { 1, { src->v[idx] } });
					} else if (const ConstInt *isrc = known_ints.getptr(inst[3]); isrc && idx < isrc->count) {
						known_ints.insert(inst[2], { 1, { isrc->v[idx] } });
					}
				}
			} break;
			case spv::OpCompositeInsert: {
				if (inst.count() == 6) {
					const uint32_t idx = inst[5];
					const ConstFloat *obj = known.getptr(inst[3]);
					const ConstFloat *comp = known.getptr(inst[4]);
					if (obj && obj->count == 1 && comp && idx < comp->count) {
						ConstFloat cf = *comp;
						cf.v[idx] = obj->v[0];
						known.insert(inst[2], cf);
					} else {
						const ConstInt *iobj = known_ints.getptr(inst[3]);
						const ConstInt *icomp = known_ints.getptr(inst[4]);
						if (iobj && iobj->count == 1 && icomp && idx < icomp->count) {
							ConstInt ci = *icomp;
							ci.v[idx] = iobj->v[0];
							known_ints.insert(inst[2], ci);
						}
					}
				}
			} break;
			case spv::OpVectorShuffle: {
				if (const uint32_t lanes = f32_lanes(inst[1]); lanes >= 2 && inst.count() == 5 + lanes) {
					const ConstFloat *v1 = known.getptr(inst[3]);
					const ConstFloat *v2 = known.getptr(inst[4]);
					if (v1 && v2) {
						ConstFloat cf{ lanes, {} };
						bool ok = true;
						for (uint32_t i = 0; i < lanes; i++) {
							const uint32_t idx = inst[5 + i];
							if (idx < v1->count) {
								cf.v[i] = v1->v[idx];
							} else if (idx < v1->count + v2->count) {
								cf.v[i] = v2->v[idx - v1->count];
							} else {
								ok = false;
								break;
							}
						}
						if (ok) {
							known.insert(inst[2], cf);
						}
					}
				} else if (const uint32_t ilanes = i32_lanes(inst[1]); ilanes >= 2 && inst.count() == 5 + ilanes) {
					const ConstInt *v1 = known_ints.getptr(inst[3]);
					const ConstInt *v2 = known_ints.getptr(inst[4]);
					if (v1 && v2) {
						ConstInt ci{ ilanes, {} };
						bool ok = true;
						for (uint32_t i = 0; i < ilanes; i++) {
							const uint32_t idx = inst[5 + i];
							if (idx < v1->count) {
								ci.v[i] = v1->v[idx];
							} else if (idx < v1->count + v2->count) {
								ci.v[i] = v2->v[idx - v1->count];
							} else {
								ok = false;
								break;
							}
						}
						if (ok) {
							known_ints.insert(inst[2], ci);
						}
					}
				}
			} break;
			case spv::OpSelect: {
				if (const bool *cond = known_bools.getptr(inst[3])) {
					const uint32_t chosen = *cond ? inst[4] : inst[5];
					if (const ConstFloat *picked = known.getptr(chosen)) {
						known.insert(inst[2], *picked);
					} else if (const ConstInt *ipicked = known_ints.getptr(chosen)) {
						known_ints.insert(inst[2], *ipicked);
					}
				}
			} break;
			case spv::OpConvertSToF:
			case spv::OpConvertUToF: {
				const uint32_t lanes = f32_lanes(inst[1]);
				const ConstInt *iv = known_ints.getptr(inst[3]);
				if (lanes && iv && iv->count == lanes) {
					ConstFloat cf{ lanes, {} };
					for (uint32_t i = 0; i < lanes; i++) {
						cf.v[i] = inst.op() == spv::OpConvertSToF ? float(int32_t(iv->v[i])) : float(iv->v[i]);
					}
					known.insert(inst[2], cf);
				}
			} break;
			case spv::OpFNegate: {
				uint32_t scalar_type = 0;
				const uint32_t lanes = f32_lanes(inst[1], &scalar_type);
				const ConstFloat *a = known.getptr(inst[3]);
				if (lanes && a && a->count == lanes) {
					ConstFloat res{ lanes, {} };
					for (uint32_t i = 0; i < lanes; i++) {
						res.v[i] = -a->v[i];
					}
					record_eval(inst, scalar_type, res);
				}
			} break;
			case spv::OpFAdd:
			case spv::OpFSub:
			case spv::OpFMul:
			case spv::OpFDiv:
			case spv::OpFRem:
			case spv::OpFMod: {
				uint32_t scalar_type = 0;
				const uint32_t lanes = f32_lanes(inst[1], &scalar_type);
				const ConstFloat *a = known.getptr(inst[3]);
				const ConstFloat *b = known.getptr(inst[4]);
				if (lanes && a && b && a->count == lanes && b->count == lanes) {
					ConstFloat res{ lanes, {} };
					for (uint32_t i = 0; i < lanes; i++) {
						switch (inst.op()) {
							case spv::OpFAdd:
								res.v[i] = a->v[i] + b->v[i];
								break;
							case spv::OpFSub:
								res.v[i] = a->v[i] - b->v[i];
								break;
							case spv::OpFMul:
								res.v[i] = a->v[i] * b->v[i];
								break;
							case spv::OpFDiv:
								res.v[i] = safe_fdiv(a->v[i], b->v[i]);
								break;
							case spv::OpFRem:
								res.v[i] = b->v[i] == 0.0f ? std::numeric_limits<float>::quiet_NaN() : std::fmod(a->v[i], b->v[i]);
								break;
							case spv::OpFMod:
								res.v[i] = b->v[i] == 0.0f ? std::numeric_limits<float>::quiet_NaN() : (a->v[i] - b->v[i] * std::floor(a->v[i] / b->v[i]));
								break;
							default:
								break;
						}
					}
					record_eval(inst, scalar_type, res);
				}
			} break;
			case spv::OpVectorTimesScalar: {
				uint32_t scalar_type = 0;
				const uint32_t lanes = f32_lanes(inst[1], &scalar_type);
				const ConstFloat *vec = known.getptr(inst[3]);
				const ConstFloat *s = known.getptr(inst[4]);
				if (lanes >= 2 && vec && s && vec->count == lanes && s->count == 1) {
					ConstFloat res{ lanes, {} };
					for (uint32_t i = 0; i < lanes; i++) {
						res.v[i] = vec->v[i] * s->v[0];
					}
					record_eval(inst, scalar_type, res);
				}
			} break;
			case spv::OpDot: {
				uint32_t scalar_type = 0;
				const uint32_t lanes = f32_lanes(inst[1], &scalar_type);
				const ConstFloat *a = known.getptr(inst[3]);
				const ConstFloat *b = known.getptr(inst[4]);
				if (lanes == 1 && a && b && a->count == b->count && a->count >= 2) {
					float sum = 0.0f;
					for (uint32_t i = 0; i < a->count; i++) {
						sum += a->v[i] * b->v[i];
					}
					record_eval(inst, scalar_type, { 1, { sum } });
				}
			} break;
			case spv::OpExtInst: {
				if (inst.count() < 6 || !glsl_ext_imports.has(inst[3])) {
					break;
				}
				uint32_t scalar_type = 0;
				const uint32_t lanes = f32_lanes(inst[1], &scalar_type);
				if (!lanes) {
					break;
				}
				const uint32_t ext_op = inst[4];
				const ConstFloat *a = known.getptr(inst[5]);
				if (!a) {
					break;
				}
				if (ext_op == GLSLstd450Length && inst.count() == 6 && lanes == 1) {
					float sum = 0.0f;
					for (uint32_t i = 0; i < a->count; i++) {
						sum += a->v[i] * a->v[i];
					}
					record_eval(inst, scalar_type, { 1, { std::sqrt(sum) } });
					break;
				}
				if (ext_op == GLSLstd450Normalize && inst.count() == 6 && a->count == lanes) {
					float len_sq = 0.0f;
					for (uint32_t i = 0; i < lanes; i++) {
						len_sq += a->v[i] * a->v[i];
					}
					ConstFloat res{ lanes, {} };
					if (len_sq <= 0.0f || !std::isfinite(len_sq)) {
						record_eval(inst, scalar_type, res, true);
					} else {
						const float inv = safe_fdiv(1.0f, std::sqrt(len_sq));
						for (uint32_t i = 0; i < lanes; i++) {
							res.v[i] = a->v[i] * inv;
						}
						record_eval(inst, scalar_type, res);
					}
					break;
				}
				if (inst.count() == 6 && a->count == lanes) {
					ConstFloat res{ lanes, {} };
					bool handled = true;
					for (uint32_t i = 0; i < lanes; i++) {
						const float x = a->v[i];
						switch (ext_op) {
							case GLSLstd450FAbs:
								res.v[i] = std::fabs(x);
								break;
							case GLSLstd450FSign:
								res.v[i] = x > 0.0f ? 1.0f : (x < 0.0f ? -1.0f : 0.0f);
								break;
							case GLSLstd450Floor:
								res.v[i] = std::floor(x);
								break;
							case GLSLstd450Ceil:
								res.v[i] = std::ceil(x);
								break;
							case GLSLstd450Trunc:
								res.v[i] = std::trunc(x);
								break;
							case GLSLstd450Fract:
								res.v[i] = x - std::floor(x);
								break;
							case GLSLstd450Radians:
								res.v[i] = x * 0.017453292519943295f;
								break;
							case GLSLstd450Degrees:
								res.v[i] = x * 57.29577951308232f;
								break;
							case GLSLstd450Sin:
								res.v[i] = std::sin(x);
								break;
							case GLSLstd450Cos:
								res.v[i] = std::cos(x);
								break;
							case GLSLstd450Tan:
								res.v[i] = std::tan(x);
								break;
							case GLSLstd450Asin:
								res.v[i] = std::asin(x);
								break;
							case GLSLstd450Acos:
								res.v[i] = std::acos(x);
								break;
							case GLSLstd450Atan:
								res.v[i] = std::atan(x);
								break;
							case GLSLstd450Sinh:
								res.v[i] = std::sinh(x);
								break;
							case GLSLstd450Cosh:
								res.v[i] = std::cosh(x);
								break;
							case GLSLstd450Tanh:
								res.v[i] = std::tanh(x);
								break;
							case GLSLstd450Asinh:
								res.v[i] = std::asinh(x);
								break;
							case GLSLstd450Acosh:
								res.v[i] = std::acosh(x);
								break;
							case GLSLstd450Atanh:
								res.v[i] = std::atanh(x);
								break;
							case GLSLstd450Exp:
								res.v[i] = std::exp(x);
								break;
							case GLSLstd450Exp2:
								res.v[i] = std::exp2(x);
								break;
							case GLSLstd450Log:
								res.v[i] = x <= 0.0f ? (x == 0.0f ? -std::numeric_limits<float>::infinity() : std::numeric_limits<float>::quiet_NaN()) : std::log(x);
								break;
							case GLSLstd450Log2:
								res.v[i] = x <= 0.0f ? (x == 0.0f ? -std::numeric_limits<float>::infinity() : std::numeric_limits<float>::quiet_NaN()) : std::log2(x);
								break;
							case GLSLstd450Sqrt:
								res.v[i] = x < 0.0f ? std::numeric_limits<float>::quiet_NaN() : std::sqrt(x);
								break;
							case GLSLstd450InverseSqrt:
								res.v[i] = x <= 0.0f ? (x == 0.0f ? std::numeric_limits<float>::infinity() : std::numeric_limits<float>::quiet_NaN()) : safe_fdiv(1.0f, std::sqrt(x));
								break;
							default:
								handled = false;
								break;
						}
						if (!handled) {
							break;
						}
					}
					if (handled) {
						record_eval(inst, scalar_type, res);
					}
				} else if (inst.count() == 7 && a->count == lanes) {
					const ConstFloat *b = known.getptr(inst[6]);
					if (b && b->count == lanes) {
						ConstFloat res{ lanes, {} };
						bool handled = true;
						bool force_replace = false;
						for (uint32_t i = 0; i < lanes; i++) {
							const float x = a->v[i];
							const float y = b->v[i];
							switch (ext_op) {
								case GLSLstd450Pow:
									if (x < 0.0f || (x == 0.0f && y <= 0.0f)) {
										force_replace = true;
										res.v[i] = (x == 0.0f && y < 0.0f) ? FLT_MAX : 0.0f;
									} else {
										res.v[i] = std::pow(x, y);
									}
									break;
								case GLSLstd450FMin:
								case GLSLstd450NMin:
									res.v[i] = x < y ? x : y;
									break;
								case GLSLstd450FMax:
								case GLSLstd450NMax:
									res.v[i] = x > y ? x : y;
									break;
								case GLSLstd450Step:
									res.v[i] = y < x ? 0.0f : 1.0f;
									break;
								case GLSLstd450Atan2:
									res.v[i] = std::atan2(x, y);
									break;
								default:
									handled = false;
									break;
							}
							if (!handled) {
								break;
							}
						}
						if (handled) {
							record_eval(inst, scalar_type, res, force_replace);
						}
					}
				} else if (inst.count() == 8 && a->count == lanes) {
					const ConstFloat *b = known.getptr(inst[6]);
					const ConstFloat *c = known.getptr(inst[7]);
					if (b && c && b->count == lanes && c->count == lanes) {
						ConstFloat res{ lanes, {} };
						bool handled = true;
						bool force_replace = false;
						for (uint32_t i = 0; i < lanes; i++) {
							const float x = a->v[i];
							const float y = b->v[i];
							const float z = c->v[i];
							switch (ext_op) {
								case GLSLstd450FClamp:
								case GLSLstd450NClamp:
									if (y > z) {
										force_replace = true;
										res.v[i] = y;
									} else {
										res.v[i] = x < y ? y : (x > z ? z : x);
									}
									break;
								case GLSLstd450FMix:
									res.v[i] = x * (1.0f - z) + y * z;
									break;
								case GLSLstd450Fma:
									res.v[i] = x * y + z;
									break;
								case GLSLstd450SmoothStep:
									if (x >= y) {
										force_replace = true;
										res.v[i] = 0.0f;
									} else {
										float t = safe_fdiv(z - x, y - x);
										t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
										res.v[i] = t * t * (3.0f - 2.0f * t);
									}
									break;
								default:
									handled = false;
									break;
							}
							if (!handled) {
								break;
							}
						}
						if (handled) {
							record_eval(inst, scalar_type, res, force_replace);
						}
					}
				}
			} break;
			default:
				break;
		}
	}

	if (replacements.is_empty()) {
		return out;
	}

	uint32_t next_id = read_word(out.ptr(), 3);
	Vector<uint8_t> new_consts;
	auto get_or_create_f32_const = [&](uint32_t p_f32_type, float p_val) -> uint32_t {
		uint32_t bits;
		memcpy(&bits, &p_val, 4);
		const uint64_t key = (uint64_t(p_f32_type) << 32) | bits;
		if (const uint32_t *existing = existing_f32_consts.getptr(key)) {
			return *existing;
		}
		const uint32_t id = next_id++;
		push_inst(new_consts, spv::OpConstant, { p_f32_type, id, bits });
		existing_f32_consts.insert(key, id);
		return id;
	};

	for (Replacement &rep : replacements) {
		if (rep.value.count == 1) {
			rep.const_id = get_or_create_f32_const(rep.scalar_type_id, rep.value.v[0]);
		} else {
			uint32_t elems[4] = {};
			for (uint32_t i = 0; i < rep.value.count; i++) {
				elems[i] = get_or_create_f32_const(rep.scalar_type_id, rep.value.v[i]);
			}
			const uint32_t comp_id = next_id++;
			push_word(new_consts, (uint32_t(3 + rep.value.count) << 16) | spv::OpConstantComposite);
			push_word(new_consts, rep.type_id);
			push_word(new_consts, comp_id);
			for (uint32_t i = 0; i < rep.value.count; i++) {
				push_word(new_consts, elems[i]);
			}
			rep.const_id = comp_id;
		}
	}

	Vector<uint8_t> rebuilt;
	append_bytes(rebuilt, out.ptr(), 0, 20);
	bool inserted_consts = false;
	uint32_t rep_idx = 0;
	for (const Inst inst : SpirvView(out)) {
		if (!inserted_consts && inst.op() == spv::OpFunction) {
			inserted_consts = true;
			append_bytes(rebuilt, new_consts.ptr(), 0, new_consts.size());
		}
		if (rep_idx < replacements.size() && inst.pos == replacements[rep_idx].inst_pos) {
			const Replacement &rep = replacements[rep_idx++];
			push_inst(rebuilt, spv::OpCopyObject, { rep.type_id, rep.result_id, rep.const_id });
		} else {
			append_inst(rebuilt, inst);
		}
	}
	write_word(rebuilt.ptrw(), 3, next_id);
	return rebuilt;
}

Vector<uint8_t> normalize_storage_buffer_access(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	HashSet<uint32_t> blocks;
	HashSet<uint32_t> variables;
	for (const Inst inst : SpirvView(p_bytes)) {
		if (inst.op() == spv::OpTypePointer && inst[2] == spv::StorageClassStorageBuffer) {
			blocks.insert(inst[3]);
		} else if (inst.op() == spv::OpVariable && inst[3] == spv::StorageClassStorageBuffer) {
			variables.insert(inst[2]);
		}
	}
	return strip_instructions(p_bytes, [&](const Inst &p_inst) {
		return (p_inst.op() == spv::OpDecorate && p_inst[2] == spv::DecorationNonReadable && variables.has(p_inst[1])) ||
				(p_inst.op() == spv::OpMemberDecorate && p_inst[3] == spv::DecorationNonReadable && blocks.has(p_inst[1]));
	});
}

// Follows each written pointer back through the instructions that derive pointers to the StorageBuffer
// variable it came from. Function arguments count as writes.
Vector<uint8_t> infer_readonly_storage(const Vector<uint8_t> &p_bytes) {
	ERR_FAIL_COND_V_MSG(!is_well_formed(p_bytes), p_bytes, MALFORMED_SPIRV);
	const SpirvView code(p_bytes);

	Vector<uint32_t> storage_vars;
	HashSet<uint32_t> non_writable;
	HashMap<uint32_t, Vector<uint32_t>> sources; // Derived value -> values it may come from.
	Vector<uint32_t> written;
	for (const Inst inst : code) {
		switch (inst.op()) {
			case spv::OpVariable:
				if (inst[3] == spv::StorageClassStorageBuffer) {
					storage_vars.push_back(inst[2]);
				}
				break;
			case spv::OpDecorate:
				if (inst[2] == spv::DecorationNonWritable) {
					non_writable.insert(inst[1]);
				}
				break;
			case spv::OpAccessChain:
			case spv::OpInBoundsAccessChain:
			case spv::OpPtrAccessChain:
			case spv::OpInBoundsPtrAccessChain:
			case spv::OpCopyObject:
				sources[inst[2]].push_back(inst[3]);
				break;
			case spv::OpSelect:
				sources[inst[2]].push_back(inst[4]);
				sources[inst[2]].push_back(inst[5]);
				break;
			case spv::OpPhi:
				for (uint32_t i = 3; i < inst.count(); i += 2) {
					sources[inst[2]].push_back(inst[i]);
				}
				break;
			case spv::OpStore:
			case spv::OpCopyMemory:
			case spv::OpCopyMemorySized:
			case spv::OpAtomicStore:
			case spv::OpAtomicFlagClear:
				written.push_back(inst[1]);
				break;
			case spv::OpAtomicExchange:
			case spv::OpAtomicCompareExchange:
			case spv::OpAtomicCompareExchangeWeak:
			case spv::OpAtomicIIncrement:
			case spv::OpAtomicIDecrement:
			case spv::OpAtomicIAdd:
			case spv::OpAtomicISub:
			case spv::OpAtomicSMin:
			case spv::OpAtomicUMin:
			case spv::OpAtomicSMax:
			case spv::OpAtomicUMax:
			case spv::OpAtomicAnd:
			case spv::OpAtomicOr:
			case spv::OpAtomicXor:
			case spv::OpAtomicFlagTestAndSet:
			case spv::OpAtomicFMinEXT:
			case spv::OpAtomicFMaxEXT:
			case spv::OpAtomicFAddEXT:
				written.push_back(inst[3]);
				break;
			case spv::OpFunctionCall:
				for (uint32_t i = 4; i < inst.count(); i++) {
					written.push_back(inst[i]);
				}
				break;
			default:
				break;
		}
	}

	HashSet<uint32_t> visited;
	while (!written.is_empty()) {
		const uint32_t value = written[written.size() - 1];
		written.resize(written.size() - 1);
		if (visited.has(value)) {
			continue;
		}
		visited.insert(value);
		if (const Vector<uint32_t> *from = sources.getptr(value)) {
			for (uint32_t source : *from) {
				written.push_back(source);
			}
		}
	}
	Vector<uint32_t> read_only;
	for (uint32_t var : storage_vars) {
		if (!visited.has(var) && !non_writable.has(var)) {
			read_only.push_back(var);
		}
	}
	if (read_only.is_empty()) {
		return p_bytes;
	}

	Vector<uint8_t> out;
	append_bytes(out, code.data, 0, 20);
	bool inserted = false;
	for (const Inst inst : code) {
		if (!inserted && !is_before_annotations(inst.op())) {
			inserted = true;
			for (uint32_t var : read_only) {
				push_inst(out, spv::OpDecorate, { var, spv::DecorationNonWritable });
			}
		}
		append_inst(out, inst);
	}
	return out;
}

} // namespace spirv_preprocess
