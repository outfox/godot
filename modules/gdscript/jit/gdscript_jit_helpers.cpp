/**************************************************************************/
/*  gdscript_jit_helpers.cpp                                              */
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
/* permit persons to whom the Software is granted, free of charge,        */
/* the Free Software Foundation, either version 3 of the License, or      */
/* (at your option) any later version.                                    */
/**************************************************************************/

#include "gdscript_jit.h"

#include "../gdscript.h"
#include "../gdscript_helper.h"
#include "../gdscript_lambda_callable.h"

#include "core/debugger/engine_debugger.h"
#include "core/debugger/script_debugger.h"
#include "core/object/class_db.h"
#include "core/variant/variant_internal.h"
#include "core/variant/variant_utility.h"

// Dispatch helpers for MIR-lifted GDScript bytecode. Each case ports the
// corresponding handler in gdscript_vm.cpp, adapting locals to JITCtx.
// Operand words come from the lifted per-site arg list
// ((*ctx->call_arg_lists)[args_id], word k == VM _code_ptr[ip+1+k]).
// Returns: normal kinds 1=ok, 0=deopt (deopt_ip set first, dst untouched);
// JumpIf* raw predicate (1=true/shared, 0=false/not-shared; lifter picks
// BT/BF), -1=deopt; IterateBegin* 1=ok 2=empty 0=deopt;
// Iterate* 1=item 2=finished 0=deopt; JumpToDefArgument target ip or -1.
// DEBUG err_text is dropped: deopt reproduces the canonical error.

extern "C" int64_t gdjit_self_outlined_call(void *p_ctx_ptr) {
	JITCtx *ctx = reinterpret_cast<JITCtx *>(p_ctx_ptr);
	if (!ctx || !ctx->entry) {
		return 1;
	}
	GDScriptMIRJIT::Entry *entry = reinterpret_cast<GDScriptMIRJIT::Entry *>(ctx->entry);
	if (!entry->code) {
		return 1;
	}
	typedef int64_t (*EntryFn)(void *);
	return reinterpret_cast<EntryFn>(entry->code)(ctx);
}

Variant *GDScriptMIRJIT::resolve_addr(JITCtx *p_ctx, int32_t p_packed) {
	if (!p_ctx) {
		return nullptr;
	}
	const int address_type = (p_packed & GDScriptFunction::ADDR_TYPE_MASK) >> GDScriptFunction::ADDR_BITS;
	const int address_index = p_packed & GDScriptFunction::ADDR_MASK;
	if (address_index < 0) {
		return nullptr;
	}
	GDScriptFunction *fn = p_ctx->fn;
	switch (address_type) {
		case GDScriptFunction::ADDR_TYPE_STACK: {
			const int limit = p_ctx->stack_size > 0 ? p_ctx->stack_size : (fn ? fn->_stack_size : 0);
			if (!p_ctx->stack || (limit > 0 && address_index >= limit)) {
				return nullptr;
			}
			return &p_ctx->stack[address_index];
		}
		case GDScriptFunction::ADDR_TYPE_CONSTANT: {
			Variant *base = p_ctx->constants ? p_ctx->constants : (fn ? fn->_constants_ptr : nullptr);
			const int limit = fn ? fn->_constant_count : 0;
			if (!base || (limit > 0 && address_index >= limit)) {
				return nullptr;
			}
			return &base[address_index];
		}
		case GDScriptFunction::ADDR_TYPE_MEMBER: {
			if (!p_ctx->members) {
				return nullptr;
			}
			if (p_ctx->instance) {
				const int limit = (int)p_ctx->instance->members.size();
				if (limit > 0 && address_index >= limit) {
					return nullptr;
				}
			}
			return &p_ctx->members[address_index];
		}
		case JIT_ADDR_SHADOW: {
			if (!p_ctx->shadow_constants_vec || address_index >= p_ctx->shadow_constants_vec->size()) {
				return nullptr;
			}
			return const_cast<Variant *>(&(*p_ctx->shadow_constants_vec)[address_index]);
		}
		default: {
			return nullptr;
		}
	}
}

static String jit_get_element_type(Variant::Type p_builtin, const StringName &p_native, const Ref<Script> &p_script) {
	if (p_script.is_valid() && p_script->is_script_valid()) {
		return GDScript::debug_get_script_name(p_script);
	} else if (p_native != StringName()) {
		return p_native.string();
	} else {
		return Variant::get_type_name(p_builtin);
	}
}

// Replica of gdscript_vm.cpp _get_var_type (error paths only).
static String jit_get_var_type(const Variant *p_var) {
	String basestr;
	if (p_var->get_type() == Variant::OBJECT) {
		bool was_freed = false;
		Object *bobj = p_var->get_validated_object_with_check(was_freed);
		if (!bobj) {
			basestr = was_freed ? "previously freed" : "null instance";
		} else if (bobj->is_class_ptr(GDScriptNativeClass::get_class_ptr_static())) {
			basestr = Object::cast_to<GDScriptNativeClass>(bobj)->get_name();
		} else {
			basestr = bobj->get_class();
			if (bobj->get_script_instance()) {
				basestr += " (" + GDScript::debug_get_script_name(bobj->get_script_instance()->get_script()) + ")";
			}
		}
	} else if (p_var->get_type() == Variant::ARRAY) {
		const Array *arr = VariantInternal::get_array(p_var);
		if (arr->is_typed()) {
			basestr = "Array[" + jit_get_element_type((Variant::Type)arr->get_typed_builtin(), arr->get_typed_class_name(), arr->get_typed_script()) + "]";
		} else {
			basestr = "Array";
		}
	} else if (p_var->get_type() == Variant::DICTIONARY) {
		const Dictionary *dict = VariantInternal::get_dictionary(p_var);
		if (dict->is_typed()) {
			basestr = "Dictionary[" + jit_get_element_type((Variant::Type)dict->get_typed_key_builtin(), dict->get_typed_key_class_name(), dict->get_typed_key_script()) + ", " + jit_get_element_type((Variant::Type)dict->get_typed_value_builtin(), dict->get_typed_value_class_name(), dict->get_typed_value_script()) + "]";
		} else {
			basestr = "Dictionary";
		}
	} else {
		basestr = Variant::get_type_name(p_var->get_type());
	}
	return basestr;
}

// Mirrors the VM error epilogue (gdscript_vm.cpp) for failures that already
// produced observable output (underlying set/call error prints): helpers
// must not deopt those to the interpreter or prints would duplicate.
// Returns 3 (handled error): lifter branches to the epilogue label.
int64_t GDScriptMIRJIT::error_exit(JITCtx *p_ctx, const String &p_err_text) {
#ifdef DEBUG_ENABLED
	GDScriptFunction *fn = p_ctx->fn;
	String err_file = String(fn->get_source());
	if (err_file.is_empty()) {
		err_file = "<built-in>";
	}
	String err_func = String(fn->get_name());
	GDScript *scr = fn->get_script();
	if (scr && !scr->local_name.is_empty()) {
		err_func = String(scr->local_name) + "." + err_func;
	}
	int err_line = p_ctx->line_ptr ? *p_ctx->line_ptr : fn->_initial_line;
	_err_print_error(err_func.utf8().get_data(), err_file.utf8().get_data(), err_line, p_err_text.utf8().get_data(), false, ERR_HANDLER_SCRIPT);
	GDScriptLanguage::get_singleton()->debug_break(p_err_text, false);
#endif
	if (p_ctx->retvalue) {
		*p_ctx->retvalue = GDScriptHelper::construct_empty_value_for_data_type(p_ctx->fn->return_type);
	}
	return 3;
}

#define JIT_DEOPT \
	do { \
		ctx->deopt_ip = (int)p_bytecode_ip; \
		return 0; \
	} while (0)

#define JIT_GETV(m_v, m_idx) \
	Variant *m_v = nullptr; \
	if (!getv((m_idx), m_v)) { \
		JIT_DEOPT; \
	}

#define JIT_WORD(m_v, m_idx) \
	int32_t m_v = 0; \
	if (!word_at((m_idx), m_v)) { \
		JIT_DEOPT; \
	}

#define JIT_LOAD_ARGS \
	int32_t instr_arg_count = 0; \
	if (!ctx->instruction_args || !word_at(0, instr_arg_count) || instr_arg_count < 0 || instr_arg_count > (fn ? fn->_instruction_args_size : 0)) { \
		JIT_DEOPT; \
	} \
	for (int32_t i = 0; i < instr_arg_count; i++) { \
		Variant *v = nullptr; \
		if (!getv((int)i + 1, v)) { \
			JIT_DEOPT; \
		} \
		ctx->instruction_args[i] = v; \
	} \
	const int post_base = 1 + (int)instr_arg_count

#define JIT_POST(m_v, m_off) \
	int32_t m_v = 0; \
	if (!word_at(post_base + (m_off), m_v)) { \
		JIT_DEOPT; \
	}

#define JIT_IARG(m_v, m_idx) \
	Variant *m_v = nullptr; \
	{ \
		const int32_t ii = (m_idx); \
		if (ii < 0 || ii >= instr_arg_count || !ctx->instruction_args[ii]) { \
			JIT_DEOPT; \
		} \
		m_v = ctx->instruction_args[ii]; \
	}

// ---- Direct self-call inlining (plan step 6b) ----
static thread_local int gdjit_inline_depth = 0;

Variant **GDScriptMIRJIT::inline_iargs(JITInlineBlock *p_block) {
	return (Variant **)((char *)p_block + sizeof(JITInlineBlock));
}

Variant *GDScriptMIRJIT::inline_stack(JITInlineBlock *p_block, GDScriptFunction *p_target) {
	return (Variant *)((char *)p_block + sizeof(JITInlineBlock) + sizeof(Variant *) * p_target->_instruction_args_size);
}

void GDScriptMIRJIT::inline_frame_destruct(JITInlineBlock *p_block, GDScriptFunction *p_target) {
	Variant *stack = inline_stack(p_block, p_target);
	stack[GDScriptFunction::ADDR_STACK_SELF].~Variant();
	stack[GDScriptFunction::ADDR_STACK_NIL].~Variant();
	for (int i = GDScriptFunction::FIXED_ADDRESSES_MAX; i < p_target->_stack_size; i++) {
		stack[i].~Variant();
	}
	// ADDR_STACK_CLASS deliberately skipped (refcount-unsafe slot, mirrors VM teardown).
}

int64_t GDScriptMIRJIT::inline_prepare(JITCtx *p_ctx, const int32_t *p_args, int p_nargs, int64_t p_target64, int64_t p_block64, bool p_skip_ctx_setup) {
	GDScriptFunction *target = (GDScriptFunction *)(uintptr_t)p_target64;
	JITInlineBlock *block = (JITInlineBlock *)(uintptr_t)p_block64;
	if (!target || !block || p_nargs < 1 || gdjit_inline_depth > 4096) {
		return 0;
	}
	// No entry acquire/release here: locking per inlined call cost more
	// than the call itself. Lookup race parity with interpreter reload.
	Entry *entry = get_singleton()->find_entry(target);
	if (!entry || !entry->mir_built) {
		return 0;
	}
	const int32_t callsite_args_id = p_args[0];
	if (!p_ctx->call_arg_lists || callsite_args_id < 0 || callsite_args_id >= p_ctx->call_arg_lists->size()) {
		return 0;
	}
	const Vector<int32_t> &words = (*p_ctx->call_arg_lists)[callsite_args_id];
	if (words.is_empty()) {
		return 0;
	}
	const int instr_arg_count = words[0];
	const int argc = (int)words[1 + instr_arg_count];
	if (argc != target->_argument_count || instr_arg_count < argc) {
		return 0;
	}
	JITCtx &cctx = block->ctx;
	Variant *stack = inline_stack(block, target);
	if (!p_skip_ctx_setup) {
		cctx.fn = target;
		cctx.instance = p_ctx->instance;
		cctx.script = target->get_script();
		cctx.constants = target->_constants_ptr;
		cctx.shadow_constants_vec = &entry->shadow_constants;
		cctx.entry = entry;
		cctx.call_arg_lists = &entry->call_arg_lists;
		cctx.members = p_ctx->instance ? p_ctx->instance->members.ptr() : nullptr;
		cctx.ip_ptr = &block->ip;
		cctx.line_ptr = &block->line;
		cctx.instruction_args = inline_iargs(block);
		cctx.deopt_ip = 0;
		cctx.defarg = 0;
		cctx.stack_size = target->_stack_size;
		cctx.stack = stack;
	}
	memnew_placement(&block->result, Variant());
	cctx.retvalue = &block->result;
	block->ip = 0;
	block->line = target->_initial_line;

	for (int i = 0; i < target->_stack_size; i++) {
		memnew_placement(&stack[i], Variant());
	}
	bool ok = true;
	if (p_ctx->instance) {
		stack[GDScriptFunction::ADDR_STACK_SELF] = Variant(p_ctx->instance->owner);
	}
	VariantInternal::object_assign_without_ref_unsafe(&stack[GDScriptFunction::ADDR_STACK_CLASS], target->get_script());
	for (int i = 0; ok && i < argc; i++) {
		Variant *arg = resolve_addr(p_ctx, words[1 + i]);
		if (!arg) {
			ok = false;
			break;
		}
		if (!target->argument_types[i].has_type() || target->argument_types[i].is_type(*arg, false)) {
			stack[GDScriptFunction::FIXED_ADDRESSES_MAX + i] = *arg;
			continue;
		}
		if (!target->argument_types[i].is_type(*arg, true)) {
			ok = false;
			break;
		}
		if (target->argument_types[i].kind == GDScriptDataType::BUILTIN) {
			if (target->argument_types[i].builtin_type == Variant::DICTIONARY && target->argument_types[i].has_container_element_types()) {
				const GDScriptDataType &k_type = target->argument_types[i].get_container_element_type_or_variant(0);
				const GDScriptDataType &v_type = target->argument_types[i].get_container_element_type_or_variant(1);
				Dictionary dict(arg->operator Dictionary(), k_type.builtin_type, k_type.native_type, k_type.script_type, v_type.builtin_type, v_type.native_type, v_type.script_type);
				stack[GDScriptFunction::FIXED_ADDRESSES_MAX + i] = Variant(dict);
			} else if (target->argument_types[i].builtin_type == Variant::ARRAY && target->argument_types[i].has_container_element_type(0)) {
				const GDScriptDataType &e_type = target->argument_types[i].container_element_types[0];
				Array array(arg->operator Array(), e_type.builtin_type, e_type.native_type, e_type.script_type);
				stack[GDScriptFunction::FIXED_ADDRESSES_MAX + i] = Variant(array);
			} else {
				Variant converted;
				Callable::CallError ce;
				Variant::construct(target->argument_types[i].builtin_type, converted, (const Variant **)&arg, 1, ce);
				if (ce.error) {
					ok = false;
					break;
				}
				stack[GDScriptFunction::FIXED_ADDRESSES_MAX + i] = converted;
			}
		} else {
			stack[GDScriptFunction::FIXED_ADDRESSES_MAX + i] = *arg;
		}
	}
	for (int i = 0; ok && i < target->temporary_slots.size(); i++) {
		const Pair<int, Variant::Type> &slot = target->temporary_slots[i];
		stack[slot.first].~Variant();
		Callable::CallError ce;
		Variant::construct(slot.second, stack[slot.first], nullptr, 0, ce);
		if (ce.error) {
			ok = false;
		}
	}
	if (!ok) {
		inline_frame_destruct(block, target);
		block->result.~Variant();
		return 0;
	}
	gdjit_inline_depth++;
	return 1;
}

int64_t GDScriptMIRJIT::inline_finish(JITCtx *p_ctx, const int32_t *p_args, int p_nargs, int64_t p_target64, int64_t p_block64) {
	GDScriptFunction *target = (GDScriptFunction *)(uintptr_t)p_target64;
	JITInlineBlock *block = (JITInlineBlock *)(uintptr_t)p_block64;
	if (!target || !block || p_nargs < 1) {
		return 0;
	}
	Variant *dst = p_args[0] < 0 ? nullptr : resolve_addr(p_ctx, p_args[0]);
	if (dst) {
		*dst = block->result;
	}
	inline_frame_destruct(block, target);
	block->result.~Variant();
	if (gdjit_inline_depth > 0) {
		gdjit_inline_depth--;
	}
	return 1;
}

int64_t GDScriptMIRJIT::inline_deopt_resume(JITCtx *p_ctx, const int32_t *p_args, int p_nargs, int64_t p_target64, int64_t p_block64) {
	GDScriptFunction *target = (GDScriptFunction *)(uintptr_t)p_target64;
	JITInlineBlock *block = (JITInlineBlock *)(uintptr_t)p_block64;
	if (!target || !block || p_nargs < 2) {
		return 0;
	}
	const int callee_ip = p_args[0];
	const int32_t dst_word = p_args[1];
	Variant *stack = inline_stack(block, target);
	GDScriptFunction::CallState state;
	state.script = target->get_script();
	state.instance = p_ctx->instance;
	state.stack_size = target->_stack_size;
	state.ip = callee_ip >= 0 ? callee_ip : block->ctx.deopt_ip;
	state.line = block->line;
	state.defarg = 0;
	const int heap_size = sizeof(Variant) * target->_stack_size + sizeof(Variant *) * target->_instruction_args_size;
	state.stack.resize(heap_size);
	Variant *heap_stack = (Variant *)state.stack.ptr();
	for (int i = 0; i < target->_stack_size; i++) {
		memnew_placement(&heap_stack[i], Variant(stack[i]));
	}
	Variant **heap_iargs = (Variant **)(state.stack.ptr() + sizeof(Variant) * target->_stack_size);
	Variant **orig_iargs = inline_iargs(block);
	for (int i = 0; i < target->_instruction_args_size; i++) {
		Variant *p = orig_iargs[i];
		if (p >= stack && p < stack + target->_stack_size) {
			heap_iargs[i] = heap_stack + (p - stack);
		} else {
			heap_iargs[i] = p;
		}
	}
	inline_frame_destruct(block, target);
	block->result.~Variant();
	Callable::CallError err;
	Variant res = target->call(p_ctx->instance, nullptr, 0, err, &state);
	Variant *dst = dst_word < 0 ? nullptr : resolve_addr(p_ctx, dst_word);
	if (dst) {
		*dst = res;
	}
	if (gdjit_inline_depth > 0) {
		gdjit_inline_depth--;
	}
	return 1;
}

extern "C" void gdjit_self_assign(void *p_slot, void *p_instance) {
	if (!p_slot || !p_instance) {
		return;
	}
	VariantInternal::object_assign((Variant *)p_slot, ((GDScriptInstance *)p_instance)->get_owner());
}

extern "C" void gdjit_class_assign(void *p_slot, void *p_script) {
	if (!p_slot || !p_script) {
		return;
	}
	VariantInternal::object_assign_without_ref_unsafe((Variant *)p_slot, (Object *)p_script);
}

extern "C" void gdjit_variant_assign(void *p_dst, void *p_src) {
	if (!p_dst || !p_src) {
		return;
	}
	*(Variant *)p_dst = *(const Variant *)p_src;
}

extern "C" void gdjit_variant_dtor(void *p_slot) {
	if (!p_slot) {
		return;
	}
	((Variant *)p_slot)->~Variant();
}
extern "C" void gdjit_obj_unref_zero(void *p_obj) {
	if (!p_obj) {
		return;
	}
	Object *o = (Object *)p_obj;
	if (o->is_ref_counted()) {
		memdelete((RefCounted *)o);
	}
}
// Set from GDScriptMIRJIT::execute() and refreshed on every dispatch call.
// Native-emitted OPCODE_LINE stores skip the poll helper while this is 0
// (no debugger attached when native code started); a debugger attaching
// mid-execution is picked up at the next dispatch call or JIT entry.
extern "C" volatile int32_t gdjit_debugger_active_flag = 0;
extern "C" volatile int32_t gdjit_outlined_depth = 0;

static void record_feedback(JITCtx *p_ctx, int p_ip, int p_type1, int p_type2) {
	static thread_local uint32_t sample_ctr = 0;
	if ((++sample_ctr & 15) != 0) {
		return;
	}
	GDScriptMIRJIT *jit = GDScriptMIRJIT::get_singleton();
	GDScriptMIRJIT::Entry *entry = p_ctx ? (GDScriptMIRJIT::Entry *)p_ctx->entry : nullptr;
	if (!jit || !jit->feedback_enabled.load(std::memory_order_relaxed) || !p_ctx || !entry || !entry->feedback || 0 > p_ip || p_ip >= entry->feedback_size) {
		return;
	}
	GDScriptMIRJIT::SiteFeedback &fb = entry->feedback[p_ip];
	entry->samples_total.fetch_add(1, std::memory_order_relaxed);
	fb.total.fetch_add(1, std::memory_order_relaxed);
	uint64_t mask_bits = 0;
	if (p_type1 >= 0 && 64 > p_type1) {
		mask_bits |= (uint64_t(1) << p_type1);
	}
	if (p_type2 >= 0 && 64 > p_type2) {
		mask_bits |= (uint64_t(1) << p_type2);
	}
	if (mask_bits) {
		fb.mask.fetch_or(mask_bits, std::memory_order_relaxed);
	}
	if (0 > p_type1) {
		return;
	}
	if (p_type1 == fb.top1_type) {
		fb.top1_count.fetch_add(1, std::memory_order_relaxed);
	} else if (p_type1 == fb.top2_type) {
		fb.top2_count.fetch_add(1, std::memory_order_relaxed);
	} else if (fb.top1_count.load(std::memory_order_relaxed) == 0) {
		fb.top1_type = p_type1;
		fb.top1_count.store(1, std::memory_order_relaxed);
	} else {
		fb.top2_type = p_type1;
		fb.top2_count.store(1, std::memory_order_relaxed);
	}
}

extern "C" uint64_t gdjit_variant_hash(const void *p_key) {
	return ((const Variant *)p_key)->hash();
}

extern "C" uint64_t gdjit_dict_capacity(uint64_t p_capidx) {
	if (HASH_TABLE_SIZE_MAX <= p_capidx) {
		return 0;
	}
	const uint64_t cap = uint64_t(hash_table_size_primes[p_capidx]);
	if (cap < 2 || cap > 0xffffffffULL) {
		return 0;
	}
	// Pack capacity (low 32) with floor(2^32 / capacity) (high 32) so
	// generated code can fastmod without a division.
	const uint64_t magic = (uint64_t(1) << 32) / cap;
	return (magic << 32) | cap;
}
// Returns 0 = dispatch (restricted or unsupported), 1 = typed set done,
// 2 = untyped writable, continue native fastpath.
extern "C" int64_t gdjit_array_try_set(void *p_base, void *p_index, void *p_value) {
	Variant *base = (Variant *)p_base;
	const Variant *index = (const Variant *)p_index;
	const Variant *value = (const Variant *)p_value;
	if (!base || !index || !value || base->get_type() != Variant::ARRAY) {
		return 0;
	}
	Array *arr = VariantInternal::get_array(base);
	if (!arr || arr->is_read_only()) {
		return 0;
	}
	if (!arr->is_typed()) {
		return 2;
	}
	const int typed = int(arr->get_typed_builtin());
	if (typed == int(Variant::OBJECT) || typed == int(Variant::NIL) || index->get_type() != Variant::INT || int(value->get_type()) != typed) {
		return 0;
	}
	const int64_t pos = *VariantInternal::get_int(index);
	if (pos < 0 || pos >= arr->size()) {
		return 0;
	}
	arr->set(int(pos), *value);
	return 1;
}
extern "C" int64_t gdjit_dict_try_set(void *p_base, void *p_key, void *p_value) {
	Variant *base = (Variant *)p_base;
	const Variant *key = (const Variant *)p_key;
	const Variant *value = (const Variant *)p_value;
	if (!base || !key || !value || base->get_type() != Variant::DICTIONARY) {
		return 0;
	}
	Dictionary *dict = VariantInternal::get_dictionary(base);
	if (!dict || dict->is_read_only()) {
		return 0;
	}
	if (!dict->is_typed_key() && !dict->is_typed_value()) {
		return 2;
	}
	const int kt = int(dict->get_typed_key_builtin());
	const int vt = int(dict->get_typed_value_builtin());
	if (kt == int(Variant::OBJECT) || vt == int(Variant::OBJECT)) {
		return 0;
	}
	if (kt != int(Variant::NIL) && int(key->get_type()) != kt) {
		return 0;
	}
	if (vt != int(Variant::NIL) && int(value->get_type()) != vt) {
		return 0;
	}
	dict->set(*key, *value);
	return 1;
}
extern "C" int64_t gdjit_array_set_guard(const void *p_base) {
	const Variant *base = (const Variant *)p_base;
	if (!base || base->get_type() != Variant::ARRAY) {
		return 0;
	}
	const Array *arr = VariantInternal::get_array(base);
	if (!arr || arr->is_read_only() || arr->is_typed()) {
		return 0;
	}
	return 1;
}
extern "C" int64_t gdjit_dict_set_guard(const void *p_base) {
	const Variant *base = (const Variant *)p_base;
	if (!base || base->get_type() != Variant::DICTIONARY) {
		return 0;
	}
	const Dictionary *dict = VariantInternal::get_dictionary(base);
	if (!dict || dict->is_read_only() || dict->is_typed_key() || dict->is_typed_value()) {
		return 0;
	}
	return 1;
}
extern "C" int64_t gdjit_math_op(void *p_dst, int64_t p_kind, const void *p_a, const void *p_b, const void *p_c) {
	Variant *dst = (Variant *)p_dst;
	const Variant *a = (const Variant *)p_a;
	const Variant *b = (const Variant *)p_b;
	const Variant *c = (const Variant *)p_c;
	if (!dst || !a) {
		return 0;
	}
	const Variant::Type at = a->get_type();
	const auto as_int = [](const Variant *p_v) { return *VariantInternal::get_int(p_v); };
	const auto as_float = [](const Variant *p_v) { return *VariantInternal::get_float(p_v); };
	switch (p_kind) {
		case 0: // abs
			if (at == Variant::INT) {
				*dst = Variant(Math::abs(as_int(a)));
				return 1;
			}
			if (at == Variant::FLOAT) {
				*dst = Variant(Math::abs(as_float(a)));
				return 1;
			}
			return 0;
		case 1: // absi
			if (at != Variant::INT) {
				return 0;
			}
			*dst = Variant(Math::abs(as_int(a)));
			return 1;
		case 2: // absf
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(Math::abs(as_float(a)));
			return 1;
		case 3: // sign
			if (at == Variant::INT) {
				*dst = Variant(int64_t(SIGN(as_int(a))));
				return 1;
			}
			if (at == Variant::FLOAT) {
				*dst = Variant(double(SIGN(as_float(a))));
				return 1;
			}
			return 0;
		case 4: // signi
			if (at != Variant::INT) {
				return 0;
			}
			*dst = Variant(int64_t(SIGN(as_int(a))));
			return 1;
		case 5: // signf
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(SIGN(as_float(a))));
			return 1;
		case 6: // mini
			if (at != Variant::INT || !b || b->get_type() != Variant::INT) {
				return 0;
			}
			*dst = Variant(int64_t(MIN(as_int(a), as_int(b))));
			return 1;
		case 7: // maxi
			if (at != Variant::INT || !b || b->get_type() != Variant::INT) {
				return 0;
			}
			*dst = Variant(int64_t(MAX(as_int(a), as_int(b))));
			return 1;
		case 8: // minf
			if (at != Variant::FLOAT || !b || b->get_type() != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(MIN(as_float(a), as_float(b))));
			return 1;
		case 9: // maxf
			if (at != Variant::FLOAT || !b || b->get_type() != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(MAX(as_float(a), as_float(b))));
			return 1;
		case 10: // clampi
			if (at != Variant::INT || !b || !c || b->get_type() != Variant::INT || c->get_type() != Variant::INT) {
				return 0;
			}
			*dst = Variant(int64_t(CLAMP(as_int(a), as_int(b), as_int(c))));
			return 1;
		case 11: // clampf
			if (at != Variant::FLOAT || !b || !c || b->get_type() != Variant::FLOAT || c->get_type() != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(CLAMP(as_float(a), as_float(b), as_float(c))));
			return 1;
		case 12: // clamp (all int or all float)
			if (!b || !c) {
				return 0;
			}
			if (at == Variant::INT && b->get_type() == Variant::INT && c->get_type() == Variant::INT) {
				*dst = Variant(int64_t(CLAMP(as_int(a), as_int(b), as_int(c))));
				return 1;
			}
			if (at == Variant::FLOAT && b->get_type() == Variant::FLOAT && c->get_type() == Variant::FLOAT) {
				*dst = Variant(double(CLAMP(as_float(a), as_float(b), as_float(c))));
				return 1;
			}
			return 0;
		case 13: // floor
			if (at == Variant::INT) {
				*dst = *a;
				return 1;
			}
			if (at == Variant::FLOAT) {
				*dst = Variant(double(Math::floor(as_float(a))));
				return 1;
			}
			return 0;
		case 14: // ceil
			if (at == Variant::INT) {
				*dst = *a;
				return 1;
			}
			if (at == Variant::FLOAT) {
				*dst = Variant(double(Math::ceil(as_float(a))));
				return 1;
			}
			return 0;
		case 15: // round
			if (at == Variant::INT) {
				*dst = *a;
				return 1;
			}
			if (at == Variant::FLOAT) {
				*dst = Variant(double(Math::round(as_float(a))));
				return 1;
			}
			return 0;
		case 16: // floorf
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(Math::floor(as_float(a))));
			return 1;
		case 17: // ceilf
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(Math::ceil(as_float(a))));
			return 1;
		case 18: // roundf
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(Math::round(as_float(a))));
			return 1;
		case 19: // floori
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(int64_t(Math::floor(as_float(a))));
			return 1;
		case 20: // ceili
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(int64_t(Math::ceil(as_float(a))));
			return 1;
		case 21: // roundi
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(int64_t(Math::round(as_float(a))));
			return 1;
		case 22: // sqrt
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(Math::sqrt(as_float(a))));
			return 1;
		case 23: // pow
			if (at != Variant::FLOAT || !b || b->get_type() != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(Math::pow(as_float(a), as_float(b))));
			return 1;
		case 24: // log
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(Math::log(as_float(a))));
			return 1;
		case 25: // exp
			if (at != Variant::FLOAT) {
				return 0;
			}
			*dst = Variant(double(Math::exp(as_float(a))));
			return 1;
		default:
			return 0;
	}
}
extern "C" double gdjit_math_du(int64_t p_kind, double p_x) {
	switch (p_kind) {
		case 13:
		case 16:
			return Math::floor(p_x);
		case 14:
		case 17:
			return Math::ceil(p_x);
		case 15:
		case 18:
			return Math::round(p_x);
		case 22:
			return Math::sqrt(p_x);
		case 24:
			return Math::log(p_x);
		case 25:
			return Math::exp(p_x);
		case 2:
			return VariantUtilityFunctions::absf(p_x);
		case 5:
			return VariantUtilityFunctions::signf(p_x);
		case JIT_UTIL_SIN:
			return VariantUtilityFunctions::sin(p_x);
		case JIT_UTIL_COS:
			return VariantUtilityFunctions::cos(p_x);
		case JIT_UTIL_TAN:
			return VariantUtilityFunctions::tan(p_x);
		case JIT_UTIL_ASIN:
			return VariantUtilityFunctions::asin(p_x);
		case JIT_UTIL_ACOS:
			return VariantUtilityFunctions::acos(p_x);
		case JIT_UTIL_ATAN:
			return VariantUtilityFunctions::atan(p_x);
		case JIT_UTIL_SINH:
			return VariantUtilityFunctions::sinh(p_x);
		case JIT_UTIL_COSH:
			return VariantUtilityFunctions::cosh(p_x);
		case JIT_UTIL_TANH:
			return VariantUtilityFunctions::tanh(p_x);
		case JIT_UTIL_ASINH:
			return VariantUtilityFunctions::asinh(p_x);
		case JIT_UTIL_ACOSH:
			return VariantUtilityFunctions::acosh(p_x);
		case JIT_UTIL_ATANH:
			return VariantUtilityFunctions::atanh(p_x);
		case JIT_UTIL_DEG_TO_RAD:
			return VariantUtilityFunctions::deg_to_rad(p_x);
		case JIT_UTIL_RAD_TO_DEG:
			return VariantUtilityFunctions::rad_to_deg(p_x);
		case JIT_UTIL_LINEAR_TO_DB:
			return VariantUtilityFunctions::linear_to_db(p_x);
		case JIT_UTIL_DB_TO_LINEAR:
			return VariantUtilityFunctions::db_to_linear(p_x);
		case JIT_UTIL_RANDF:
			return VariantUtilityFunctions::randf();
		default:
			return p_x;
	}
}
extern "C" int64_t gdjit_math_iu(int64_t p_kind, double p_x) {
	switch (p_kind) {
		case 19:
			return int64_t(Math::floor(p_x));
		case 20:
			return int64_t(Math::ceil(p_x));
		case 21:
			return int64_t(Math::round(p_x));
		case JIT_UTIL_IS_NAN:
			return VariantUtilityFunctions::is_nan(p_x) ? 1 : 0;
		case JIT_UTIL_IS_INF:
			return VariantUtilityFunctions::is_inf(p_x) ? 1 : 0;
		case JIT_UTIL_IS_FINITE:
			return VariantUtilityFunctions::is_finite(p_x) ? 1 : 0;
		case JIT_UTIL_IS_ZERO_APPROX:
			return VariantUtilityFunctions::is_zero_approx(p_x) ? 1 : 0;
		default:
			return int64_t(p_x);
	}
}
extern "C" double gdjit_math_db(int64_t p_kind, double p_a, double p_b) {
	switch (p_kind) {
		case 23:
			return Math::pow(p_a, p_b);
		case JIT_UTIL_FMOD:
			return VariantUtilityFunctions::fmod(p_a, p_b);
		case JIT_UTIL_FPOSMOD:
			return VariantUtilityFunctions::fposmod(p_a, p_b);
		case JIT_UTIL_ATAN2:
			return VariantUtilityFunctions::atan2(p_a, p_b);
		case JIT_UTIL_SNAPPEDF:
			return VariantUtilityFunctions::snappedf(p_a, p_b);
		case JIT_UTIL_PINGPONG:
			return VariantUtilityFunctions::pingpong(p_a, p_b);
		case JIT_UTIL_ANGLE_DIFFERENCE:
			return VariantUtilityFunctions::angle_difference(p_a, p_b);
		case 8:
			return VariantUtilityFunctions::minf(p_a, p_b);
		case 9:
			return VariantUtilityFunctions::maxf(p_a, p_b);
		case JIT_UTIL_RANDF_RANGE:
			return VariantUtilityFunctions::randf_range(p_a, p_b);
		case JIT_UTIL_RANDN:
			return VariantUtilityFunctions::randfn(p_a, p_b);
		default:
			return p_a;
	}
}
extern "C" double gdjit_math_d3(int64_t p_kind, double p_a, double p_b, double p_c) {
	switch (p_kind) {
		case JIT_UTIL_LERPF:
			return VariantUtilityFunctions::lerpf(p_a, p_b, p_c);
		case JIT_UTIL_INVERSE_LERP:
			return VariantUtilityFunctions::inverse_lerp(p_a, p_b, p_c);
		case JIT_UTIL_SMOOTHSTEP:
			return VariantUtilityFunctions::smoothstep(p_a, p_b, p_c);
		case JIT_UTIL_MOVE_TOWARD:
			return VariantUtilityFunctions::move_toward(p_a, p_b, p_c);
		case JIT_UTIL_LERP_ANGLE:
			return VariantUtilityFunctions::lerp_angle(p_a, p_b, p_c);
		case JIT_UTIL_ROTATE_TOWARD:
			return VariantUtilityFunctions::rotate_toward(p_a, p_b, p_c);
		case JIT_UTIL_WRAPF:
			return VariantUtilityFunctions::wrapf(p_a, p_b, p_c);
		case 11:
			return VariantUtilityFunctions::clampf(p_a, p_b, p_c);
		default:
			return p_a;
	}
}
extern "C" double gdjit_math_d5(int64_t p_kind, double p_a, double p_b, double p_c, double p_d, double p_e) {
	if (p_kind == JIT_UTIL_REMAP) {
		return VariantUtilityFunctions::remap(p_a, p_b, p_c, p_d, p_e);
	}
	return p_a;
}
extern "C" int64_t gdjit_math_bd(int64_t p_kind, double p_a, double p_b) {
	if (p_kind == JIT_UTIL_IS_EQUAL_APPROX) {
		return VariantUtilityFunctions::is_equal_approx(p_a, p_b) ? 1 : 0;
	}
	return 0;
}
extern "C" int64_t gdjit_math_ii(int64_t p_kind, int64_t p_a, int64_t p_b) {
	switch (p_kind) {
		case JIT_UTIL_RANDI:
			return VariantUtilityFunctions::randi();
		case JIT_UTIL_RANDI_RANGE:
			return VariantUtilityFunctions::randi_range(p_a, p_b);
		case JIT_UTIL_POSMOD:
			return VariantUtilityFunctions::posmod(p_a, p_b);
		case JIT_UTIL_NEAREST_PO2:
			return VariantUtilityFunctions::nearest_po2(p_a);
		default:
			return p_a;
	}
}
extern "C" int64_t gdjit_math_iii(int64_t p_kind, int64_t p_a, int64_t p_b, int64_t p_c) {
	if (p_kind == JIT_UTIL_WRAPI) {
		return VariantUtilityFunctions::wrapi(p_a, p_b, p_c);
	}
	return p_a;
}
extern "C" int64_t gdjit_math_di(int64_t p_kind, double p_a, int64_t p_b) {
	if (p_kind == JIT_UTIL_SNAPPEDI) {
		return VariantUtilityFunctions::snappedi(p_a, p_b);
	}
	return int64_t(p_a);
}
static bool jit_arg_double(const void *p_arg, double &r_value) {
	if (!p_arg) {
		return false;
	}
	const Variant *v = (const Variant *)p_arg;
	if (v->get_type() == Variant::FLOAT) {
		r_value = *VariantInternal::get_float(v);
		return true;
	}
	if (v->get_type() == Variant::INT) {
		r_value = double(*VariantInternal::get_int(v));
		return true;
	}
	return false;
}

static bool jit_arg_int(const void *p_arg, int64_t &r_value) {
	if (!p_arg) {
		return false;
	}
	const Variant *v = (const Variant *)p_arg;
	if (v->get_type() != Variant::INT) {
		return false;
	}
	r_value = *VariantInternal::get_int(v);
	return true;
}

static bool jit_arg_bool(const void *p_arg, bool &r_value) {
	if (!p_arg) {
		return false;
	}
	const Variant *v = (const Variant *)p_arg;
	if (v->get_type() != Variant::BOOL) {
		return false;
	}
	r_value = v->operator bool();
	return true;
}

static bool jit_arg_string(const void *p_arg, const String *&r_value) {
	if (!p_arg) {
		return false;
	}
	const Variant *v = (const Variant *)p_arg;
	if (v->get_type() != Variant::STRING) {
		return false;
	}
	r_value = VariantInternal::get_string(v);
	return true;
}

static bool jit_arg_vector2(const void *p_arg, Vector2 &r_value) {
	if (!p_arg) {
		return false;
	}
	const Variant *v = (const Variant *)p_arg;
	if (v->get_type() != Variant::VECTOR2) {
		return false;
	}
	r_value = *VariantInternal::get_vector2(v);
	return true;
}

static bool jit_arg_vector3(const void *p_arg, Vector3 &r_value) {
	if (!p_arg) {
		return false;
	}
	const Variant *v = (const Variant *)p_arg;
	if (v->get_type() != Variant::VECTOR3) {
		return false;
	}
	r_value = *VariantInternal::get_vector3(v);
	return true;
}

extern "C" int64_t gdjit_vec2_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::VECTOR2) {
		return 0;
	}
	const Vector2 &v = *VariantInternal::get_vector2(base);
	Variant *dst = (Variant *)p_dst;
	switch (p_kind) {
		case JIT_BM_VEC2_LENGTH:
			*dst = Variant(double(v.length()));
			return 1;
		case JIT_BM_VEC2_LENGTH_SQUARED:
			*dst = Variant(double(v.length_squared()));
			return 1;
		case JIT_BM_VEC2_NORMALIZED:
			*dst = Variant(v.normalized());
			return 1;
		case JIT_BM_VEC2_DOT: {
			Vector2 other;
			if (!jit_arg_vector2(p_a0, other)) {
				return 0;
			}
			*dst = Variant(double(v.dot(other)));
			return 1;
		}
		case JIT_BM_VEC2_DISTANCE_TO: {
			Vector2 other;
			if (!jit_arg_vector2(p_a0, other)) {
				return 0;
			}
			*dst = Variant(double(v.distance_to(other)));
			return 1;
		}
		case JIT_BM_VEC2_DISTANCE_SQUARED_TO: {
			Vector2 other;
			if (!jit_arg_vector2(p_a0, other)) {
				return 0;
			}
			*dst = Variant(double(v.distance_squared_to(other)));
			return 1;
		}
		case JIT_BM_VEC2_ANGLE:
			*dst = Variant(double(v.angle()));
			return 1;
		case JIT_BM_VEC2_ANGLE_TO: {
			Vector2 other;
			if (!jit_arg_vector2(p_a0, other)) {
				return 0;
			}
			*dst = Variant(double(v.angle_to(other)));
			return 1;
		}
		case JIT_BM_VEC2_ANGLE_TO_POINT: {
			Vector2 other;
			if (!jit_arg_vector2(p_a0, other)) {
				return 0;
			}
			*dst = Variant(double(v.angle_to_point(other)));
			return 1;
		}
		case JIT_BM_VEC2_MOVE_TOWARD: {
			Vector2 other;
			double delta = 0.0;
			if (!jit_arg_vector2(p_a0, other) || !jit_arg_double(p_a1, delta)) {
				return 0;
			}
			*dst = Variant(v.move_toward(other, real_t(delta)));
			return 1;
		}
		case JIT_BM_VEC2_LERP: {
			Vector2 other;
			double weight = 0.0;
			if (!jit_arg_vector2(p_a0, other) || !jit_arg_double(p_a1, weight)) {
				return 0;
			}
			*dst = Variant(v.lerp(other, real_t(weight)));
			return 1;
		}
		default:
			return 0;
	}
}

extern "C" int64_t gdjit_vec3_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::VECTOR3) {
		return 0;
	}
	const Vector3 &v = *VariantInternal::get_vector3(base);
	Variant *dst = (Variant *)p_dst;
	switch (p_kind) {
		case JIT_BM_VEC3_LENGTH:
			*dst = Variant(double(v.length()));
			return 1;
		case JIT_BM_VEC3_LENGTH_SQUARED:
			*dst = Variant(double(v.length_squared()));
			return 1;
		case JIT_BM_VEC3_NORMALIZED:
			*dst = Variant(v.normalized());
			return 1;
		case JIT_BM_VEC3_DOT: {
			Vector3 other;
			if (!jit_arg_vector3(p_a0, other)) {
				return 0;
			}
			*dst = Variant(double(v.dot(other)));
			return 1;
		}
		case JIT_BM_VEC3_CROSS: {
			Vector3 other;
			if (!jit_arg_vector3(p_a0, other)) {
				return 0;
			}
			*dst = Variant(v.cross(other));
			return 1;
		}
		case JIT_BM_VEC3_DISTANCE_TO: {
			Vector3 other;
			if (!jit_arg_vector3(p_a0, other)) {
				return 0;
			}
			*dst = Variant(double(v.distance_to(other)));
			return 1;
		}
		case JIT_BM_VEC3_DISTANCE_SQUARED_TO: {
			Vector3 other;
			if (!jit_arg_vector3(p_a0, other)) {
				return 0;
			}
			*dst = Variant(double(v.distance_squared_to(other)));
			return 1;
		}
		case JIT_BM_VEC3_ANGLE_TO: {
			Vector3 other;
			if (!jit_arg_vector3(p_a0, other)) {
				return 0;
			}
			*dst = Variant(double(v.angle_to(other)));
			return 1;
		}
		case JIT_BM_VEC3_MOVE_TOWARD: {
			Vector3 other;
			double delta = 0.0;
			if (!jit_arg_vector3(p_a0, other) || !jit_arg_double(p_a1, delta)) {
				return 0;
			}
			*dst = Variant(v.move_toward(other, real_t(delta)));
			return 1;
		}
		case JIT_BM_VEC3_LERP: {
			Vector3 other;
			double weight = 0.0;
			if (!jit_arg_vector3(p_a0, other) || !jit_arg_double(p_a1, weight)) {
				return 0;
			}
			*dst = Variant(v.lerp(other, real_t(weight)));
			return 1;
		}
		default:
			return 0;
	}
}

extern "C" int64_t gdjit_array_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a2;
	if (!p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::ARRAY) {
		return 0;
	}
	Array *arr = VariantInternal::get_array(base);
	Variant *dst = (Variant *)p_dst;
	switch (p_kind) {
		case JIT_BM_ARRAY_SIZE:
			if (!dst) {
				return 0;
			}
			*dst = Variant(int64_t(arr->size()));
			return 1;
		case JIT_BM_ARRAY_APPEND:
		case JIT_BM_ARRAY_PUSH_FRONT: {
			if (!p_a0) {
				return 0;
			}
			const Variant *value = (const Variant *)p_a0;
			if (p_kind == JIT_BM_ARRAY_APPEND) {
				arr->push_back(*value);
			} else {
				arr->push_front(*value);
			}
			return 1;
		}
		case JIT_BM_ARRAY_POP_BACK:
			if (!dst) {
				return 0;
			}
			*dst = arr->pop_back();
			return 1;
		case JIT_BM_ARRAY_POP_FRONT:
			if (!dst) {
				return 0;
			}
			*dst = arr->pop_front();
			return 1;
		case JIT_BM_ARRAY_HAS:
			if (!p_a0 || !dst) {
				return 0;
			}
			*dst = Variant(arr->has(*(const Variant *)p_a0));
			return 1;
		case JIT_BM_ARRAY_FIND: {
			if (!p_a0 || !dst) {
				return 0;
			}
			int64_t from = 0;
			if (p_a1 && !jit_arg_int(p_a1, from)) {
				return 0;
			}
			*dst = Variant(int64_t(arr->find(*(const Variant *)p_a0, int(from))));
			return 1;
		}
		case JIT_BM_ARRAY_CLEAR:
			arr->clear();
			return 1;
		case JIT_BM_ARRAY_RESIZE: {
			int64_t size = 0;
			if (!jit_arg_int(p_a0, size)) {
				return 0;
			}
			arr->resize(int(size));
			return 1;
		}
		default:
			return 0;
	}
}

extern "C" int64_t gdjit_dict_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a2;
	if (!p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::DICTIONARY) {
		return 0;
	}
	Dictionary *dict = VariantInternal::get_dictionary(base);
	Variant *dst = (Variant *)p_dst;
	switch (p_kind) {
		case JIT_BM_DICT_SIZE:
			if (!dst) {
				return 0;
			}
			*dst = Variant(int64_t(dict->size()));
			return 1;
		case JIT_BM_DICT_HAS:
			if (!p_a0 || !dst) {
				return 0;
			}
			*dst = Variant(dict->has(*(const Variant *)p_a0));
			return 1;
		case JIT_BM_DICT_GET: {
			if (!p_a0 || !dst) {
				return 0;
			}
			if (p_a1) {
				*dst = dict->get(*(const Variant *)p_a0, *(const Variant *)p_a1);
			} else {
				*dst = dict->get(*(const Variant *)p_a0, Variant());
			}
			return 1;
		}
		case JIT_BM_DICT_ERASE:
			if (!p_a0 || !dst) {
				return 0;
			}
			*dst = Variant(dict->erase(*(const Variant *)p_a0));
			return 1;
		case JIT_BM_DICT_CLEAR:
			dict->clear();
			return 1;
		case JIT_BM_DICT_KEYS:
			if (!dst) {
				return 0;
			}
			*dst = Variant(dict->keys());
			return 1;
		case JIT_BM_DICT_VALUES:
			if (!dst) {
				return 0;
			}
			*dst = Variant(dict->values());
			return 1;
		default:
			return 0;
	}
}

extern "C" int64_t gdjit_packed_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a1;
	(void)p_a2;
	if (!p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	Variant *dst = (Variant *)p_dst;
	int64_t ival = 0;
	double dval = 0.0;
	if (p_kind == JIT_BM_PACKED_RESIZE && !jit_arg_int(p_a0, ival)) {
		return 0;
	}
	switch (base->get_type()) {
		case Variant::PACKED_BYTE_ARRAY: {
			PackedByteArray *arr = VariantInternal::get_byte_array(base);
			if (p_kind == JIT_BM_PACKED_SIZE) {
				if (!dst) { return 0; }
				*dst = Variant(int64_t(arr->size()));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_RESIZE) {
				arr->resize(int(ival));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_APPEND) {
				if (!jit_arg_int(p_a0, ival)) { return 0; }
				arr->push_back(uint8_t(ival));
				return 1;
			}
			return 0;
		}
		case Variant::PACKED_INT32_ARRAY: {
			PackedInt32Array *arr = VariantInternal::get_int32_array(base);
			if (p_kind == JIT_BM_PACKED_SIZE) {
				if (!dst) { return 0; }
				*dst = Variant(int64_t(arr->size()));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_RESIZE) {
				arr->resize(int(ival));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_APPEND) {
				if (!jit_arg_int(p_a0, ival)) { return 0; }
				arr->push_back(int32_t(ival));
				return 1;
			}
			return 0;
		}
		case Variant::PACKED_INT64_ARRAY: {
			PackedInt64Array *arr = VariantInternal::get_int64_array(base);
			if (p_kind == JIT_BM_PACKED_SIZE) {
				if (!dst) { return 0; }
				*dst = Variant(int64_t(arr->size()));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_RESIZE) {
				arr->resize(int(ival));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_APPEND) {
				if (!jit_arg_int(p_a0, ival)) { return 0; }
				arr->push_back(ival);
				return 1;
			}
			return 0;
		}
		case Variant::PACKED_FLOAT32_ARRAY: {
			PackedFloat32Array *arr = VariantInternal::get_float32_array(base);
			if (p_kind == JIT_BM_PACKED_SIZE) {
				if (!dst) { return 0; }
				*dst = Variant(int64_t(arr->size()));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_RESIZE) {
				arr->resize(int(ival));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_APPEND) {
				if (!jit_arg_double(p_a0, dval)) { return 0; }
				arr->push_back(float(dval));
				return 1;
			}
			return 0;
		}
		case Variant::PACKED_FLOAT64_ARRAY: {
			PackedFloat64Array *arr = VariantInternal::get_float64_array(base);
			if (p_kind == JIT_BM_PACKED_SIZE) {
				if (!dst) { return 0; }
				*dst = Variant(int64_t(arr->size()));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_RESIZE) {
				arr->resize(int(ival));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_APPEND) {
				if (!jit_arg_double(p_a0, dval)) { return 0; }
				arr->push_back(dval);
				return 1;
			}
			return 0;
		}
		case Variant::PACKED_STRING_ARRAY: {
			PackedStringArray *arr = VariantInternal::get_string_array(base);
			if (p_kind == JIT_BM_PACKED_SIZE) {
				if (!dst) { return 0; }
				*dst = Variant(int64_t(arr->size()));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_RESIZE) {
				arr->resize(int(ival));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_APPEND) {
				const String *value = nullptr;
				if (!jit_arg_string(p_a0, value)) { return 0; }
				arr->push_back(*value);
				return 1;
			}
			return 0;
		}
		case Variant::PACKED_VECTOR2_ARRAY: {
			PackedVector2Array *arr = VariantInternal::get_vector2_array(base);
			if (p_kind == JIT_BM_PACKED_SIZE) {
				if (!dst) { return 0; }
				*dst = Variant(int64_t(arr->size()));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_RESIZE) {
				arr->resize(int(ival));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_APPEND) {
				Vector2 value;
				if (!jit_arg_vector2(p_a0, value)) { return 0; }
				arr->push_back(value);
				return 1;
			}
			return 0;
		}
		case Variant::PACKED_VECTOR3_ARRAY: {
			PackedVector3Array *arr = VariantInternal::get_vector3_array(base);
			if (p_kind == JIT_BM_PACKED_SIZE) {
				if (!dst) { return 0; }
				*dst = Variant(int64_t(arr->size()));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_RESIZE) {
				arr->resize(int(ival));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_APPEND) {
				Vector3 value;
				if (!jit_arg_vector3(p_a0, value)) { return 0; }
				arr->push_back(value);
				return 1;
			}
			return 0;
		}
		case Variant::PACKED_COLOR_ARRAY: {
			PackedColorArray *arr = VariantInternal::get_color_array(base);
			if (p_kind == JIT_BM_PACKED_SIZE) {
				if (!dst) { return 0; }
				*dst = Variant(int64_t(arr->size()));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_RESIZE) {
				arr->resize(int(ival));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_APPEND) {
				if (!p_a0 || ((const Variant *)p_a0)->get_type() != Variant::COLOR) { return 0; }
				arr->push_back(*VariantInternal::get_color((const Variant *)p_a0));
				return 1;
			}
			return 0;
		}
		case Variant::PACKED_VECTOR4_ARRAY: {
			PackedVector4Array *arr = VariantInternal::get_vector4_array(base);
			if (p_kind == JIT_BM_PACKED_SIZE) {
				if (!dst) { return 0; }
				*dst = Variant(int64_t(arr->size()));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_RESIZE) {
				arr->resize(int(ival));
				return 1;
			}
			if (p_kind == JIT_BM_PACKED_APPEND) {
				if (!p_a0 || ((const Variant *)p_a0)->get_type() != Variant::VECTOR4) { return 0; }
				arr->push_back(*VariantInternal::get_vector4((const Variant *)p_a0));
				return 1;
			}
			return 0;
		}
		default:
			return 0;
	}
}

extern "C" int64_t gdjit_string_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a2;
	if (!p_base) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::STRING) {
		return 0;
	}
	const String &str = *VariantInternal::get_string(base);
	Variant *dst = (Variant *)p_dst;
	switch (p_kind) {
		case JIT_BM_STRING_LENGTH:
			if (!dst) {
				return 0;
			}
			*dst = Variant(int64_t(str.length()));
			return 1;
		case JIT_BM_STRING_IS_EMPTY:
			if (!dst) {
				return 0;
			}
			*dst = Variant(str.is_empty());
			return 1;
		case JIT_BM_STRING_BEGINS_WITH: {
			const String *needle = nullptr;
			if (!jit_arg_string(p_a0, needle) || !dst) {
				return 0;
			}
			*dst = Variant(str.begins_with(*needle));
			return 1;
		}
		case JIT_BM_STRING_ENDS_WITH: {
			const String *needle = nullptr;
			if (!jit_arg_string(p_a0, needle) || !dst) {
				return 0;
			}
			*dst = Variant(str.ends_with(*needle));
			return 1;
		}
		case JIT_BM_STRING_CONTAINS: {
			const String *needle = nullptr;
			if (!jit_arg_string(p_a0, needle) || !dst) {
				return 0;
			}
			*dst = Variant(str.contains(*needle));
			return 1;
		}
		case JIT_BM_STRING_FIND: {
			const String *needle = nullptr;
			if (!jit_arg_string(p_a0, needle) || !dst) {
				return 0;
			}
			int64_t from = 0;
			if (p_a1 && !jit_arg_int(p_a1, from)) {
				return 0;
			}
			*dst = Variant(int64_t(str.find(*needle, int(from))));
			return 1;
		}
		case JIT_BM_STRING_SUBSTR: {
			int64_t from = 0;
			int64_t len = -1;
			if (!jit_arg_int(p_a0, from) || !dst) {
				return 0;
			}
			if (p_a1 && !jit_arg_int(p_a1, len)) {
				return 0;
			}
			*dst = Variant(str.substr(int(from), int(len)));
			return 1;
		}
		case JIT_BM_STRING_REPLACE: {
			const String *what = nullptr;
			const String *with = nullptr;
			if (!jit_arg_string(p_a0, what) || !jit_arg_string(p_a1, with) || !dst) {
				return 0;
			}
			String copy = str;
			*dst = Variant(copy.replace(*what, *with));
			return 1;
		}
		case JIT_BM_STRING_TO_LOWER:
			if (!dst) {
				return 0;
			}
			*dst = Variant(str.to_lower());
			return 1;
		case JIT_BM_STRING_TO_UPPER:
			if (!dst) {
				return 0;
			}
			*dst = Variant(str.to_upper());
			return 1;
		case JIT_BM_STRING_STRIP_EDGES: {
			bool left = true;
			bool right = true;
			if (p_a0 && !jit_arg_bool(p_a0, left)) {
				return 0;
			}
			if (p_a1 && !jit_arg_bool(p_a1, right)) {
				return 0;
			}
			if (!dst) {
				return 0;
			}
			*dst = Variant(str.strip_edges(left, right));
			return 1;
		}
		case JIT_BM_STRING_FORMAT: {
			if (!p_a0 || !dst) {
				return 0;
			}
			String placeholder = "{_}";
			if (p_a1) {
				const String *ph = nullptr;
				if (!jit_arg_string(p_a1, ph)) {
					return 0;
				}
				placeholder = *ph;
			}
			*dst = Variant(str.format(*(const Variant *)p_a0, placeholder));
			return 1;
		}
		default:
			return 0;
	}
}

extern "C" int64_t gdjit_static_method(void *p_dst, void *p_a3, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2) {
	if (!p_dst) {
		return 0;
	}
	Variant *dst = (Variant *)p_dst;
	switch (p_kind) {
		case JIT_BM_STATIC_VEC2_FROM_ANGLE: {
			double angle = 0.0;
			if (!jit_arg_double(p_a0, angle)) {
				return 0;
			}
			*dst = Variant(Vector2::from_angle(real_t(angle)));
			return 1;
		}
		case JIT_BM_STATIC_COLOR_FROM_HSV: {
			double h = 0.0;
			double s = 0.0;
			double v = 0.0;
			double a = 1.0;
			if (!jit_arg_double(p_a0, h) || !jit_arg_double(p_a1, s) || !jit_arg_double(p_a2, v)) {
				return 0;
			}
			if (p_a3 && !jit_arg_double(p_a3, a)) {
				return 0;
			}
			*dst = Variant(Color::from_hsv(float(h), float(s), float(v), float(a)));
			return 1;
		}
		case JIT_BM_STATIC_STRING_CHR: {
			int64_t code = 0;
			if (!jit_arg_int(p_a0, code)) {
				return 0;
			}
			*dst = Variant(String::chr(char32_t(code)));
			return 1;
		}
		default:
			return 0;
	}
}

extern "C" int64_t gdjit_vec2_from_angle(void *p_dst, double p_angle) {
	if (!p_dst) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Vector2::from_angle(real_t(p_angle)));
	return 1;
}

extern "C" int64_t gdjit_color_from_hsv(void *p_dst, double p_h, double p_s, double p_v, double p_a) {
	if (!p_dst) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Color::from_hsv(float(p_h), float(p_s), float(p_v), float(p_a)));
	return 1;
}

extern "C" int64_t gdjit_string_chr(void *p_dst, int64_t p_code) {
	if (!p_dst) {
		return 0;
	}
	*(Variant *)p_dst = Variant(String::chr(char32_t(p_code)));
	return 1;
}

extern "C" int64_t gdjit_dynamic_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2) {
	if (!p_base) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	const Variant::Type bt = base->get_type();
	const bool is_packed = bt >= Variant::PACKED_BYTE_ARRAY && bt <= Variant::PACKED_VECTOR4_ARRAY;
	const auto vec_call = [&](int64_t p_v2_kind, int64_t p_v3_kind) -> int64_t {
		if (bt == Variant::VECTOR2) {
			return gdjit_vec2_method(p_dst, p_base, p_v2_kind, p_a0, p_a1, p_a2);
		}
		if (bt == Variant::VECTOR3) {
			return gdjit_vec3_method(p_dst, p_base, p_v3_kind, p_a0, p_a1, p_a2);
		}
		return 0;
	};
	switch (p_kind) {
		case JIT_DM_LENGTH:
			if (bt == Variant::STRING) {
				return gdjit_string_method(p_dst, p_base, JIT_BM_STRING_LENGTH, p_a0, p_a1, p_a2);
			}
			return vec_call(JIT_BM_VEC2_LENGTH, JIT_BM_VEC3_LENGTH);
		case JIT_DM_HAS:
			if (bt == Variant::ARRAY) {
				return gdjit_array_method(p_dst, p_base, JIT_BM_ARRAY_HAS, p_a0, p_a1, p_a2);
			}
			if (bt == Variant::DICTIONARY) {
				return gdjit_dict_method(p_dst, p_base, JIT_BM_DICT_HAS, p_a0, p_a1, p_a2);
			}
			return 0;
		case JIT_DM_FIND:
			if (bt == Variant::ARRAY) {
				return gdjit_array_method(p_dst, p_base, JIT_BM_ARRAY_FIND, p_a0, p_a1, p_a2);
			}
			if (bt == Variant::STRING) {
				return gdjit_string_method(p_dst, p_base, JIT_BM_STRING_FIND, p_a0, p_a1, p_a2);
			}
			return 0;
		case JIT_DM_CLEAR:
			if (bt == Variant::ARRAY) {
				return gdjit_array_method(p_dst, p_base, JIT_BM_ARRAY_CLEAR, p_a0, p_a1, p_a2);
			}
			if (bt == Variant::DICTIONARY) {
				return gdjit_dict_method(p_dst, p_base, JIT_BM_DICT_CLEAR, p_a0, p_a1, p_a2);
			}
			return 0;
		case JIT_DM_APPEND:
		case JIT_DM_PUSH_BACK:
			if (bt == Variant::ARRAY) {
				return gdjit_array_method(p_dst, p_base, JIT_BM_ARRAY_APPEND, p_a0, p_a1, p_a2);
			}
			if (is_packed) {
				return gdjit_packed_method(p_dst, p_base, JIT_BM_PACKED_APPEND, p_a0, p_a1, p_a2);
			}
			return 0;
		case JIT_DM_POP_BACK:
			return bt == Variant::ARRAY ? gdjit_array_method(p_dst, p_base, JIT_BM_ARRAY_POP_BACK, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_PUSH_FRONT:
			return bt == Variant::ARRAY ? gdjit_array_method(p_dst, p_base, JIT_BM_ARRAY_PUSH_FRONT, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_POP_FRONT:
			return bt == Variant::ARRAY ? gdjit_array_method(p_dst, p_base, JIT_BM_ARRAY_POP_FRONT, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_RESIZE:
			if (bt == Variant::ARRAY) {
				return gdjit_array_method(p_dst, p_base, JIT_BM_ARRAY_RESIZE, p_a0, p_a1, p_a2);
			}
			if (is_packed) {
				return gdjit_packed_method(p_dst, p_base, JIT_BM_PACKED_RESIZE, p_a0, p_a1, p_a2);
			}
			return 0;
		case JIT_DM_GET:
			return bt == Variant::DICTIONARY ? gdjit_dict_method(p_dst, p_base, JIT_BM_DICT_GET, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_ERASE:
			return bt == Variant::DICTIONARY ? gdjit_dict_method(p_dst, p_base, JIT_BM_DICT_ERASE, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_KEYS:
			return bt == Variant::DICTIONARY ? gdjit_dict_method(p_dst, p_base, JIT_BM_DICT_KEYS, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_VALUES:
			return bt == Variant::DICTIONARY ? gdjit_dict_method(p_dst, p_base, JIT_BM_DICT_VALUES, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_IS_EMPTY:
			return bt == Variant::STRING ? gdjit_string_method(p_dst, p_base, JIT_BM_STRING_IS_EMPTY, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_BEGINS_WITH:
			return bt == Variant::STRING ? gdjit_string_method(p_dst, p_base, JIT_BM_STRING_BEGINS_WITH, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_ENDS_WITH:
			return bt == Variant::STRING ? gdjit_string_method(p_dst, p_base, JIT_BM_STRING_ENDS_WITH, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_CONTAINS:
			return bt == Variant::STRING ? gdjit_string_method(p_dst, p_base, JIT_BM_STRING_CONTAINS, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_SUBSTR:
			return bt == Variant::STRING ? gdjit_string_method(p_dst, p_base, JIT_BM_STRING_SUBSTR, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_REPLACE:
			return bt == Variant::STRING ? gdjit_string_method(p_dst, p_base, JIT_BM_STRING_REPLACE, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_TO_LOWER:
			return bt == Variant::STRING ? gdjit_string_method(p_dst, p_base, JIT_BM_STRING_TO_LOWER, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_TO_UPPER:
			return bt == Variant::STRING ? gdjit_string_method(p_dst, p_base, JIT_BM_STRING_TO_UPPER, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_STRIP_EDGES:
			return bt == Variant::STRING ? gdjit_string_method(p_dst, p_base, JIT_BM_STRING_STRIP_EDGES, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_FORMAT:
			return bt == Variant::STRING ? gdjit_string_method(p_dst, p_base, JIT_BM_STRING_FORMAT, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_LENGTH_SQUARED:
			return vec_call(JIT_BM_VEC2_LENGTH_SQUARED, JIT_BM_VEC3_LENGTH_SQUARED);
		case JIT_DM_NORMALIZED:
			return vec_call(JIT_BM_VEC2_NORMALIZED, JIT_BM_VEC3_NORMALIZED);
		case JIT_DM_DOT:
			return vec_call(JIT_BM_VEC2_DOT, JIT_BM_VEC3_DOT);
		case JIT_DM_DISTANCE_TO:
			return vec_call(JIT_BM_VEC2_DISTANCE_TO, JIT_BM_VEC3_DISTANCE_TO);
		case JIT_DM_DISTANCE_SQUARED_TO:
			return vec_call(JIT_BM_VEC2_DISTANCE_SQUARED_TO, JIT_BM_VEC3_DISTANCE_SQUARED_TO);
		case JIT_DM_ANGLE:
			return bt == Variant::VECTOR2 ? gdjit_vec2_method(p_dst, p_base, JIT_BM_VEC2_ANGLE, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_ANGLE_TO:
			return vec_call(JIT_BM_VEC2_ANGLE_TO, JIT_BM_VEC3_ANGLE_TO);
		case JIT_DM_ANGLE_TO_POINT:
			return bt == Variant::VECTOR2 ? gdjit_vec2_method(p_dst, p_base, JIT_BM_VEC2_ANGLE_TO_POINT, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_CROSS:
			return bt == Variant::VECTOR3 ? gdjit_vec3_method(p_dst, p_base, JIT_BM_VEC3_CROSS, p_a0, p_a1, p_a2) : 0;
		case JIT_DM_MOVE_TOWARD:
			return vec_call(JIT_BM_VEC2_MOVE_TOWARD, JIT_BM_VEC3_MOVE_TOWARD);
		case JIT_DM_LERP:
			return vec_call(JIT_BM_VEC2_LERP, JIT_BM_VEC3_LERP);
		default:
			return 0;
	}
}

extern "C" int64_t gdjit_indexed_get(void *p_dst, const void *p_base, const void *p_index, int64_t p_getter) {
	if (!p_dst || !p_base || !p_index || !p_getter) {
		return 0;
	}
	const Variant *idx = (const Variant *)p_index;
	if (idx->get_type() != Variant::INT) {
		return 0;
	}
	typedef void (*Getter)(const Variant *, int64_t, Variant *, bool *);
	bool oob = false;
	reinterpret_cast<Getter>(uintptr_t(p_getter))(reinterpret_cast<const Variant *>(p_base), *VariantInternal::get_int(idx), reinterpret_cast<Variant *>(p_dst), &oob);
	return oob ? 0 : 1;
}

extern "C" int64_t gdjit_indexed_set(void *p_base, const void *p_index, const void *p_value, int64_t p_setter) {
	if (!p_base || !p_index || !p_value || !p_setter) {
		return 0;
	}
	const Variant *idx = (const Variant *)p_index;
	if (idx->get_type() != Variant::INT) {
		return 0;
	}
	typedef void (*Setter)(Variant *, int64_t, const Variant *, bool *);
	bool oob = false;
	reinterpret_cast<Setter>(uintptr_t(p_setter))(reinterpret_cast<Variant *>(p_base), *VariantInternal::get_int(idx), reinterpret_cast<const Variant *>(p_value), &oob);
	return oob ? 0 : 1;
}

extern "C" int64_t gdjit_validated_op(void *p_dst, const void *p_a, const void *p_b, int64_t p_fn) {
	if (!p_dst || !p_a || !p_b || !p_fn) {
		return 0;
	}
	typedef void (*Evaluator)(const Variant *, const Variant *, Variant *);
	reinterpret_cast<Evaluator>(uintptr_t(p_fn))(reinterpret_cast<const Variant *>(p_a), reinterpret_cast<const Variant *>(p_b), reinterpret_cast<Variant *>(p_dst));
	return 1;
}

extern "C" int64_t gdjit_named_get_validated(void *p_dst, const void *p_base, int64_t p_getter) {
	if (!p_dst || !p_base || !p_getter) {
		return 0;
	}
	typedef void (*Getter)(const Variant *, Variant *);
	reinterpret_cast<Getter>(uintptr_t(p_getter))(reinterpret_cast<const Variant *>(p_base), reinterpret_cast<Variant *>(p_dst));
	return 1;
}

extern "C" int64_t gdjit_named_set_validated(void *p_base, const void *p_value, int64_t p_setter) {
	if (!p_base || !p_value || !p_setter) {
		return 0;
	}
	typedef void (*Setter)(Variant *, const Variant *);
	reinterpret_cast<Setter>(uintptr_t(p_setter))(reinterpret_cast<Variant *>(p_base), reinterpret_cast<const Variant *>(p_value));
	return 1;
}

extern "C" int64_t gdjit_named_get(void *p_dst, const void *p_base, const void *p_name) {
	if (!p_dst || !p_base || !p_name) {
		return 0;
	}
	bool valid = false;
	Variant ret = reinterpret_cast<const Variant *>(p_base)->get_named(*reinterpret_cast<const StringName *>(p_name), valid);
	if (!valid) {
		return 0;
	}
	*reinterpret_cast<Variant *>(p_dst) = ret;
	return 1;
}

extern "C" int64_t gdjit_named_set(void *p_base, const void *p_value, const void *p_name, void *p_ctx_v) {
	if (!p_base || !p_value || !p_name) {
		return 0;
	}
	Variant *dst = reinterpret_cast<Variant *>(p_base);
	const Variant *value = reinterpret_cast<const Variant *>(p_value);
	const StringName &name = *reinterpret_cast<const StringName *>(p_name);
	bool valid = false;
	dst->set_named(name, *value, valid);
	if (valid) {
		return 1;
	}
	JITCtx *ctx = reinterpret_cast<JITCtx *>(p_ctx_v);
	if (!ctx) {
		return 0;
	}
	String err_text;
	if (dst->is_read_only()) {
		err_text = "Invalid assignment on read-only value (on base: '" + jit_get_var_type(dst) + "').";
	} else {
		Object *obj = dst->get_validated_object();
		bool read_only_property = false;
		if (obj) {
			read_only_property = ClassDB::has_property(obj->get_class_name(), name) && (ClassDB::get_property_setter(obj->get_class_name(), name) == StringName());
		}
		if (read_only_property) {
			err_text = vformat(R"(Cannot set value into property "%s" (on base "%s") because it is read-only.)", String(name), jit_get_var_type(dst));
		} else {
			err_text = "Invalid assignment of property or key '" + String(name) + "' with value of type '" + jit_get_var_type(value) + "' on a base object of type '" + jit_get_var_type(dst) + "'.";
		}
	}
	return GDScriptMIRJIT::error_exit(ctx, err_text);
}

extern "C" int64_t gdjit_get_member(void *p_dst, void *p_ctx_v, const void *p_name) {
	JITCtx *ctx = (JITCtx *)p_ctx_v;
	if (!p_dst || !ctx || !ctx->instance || !ctx->instance->get_owner() || !p_name) {
		return 0;
	}
	Variant ret;
	if (!ClassDB::get_property(ctx->instance->get_owner(), *reinterpret_cast<const StringName *>(p_name), ret)) {
		return 0;
	}
	*(Variant *)p_dst = ret;
	return 1;
}

extern "C" int64_t gdjit_set_member(void *p_value, void *p_ctx_v, const void *p_name) {
	JITCtx *ctx = (JITCtx *)p_ctx_v;
	if (!p_value || !ctx || !ctx->instance || !ctx->instance->get_owner() || !p_name) {
		return 0;
	}
	bool valid = false;
	ClassDB::set_property(ctx->instance->get_owner(), *reinterpret_cast<const StringName *>(p_name), *reinterpret_cast<const Variant *>(p_value), &valid);
	return valid ? 1 : 0;
}

extern "C" int64_t gdjit_string_format(void *p_dst, const void *p_left, const void *p_right) {
	if (!p_dst || !p_left || !p_right) {
		return 0;
	}
	const Variant *left = (const Variant *)p_left;
	const Variant *right = (const Variant *)p_right;
	if (left->get_type() != Variant::STRING) {
		return 0;
	}
	Variant ret;
	bool valid = false;
	Variant::evaluate(Variant::OP_MODULE, *left, *right, ret, valid);
	if (!valid) {
		return 0;
	}
	*(Variant *)p_dst = ret;
	return 1;
}

extern "C" int64_t gdjit_str_value(void *p_dst, const void *p_arg) {
	Variant *dst = (Variant *)p_dst;
	const Variant *arg = (const Variant *)p_arg;
	if (!dst || !arg) {
		return 0;
	}
	switch (arg->get_type()) {
		case Variant::NIL:
		case Variant::BOOL:
		case Variant::INT:
		case Variant::FLOAT:
		case Variant::STRING:
		case Variant::STRING_NAME: {
			*dst = Variant(arg->operator String());
			return 1;
		}
		default:
			return 0;
	}
}
extern "C" int64_t gdjit_variant_operator(void *p_dst, const void *p_a, const void *p_b, int64_t p_op) {
	Variant *dst = (Variant *)p_dst;
	const Variant *a = (const Variant *)p_a;
	const Variant *b = (const Variant *)p_b;
	if (!dst || !a || !b || p_op < 0 || p_op >= Variant::OP_MAX) {
		return 0;
	}
	const Variant::Operator op = (Variant::Operator)p_op;
	if (op != Variant::OP_DIVIDE && op != Variant::OP_MODULE) {
		Variant::ValidatedOperatorEvaluator op_func = Variant::get_validated_operator_evaluator(op, a->get_type(), b->get_type());
		if (op_func) {
			VariantInternal::initialize(dst, Variant::get_operator_return_type(op, a->get_type(), b->get_type()));
			op_func(a, b, dst);
			return 1;
		}
	}
	Variant ret;
	bool valid = false;
	Variant::evaluate(op, *a, *b, ret, valid);
	if (!valid) {
		return 0;
	}
	*dst = ret;
	return 1;
}
extern "C" int64_t gdjit_loop_osr(void *p_ctx_v, int64_t p_resume_ip) {
	JITCtx *ctx = (JITCtx *)p_ctx_v;
	if (!ctx || !ctx->entry || !ctx->fn || p_resume_ip <= 0) {
		return -1;
	}
	GDScriptMIRJIT *jit = GDScriptMIRJIT::get_singleton();
	if (!jit) {
		return -1;
	}
	GDScriptMIRJIT::Entry *entry = (GDScriptMIRJIT::Entry *)ctx->entry;
	// Retry later until dispatch feedback has enough samples to make tier 2
	// specialization worthwhile; hot loops made of fast paths collect none.
	if (entry->samples_total.load(std::memory_order_relaxed) < 200000) {
		return 0;
	}
	if (!jit->build_tier2_for_osr(entry, ctx->fn)) {
		return -1;
	}
	if (entry->tier2_state.load(std::memory_order_acquire) != 2 || !entry->tier2_code) {
		return -1;
	}
	ctx->osr_ip = int(p_resume_ip);
	typedef JITResult (*NativeFn)(void *);
	JITResult result = reinterpret_cast<NativeFn>(entry->tier2_code)(ctx);
	ctx->osr_ip = 0;
	if (result == JITResult::Deopt) {
		entry->tier2_deopts.fetch_add(1, std::memory_order_relaxed);
		return 2;
	}
	return 1;
}
extern "C" int64_t gdjit_array_or_dict_size(void *p_dst, const void *p_base) {
	const Variant *base = (const Variant *)p_base;
	if (!p_dst || !base) {
		return false;
	}
	if (base->get_type() == Variant::ARRAY) {
		*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_array(base)->size()));
		return true;
	}
	if (base->get_type() == Variant::DICTIONARY) {
		*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_dictionary(base)->size()));
		return true;
	}
	switch (base->get_type()) {
		case Variant::PACKED_BYTE_ARRAY:
			*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_byte_array(base)->size()));
			return true;
		case Variant::PACKED_INT32_ARRAY:
			*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_int32_array(base)->size()));
			return true;
		case Variant::PACKED_INT64_ARRAY:
			*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_int64_array(base)->size()));
			return true;
		case Variant::PACKED_FLOAT32_ARRAY:
			*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_float32_array(base)->size()));
			return true;
		case Variant::PACKED_FLOAT64_ARRAY:
			*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_float64_array(base)->size()));
			return true;
		case Variant::PACKED_STRING_ARRAY:
			*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_string_array(base)->size()));
			return true;
		case Variant::PACKED_VECTOR2_ARRAY:
			*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_vector2_array(base)->size()));
			return true;
		case Variant::PACKED_VECTOR3_ARRAY:
			*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_vector3_array(base)->size()));
			return true;
		case Variant::PACKED_COLOR_ARRAY:
			*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_color_array(base)->size()));
			return true;
		case Variant::PACKED_VECTOR4_ARRAY:
			*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_vector4_array(base)->size()));
			return true;
		default:
			return false;
	}
}
extern "C" int64_t gdjit_string_length(void *p_dst, const void *p_base) {
	const Variant *base = (const Variant *)p_base;
	if (!p_dst || !base || base->get_type() != Variant::STRING) {
		return false;
	}
	*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_string(base)->length()));
	return true;
}
extern "C" int64_t gdjit_array_size(void *p_dst, const void *p_base) {
	const Variant *base = (const Variant *)p_base;
	if (!p_dst || !base || base->get_type() != Variant::ARRAY) {
		return false;
	}
	*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_array(base)->size()));
	return true;
}
extern "C" int64_t gdjit_dict_size(void *p_dst, const void *p_base) {
	const Variant *base = (const Variant *)p_base;
	if (!p_dst || !base || base->get_type() != Variant::DICTIONARY) {
		return false;
	}
	*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_dictionary(base)->size()));
	return true;
}
extern "C" int64_t gdjit_string_equal(const void *p_a, const void *p_b) {
	const Variant *a = (const Variant *)p_a;
	const Variant *b = (const Variant *)p_b;
	if (!a || !b || a->get_type() != Variant::STRING || b->get_type() != Variant::STRING) {
		return false;
	}
	return *VariantInternal::get_string(a) == *VariantInternal::get_string(b);
}
extern "C" int64_t gdjit_dict_set_missing(void *p_base, void *p_key, void *p_value) {
	Variant *base = (Variant *)p_base;
	const Variant *key = (const Variant *)p_key;
	const Variant *value = (const Variant *)p_value;
	if (!base || !key || !value || base->get_type() != Variant::DICTIONARY) {
		return false;
	}
	Dictionary *dict = VariantInternal::get_dictionary(base);
	if (!dict || dict->is_typed() || dict->is_read_only()) {
		return false;
	}
	(*dict)[*key] = *value;
	return true;
}

extern "C" int64_t gdjit_validated_bind_call(const void *p_method_v, void *p_receiver, const void *p_args, int64_t p_argc, Variant *p_dst) {
	(void)p_argc;
	const MethodBind *method = (const MethodBind *)p_method_v;
	Object *obj = (Object *)p_receiver;
	if (!method || !obj || !obj->is_class(method->get_instance_class())) {
		return false;
	}
	method->validated_call(obj, (const Variant **)p_args, p_dst);
	return true;
}
extern "C" int64_t gdjit_vec2_rotated(void *p_dst, void *p_base, double p_angle) {
	Variant *dst = (Variant *)p_dst;
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::VECTOR2) {
		return false;
	}
	const Vector2 v = *VariantInternal::get_vector2(base);
	*dst = v.rotated(p_angle);
	return true;
}
extern "C" int64_t gdjit_string_add(void *p_dst, void *p_a, void *p_b) {
	Variant *dst = (Variant *)p_dst;
	const Variant *a = (const Variant *)p_a;
	const Variant *b = (const Variant *)p_b;
	Variant result;
	bool valid = false;
	Variant::evaluate(Variant::OP_ADD, *a, *b, result, valid);
	if (!valid) {
		return false;
	}
	*dst = result;
	return true;
}
extern "C" void gdjit_feedback_miss(void *p_ctx_v, int64_t p_ip) {
	JITCtx *p_ctx = (JITCtx *)p_ctx_v;
	GDScriptMIRJIT *jit = GDScriptMIRJIT::get_singleton();
	GDScriptMIRJIT::Entry *entry = p_ctx ? (GDScriptMIRJIT::Entry *)p_ctx->entry : nullptr;
	if (!jit || !jit->feedback_enabled.load(std::memory_order_relaxed) || !p_ctx || !entry || !entry->feedback || 0 > p_ip || p_ip >= entry->feedback_size) {
		return;
	}
	GDScriptMIRJIT::SiteFeedback &fb = entry->feedback[p_ip];
	fb.total.fetch_add(1, std::memory_order_relaxed);
	fb.mask.fetch_or(uint64_t(1) << 63, std::memory_order_relaxed);
}
int64_t GDScriptMIRJIT::dispatch(JITCtx *p_ctx, int64_t p_kind, int64_t p_args_id, int64_t p_bytecode_ip, int64_t p_extra, int64_t p_extra2) {
	JITCtx *ctx = p_ctx;
	if (ctx && ctx->entry) {
		GDScriptMIRJIT *jit = get_singleton();
		if (jit && jit->feedback_enabled.load(std::memory_order_relaxed)) {
			jit->maybe_build_tier2((GDScriptMIRJIT::Entry *)ctx->entry, ctx->fn);
		}
	}
	GDScriptFunction *fn = ctx->fn;

	const Vector<int32_t> *args_ptr = nullptr;
	if (ctx->call_arg_lists && p_args_id >= 0 && p_args_id < (int64_t)ctx->call_arg_lists->size()) {
		args_ptr = &(*ctx->call_arg_lists)[(int)p_args_id];
	}

	auto word_at = [&](int n, int32_t &r_word) -> bool {
		if (!args_ptr || n < 0 || n >= args_ptr->size()) {
			return false;
		}
		r_word = (*args_ptr)[n];
		return true;
	};
	auto getv = [&](int n, Variant *&r_var) -> bool {
		int32_t w = 0;
		if (!word_at(n, w)) {
			return false;
		}
		r_var = resolve_addr(ctx, w);
		return r_var != nullptr;
	};

	// Inline-only kinds without a bytecode opcode.
	if (p_kind == JIT_KIND_INLINE_PREPARE || p_kind == JIT_KIND_INLINE_FINISH || p_kind == JIT_KIND_INLINE_DEOPT_RESUME || p_kind == JIT_KIND_INLINE_PREPARE_ONLY) {
		ctx->deopt_ip = (int)p_bytecode_ip;
		if (!args_ptr) {
			return 0;
		}
		if (p_kind == JIT_KIND_INLINE_PREPARE) {
			return inline_prepare(ctx, args_ptr->ptr(), args_ptr->size(), p_extra, p_extra2);
		} else if (p_kind == JIT_KIND_INLINE_PREPARE_ONLY) {
			return inline_prepare(ctx, args_ptr->ptr(), args_ptr->size(), p_extra, p_extra2, true);
		} else if (p_kind == JIT_KIND_INLINE_FINISH) {
			return inline_finish(ctx, args_ptr->ptr(), args_ptr->size(), p_extra, p_extra2);
		}
		return inline_deopt_resume(ctx, args_ptr->ptr(), args_ptr->size(), p_extra, p_extra2);
	}
	if (p_kind == JIT_KIND_INLINE_GUARD_PREPARE) {
		// Fused super-guard + prepare: 2 = resolved target mismatch
		// (lifter falls through to the normal dispatch call), 0 = deopt.
		if (!args_ptr || args_ptr->size() < 2) {
			ctx->deopt_ip = (int)p_bytecode_ip;
			return 0;
		}
		GDScriptFunction *target = (GDScriptFunction *)(uintptr_t)p_extra;
		const int name_idx = (*args_ptr)[0];
		GDScript *gds = fn->get_script();
		GDScriptFunction *resolved = nullptr;
		if (gds && target && name_idx >= 0 && name_idx < fn->_global_names_count) {
			const StringName &name = fn->_global_names_ptr[name_idx];
			while (gds->base.ptr()) {
				gds = gds->base.ptr();
				HashMap<StringName, GDScriptFunction *>::ConstIterator it = gds->member_functions.find(name);
				if (it) {
					resolved = it->value;
					break;
				}
			}
		}
		if (resolved != target) {
			return 2;
		}
		const int64_t prepared = inline_prepare(ctx, args_ptr->ptr() + 1, args_ptr->size() - 1, p_extra, p_extra2);
		if (!prepared) {
			ctx->deopt_ip = (int)p_bytecode_ip;
		}
		return prepared;
	}
	if (p_kind == JIT_KIND_CALL_SELF_RESOLVE) {
		int32_t name_idx = 0;
		GDScriptFunction *target = (GDScriptFunction *)(uintptr_t)p_extra;
		if (!ctx->instance || !target || !word_at(0, name_idx) || name_idx < 0 || name_idx >= fn->_global_names_count) {
			return 0;
		}
		const StringName &name = fn->_global_names_ptr[name_idx];
		// Super resolution walks the defining script's base chain
		// (gdscript_vm.cpp CALL_SELF_BASE), independent of the instance.
		GDScript *gds = fn->get_script();
		if (!gds) {
			return 0;
		}
		while (gds->base.ptr()) {
			gds = gds->base.ptr();
			HashMap<StringName, GDScriptFunction *>::ConstIterator it = gds->member_functions.find(name);
			if (it) {
				return it->value == target ? 1 : 0;
			}
		}
		return 0;
	}

	if (p_kind == JIT_KIND_OUTLINED_GUARD) {
		static thread_local int guardchk2_prints = 0;
		static thread_local int gchk3_prints = 0;
		// 1 iff the instance script is exactly the expected script
		// (p_extra); the lifter already resolved the target for that
		// script, so script identity alone guards the outlined call.
		if (!ctx->instance) {
			return 0;
		}
		GDScript *want = (GDScript *)(uintptr_t)p_extra;
		return ctx->instance->script.ptr() == want ? 1 : 0;
	}
	switch ((int)p_kind) {
		case GDScriptFunction::OPCODE_OPERATOR: {
			JIT_GETV(a, 0);
			JIT_GETV(b, 1);
			JIT_GETV(dst, 2);
			JIT_WORD(op_word, 3);
			if (op_word < 0 || op_word >= Variant::OP_MAX) {
				JIT_DEOPT;
			}
			const Variant::Operator op = (Variant::Operator)op_word;
			if (op != Variant::OP_DIVIDE && op != Variant::OP_MODULE) {
				Variant::ValidatedOperatorEvaluator op_func = Variant::get_validated_operator_evaluator(op, a->get_type(), b->get_type());
				if (op_func) {
					const Variant::Type ret_type = Variant::get_operator_return_type(op, a->get_type(), b->get_type());
					VariantInternal::initialize(dst, ret_type);
					op_func(a, b, dst);
					record_feedback(ctx, int(p_bytecode_ip), int(ret_type), int(a->get_type()));
					return 1;
				}
			}
			bool valid = false;
			Variant ret;
			Variant::evaluate(op, *a, *b, ret, valid);
			if (!valid) {
				JIT_DEOPT;
			}
			*dst = ret;
			record_feedback(ctx, int(p_bytecode_ip), int(dst->get_type()), int(a->get_type()));
			return 1;
		}
		case GDScriptFunction::OPCODE_OPERATOR_VALIDATED: {
			JIT_GETV(a, 0);
			JIT_GETV(b, 1);
			JIT_GETV(dst, 2);
			JIT_WORD(op_idx, 3);
			if (op_idx < 0 || op_idx >= fn->_operator_funcs_count) {
				JIT_DEOPT;
			}
			fn->_operator_funcs_ptr[op_idx](a, b, dst);
			record_feedback(ctx, int(p_bytecode_ip), int(dst->get_type()), int(a->get_type()));
			return 1;
		}
		case GDScriptFunction::OPCODE_TYPE_TEST_BUILTIN: {
			JIT_GETV(dst, 0);
			JIT_GETV(value, 1);
			JIT_WORD(type_word, 2);
			if (type_word < 0 || type_word >= Variant::VARIANT_MAX) {
				JIT_DEOPT;
			}
			*dst = value->get_type() == (Variant::Type)type_word;
			return 1;
		}
		case GDScriptFunction::OPCODE_TYPE_TEST_ARRAY: {
			JIT_GETV(dst, 0);
			JIT_GETV(value, 1);
			JIT_GETV(script_type, 2);
			JIT_WORD(type_word, 3);
			JIT_WORD(native_idx, 4);
			if (type_word < 0 || type_word >= Variant::VARIANT_MAX || native_idx < 0 || native_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			bool result = false;
			if (value->get_type() == Variant::ARRAY) {
				Array *array = VariantInternal::get_array(value);
				result = array->get_typed_builtin() == (uint32_t)type_word && array->get_typed_class_name() == fn->_global_names_ptr[native_idx] && array->get_typed_script() == *script_type;
			}
			*dst = result;
			return 1;
		}
		case GDScriptFunction::OPCODE_TYPE_TEST_DICTIONARY: {
			JIT_GETV(dst, 0);
			JIT_GETV(value, 1);
			JIT_GETV(key_script_type, 2);
			JIT_WORD(key_type_word, 4);
			JIT_WORD(key_native_idx, 5);
			JIT_GETV(value_script_type, 3);
			JIT_WORD(value_type_word, 6);
			JIT_WORD(value_native_idx, 7);
			if (key_type_word < 0 || key_type_word >= Variant::VARIANT_MAX || value_type_word < 0 || value_type_word >= Variant::VARIANT_MAX || key_native_idx < 0 || key_native_idx >= fn->_global_names_count || value_native_idx < 0 || value_native_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			bool result = false;
			if (value->get_type() == Variant::DICTIONARY) {
				Dictionary *dictionary = VariantInternal::get_dictionary(value);
				result = dictionary->get_typed_key_builtin() == (uint32_t)key_type_word && dictionary->get_typed_key_class_name() == fn->_global_names_ptr[key_native_idx] && dictionary->get_typed_key_script() == *key_script_type &&
						dictionary->get_typed_value_builtin() == (uint32_t)value_type_word && dictionary->get_typed_value_class_name() == fn->_global_names_ptr[value_native_idx] && dictionary->get_typed_value_script() == *value_script_type;
			}
			*dst = result;
			return 1;
		}
		case GDScriptFunction::OPCODE_TYPE_TEST_NATIVE: {
			JIT_GETV(dst, 0);
			JIT_GETV(value, 1);
			JIT_WORD(native_idx, 2);
			if (native_idx < 0 || native_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			bool was_freed = false;
			Object *object = value->get_validated_object_with_check(was_freed);
			if (was_freed) {
				JIT_DEOPT;
			}
			*dst = object && object->is_class(fn->_global_names_ptr[native_idx]);
			return 1;
		}
		case GDScriptFunction::OPCODE_TYPE_TEST_SCRIPT: {
			JIT_GETV(dst, 0);
			JIT_GETV(value, 1);
			JIT_GETV(type, 2);
			Script *script_type = Object::cast_to<Script>(type->operator Object *());
			if (!script_type) {
				JIT_DEOPT;
			}
			bool was_freed = false;
			Object *object = value->get_validated_object_with_check(was_freed);
			if (was_freed) {
				JIT_DEOPT;
			}
			bool result = false;
			if (object && object->get_script_instance()) {
				Script *script_ptr = object->get_script_instance()->get_script();
				while (script_ptr) {
					if (script_ptr == script_type) {
						result = true;
						break;
					}
					script_ptr = script_ptr->get_base_script().ptr();
				}
			}
			*dst = result;
			return 1;
		}

		case GDScriptFunction::OPCODE_SET_KEYED: {
			JIT_GETV(dst, 0);
			JIT_GETV(index, 1);
			JIT_GETV(value, 2);
			bool valid = false;
			Variant::VariantSetError err_code = Variant::SET_OK;
			dst->set(*index, *value, &valid, &err_code);
			if (!valid) {
				String err_text;
				if (dst->is_read_only()) {
					err_text = "Invalid assignment on read-only value (on base: '" + jit_get_var_type(dst) + "').";
				} else {
					Object *obj = dst->get_validated_object();
					String v = index->operator String();
					bool read_only_property = false;
					if (obj) {
						read_only_property = ClassDB::has_property(obj->get_class_name(), v) && (ClassDB::get_property_setter(obj->get_class_name(), v) == StringName());
					}
					if (read_only_property) {
						err_text = vformat(R"(Cannot set value into property "%s" (on base "%s") because it is read-only.)", v, jit_get_var_type(dst));
					} else {
						if (!v.is_empty()) {
							v = "'" + v + "'";
						} else {
							v = "of type '" + jit_get_var_type(index) + "'";
						}
						err_text = "Invalid assignment of property or key " + v + " with value of type '" + jit_get_var_type(value) + "' on a base object of type '" + jit_get_var_type(dst) + "'.";
						if (err_code == Variant::VariantSetError::SET_INDEXED_ERR) {
							err_text = "Invalid assignment of index " + v + " (on base: '" + jit_get_var_type(dst) + "') with value of type '" + jit_get_var_type(value) + "'.";
						}
					}
				}
				return error_exit(ctx, err_text);
			}
			record_feedback(ctx, int(p_bytecode_ip), int(dst->get_type()), -1);
			return 1;
		}
		case GDScriptFunction::OPCODE_SET_KEYED_VALIDATED: {
			JIT_GETV(dst, 0);
			JIT_GETV(index, 1);
			JIT_GETV(value, 2);
			JIT_WORD(setter_idx, 3);
			if (setter_idx < 0 || setter_idx >= fn->_keyed_setters_count) {
				JIT_DEOPT;
			}
			bool valid = false;
			fn->_keyed_setters_ptr[setter_idx](dst, index, value, &valid);
			if (!valid) {
				String err_text;
				if (dst->is_read_only()) {
					err_text = "Invalid assignment on read-only value (on base: '" + jit_get_var_type(dst) + "').";
				} else {
					String v = index->operator String();
					if (!v.is_empty()) {
						v = "'" + v + "'";
					} else {
						v = "of type '" + jit_get_var_type(index) + "'";
					}
					err_text = "Invalid assignment of property or key " + v + " with value of type '" + jit_get_var_type(value) + "' on a base object of type '" + jit_get_var_type(dst) + "'.";
				}
				return error_exit(ctx, err_text);
			}
			return 1;
		}
		case GDScriptFunction::OPCODE_SET_INDEXED_VALIDATED: {
			JIT_GETV(dst, 0);
			JIT_GETV(index, 1);
			JIT_GETV(value, 2);
			JIT_WORD(setter_idx, 3);
			if (setter_idx < 0 || setter_idx >= fn->_indexed_setters_count || index->get_type() != Variant::INT) {
				JIT_DEOPT;
			}
			bool oob = false;
			fn->_indexed_setters_ptr[setter_idx](dst, *VariantInternal::get_int(index), value, &oob);
			if (oob) {
				String err_text;
				if (dst->is_read_only()) {
					err_text = "Invalid assignment on read-only value (on base: '" + jit_get_var_type(dst) + "').";
				} else {
					String v = index->operator String();
					if (!v.is_empty()) {
						v = "'" + v + "'";
					} else {
						v = "of type '" + jit_get_var_type(index) + "'";
					}
					err_text = "Out of bounds set index " + v + " (on base: '" + jit_get_var_type(dst) + "')";
				}
				return error_exit(ctx, err_text);
			}
			return 1;
		}
		case GDScriptFunction::OPCODE_GET_KEYED: {
			JIT_GETV(src, 0);
			JIT_GETV(index, 1);
			JIT_GETV(dst, 2);
			bool valid = false;
			Variant ret = src->get(*index, &valid);
			if (!valid) {
				JIT_DEOPT;
			}
			*dst = ret;
			record_feedback(ctx, int(p_bytecode_ip), int(src->get_type()), -1);
			return 1;
		}
		case GDScriptFunction::OPCODE_GET_KEYED_VALIDATED: {
			JIT_GETV(src, 0);
			JIT_GETV(key, 1);
			JIT_GETV(dst, 2);
			JIT_WORD(getter_idx, 3);
			if (getter_idx < 0 || getter_idx >= fn->_keyed_getters_count) {
				JIT_DEOPT;
			}
			bool valid = false;
			Variant ret;
			fn->_keyed_getters_ptr[getter_idx](src, key, &ret, &valid);
			if (!valid) {
				JIT_DEOPT;
			}
			*dst = ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED: {
			JIT_GETV(src, 0);
			JIT_GETV(index, 1);
			JIT_GETV(dst, 2);
			JIT_WORD(getter_idx, 3);
			if (getter_idx < 0 || getter_idx >= fn->_indexed_getters_count || index->get_type() != Variant::INT) {
				JIT_DEOPT;
			}
			Variant ret;
			bool oob = false;
			fn->_indexed_getters_ptr[getter_idx](src, *VariantInternal::get_int(index), &ret, &oob);
			if (oob) {
				JIT_DEOPT;
			}
			*dst = ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_SET_NAMED: {
			JIT_GETV(dst, 0);
			JIT_GETV(value, 1);
			JIT_WORD(name_idx, 2);
			if (name_idx < 0 || name_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			bool valid = false;
			dst->set_named(fn->_global_names_ptr[name_idx], *value, valid);
			if (!valid) {
				String err_text;
				if (dst->is_read_only()) {
					err_text = "Invalid assignment on read-only value (on base: '" + jit_get_var_type(dst) + "').";
				} else {
					Object *obj = dst->get_validated_object();
					bool read_only_property = false;
					if (obj) {
						read_only_property = ClassDB::has_property(obj->get_class_name(), fn->_global_names_ptr[name_idx]) && (ClassDB::get_property_setter(obj->get_class_name(), fn->_global_names_ptr[name_idx]) == StringName());
					}
					if (read_only_property) {
						err_text = vformat(R"(Cannot set value into property "%s" (on base "%s") because it is read-only.)", String(fn->_global_names_ptr[name_idx]), jit_get_var_type(dst));
					} else {
						err_text = "Invalid assignment of property or key '" + String(fn->_global_names_ptr[name_idx]) + "' with value of type '" + jit_get_var_type(value) + "' on a base object of type '" + jit_get_var_type(dst) + "'.";
					}
				}
				return error_exit(ctx, err_text);
			}
			return 1;
		}
		case GDScriptFunction::OPCODE_SET_NAMED_VALIDATED: {
			JIT_GETV(dst, 0);
			JIT_GETV(value, 1);
			JIT_WORD(setter_idx, 2);
			if (setter_idx < 0 || setter_idx >= fn->_setters_count) {
				JIT_DEOPT;
			}
			fn->_setters_ptr[setter_idx](dst, value);
			return 1;
		}
		case GDScriptFunction::OPCODE_GET_NAMED: {
			JIT_GETV(src, 0);
			JIT_GETV(dst, 1);
			JIT_WORD(name_idx, 2);
			if (name_idx < 0 || name_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			bool valid = false;
			Variant ret = src->get_named(fn->_global_names_ptr[name_idx], valid);
			if (!valid) {
				JIT_DEOPT;
			}
			*dst = ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_GET_NAMED_VALIDATED: {
			JIT_GETV(src, 0);
			JIT_GETV(dst, 1);
			JIT_WORD(getter_idx, 2);
			if (getter_idx < 0 || getter_idx >= fn->_getters_count) {
				JIT_DEOPT;
			}
			fn->_getters_ptr[getter_idx](src, dst);
			return 1;
		}
		case GDScriptFunction::OPCODE_SET_MEMBER: {
			JIT_GETV(src, 0);
			JIT_WORD(name_idx, 1);
			if (!ctx->instance || !ctx->instance->owner || name_idx < 0 || name_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			bool valid = false;
			ClassDB::set_property(ctx->instance->owner, fn->_global_names_ptr[name_idx], *src, &valid);
			if (!valid) {
				JIT_DEOPT;
			}
			return 1;
		}
		case GDScriptFunction::OPCODE_GET_MEMBER: {
			JIT_GETV(dst, 0);
			JIT_WORD(name_idx, 1);
			if (!ctx->instance || !ctx->instance->owner || name_idx < 0 || name_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			Variant ret;
			if (!ClassDB::get_property(ctx->instance->owner, fn->_global_names_ptr[name_idx], ret)) {
				JIT_DEOPT;
			}
			*dst = ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_SET_STATIC_VARIABLE: {
			JIT_GETV(value, 0);
			JIT_GETV(var_class, 1);
			JIT_WORD(var_idx, 2);
			GDScript *gdscript = Object::cast_to<GDScript>(var_class->operator Object *());
			if (!gdscript || var_idx < 0 || var_idx >= gdscript->static_variables.size()) {
				JIT_DEOPT;
			}
			gdscript->static_variables.write[var_idx] = *value;
			return 1;
		}
		case GDScriptFunction::OPCODE_GET_STATIC_VARIABLE: {
			JIT_GETV(target, 0);
			JIT_GETV(var_class, 1);
			JIT_WORD(var_idx, 2);
			GDScript *gdscript = Object::cast_to<GDScript>(var_class->operator Object *());
			if (!gdscript || var_idx < 0 || var_idx >= gdscript->static_variables.size()) {
				JIT_DEOPT;
			}
			*target = gdscript->static_variables[var_idx];
			return 1;
		}

		case GDScriptFunction::OPCODE_ASSIGN: {
			JIT_GETV(dst, 0);
			JIT_GETV(src, 1);
			*dst = *src;
			return 1;
		}
		case GDScriptFunction::OPCODE_ASSIGN_NULL: {
			JIT_GETV(dst, 0);
			*dst = Variant();
			return 1;
		}
		case GDScriptFunction::OPCODE_ASSIGN_TRUE: {
			JIT_GETV(dst, 0);
			*dst = true;
			return 1;
		}
		case GDScriptFunction::OPCODE_ASSIGN_FALSE: {
			JIT_GETV(dst, 0);
			*dst = false;
			return 1;
		}
		case GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN: {
			JIT_GETV(dst, 0);
			JIT_GETV(src, 1);
			JIT_WORD(type_word, 2);
			if (type_word < 0 || type_word >= Variant::VARIANT_MAX) {
				JIT_DEOPT;
			}
			const Variant::Type var_type = (Variant::Type)type_word;
			if (src->get_type() != var_type) {
				if (!Variant::can_convert_strict(src->get_type(), var_type)) {
					JIT_DEOPT;
				}
				Callable::CallError ce;
				Variant ret;
				const Variant *src_ptr = src;
				Variant::construct(var_type, ret, &src_ptr, 1, ce);
				if (ce.error != Callable::CallError::CALL_OK) {
					JIT_DEOPT;
				}
				*dst = ret;
			} else {
				*dst = *src;
			}
			return 1;
		}
		case GDScriptFunction::OPCODE_ASSIGN_TYPED_ARRAY: {
			JIT_GETV(dst, 0);
			JIT_GETV(src, 1);
			JIT_GETV(script_type, 2);
			JIT_WORD(type_word, 3);
			JIT_WORD(native_idx, 4);
			if (type_word < 0 || type_word >= Variant::VARIANT_MAX || native_idx < 0 || native_idx >= fn->_global_names_count || src->get_type() != Variant::ARRAY) {
				JIT_DEOPT;
			}
			Array *array = VariantInternal::get_array(src);
			if (array->get_typed_builtin() != (uint32_t)type_word || array->get_typed_class_name() != fn->_global_names_ptr[native_idx] || array->get_typed_script() != *script_type) {
				JIT_DEOPT;
			}
			*dst = *src;
			return 1;
		}
		case GDScriptFunction::OPCODE_ASSIGN_TYPED_DICTIONARY: {
			JIT_GETV(dst, 0);
			JIT_GETV(src, 1);
			JIT_GETV(key_script_type, 2);
			JIT_WORD(key_type_word, 4);
			JIT_WORD(key_native_idx, 5);
			JIT_GETV(value_script_type, 3);
			JIT_WORD(value_type_word, 6);
			JIT_WORD(value_native_idx, 7);
			if (key_type_word < 0 || key_type_word >= Variant::VARIANT_MAX || value_type_word < 0 || value_type_word >= Variant::VARIANT_MAX || key_native_idx < 0 || key_native_idx >= fn->_global_names_count || value_native_idx < 0 || value_native_idx >= fn->_global_names_count || src->get_type() != Variant::DICTIONARY) {
				JIT_DEOPT;
			}
			Dictionary *dictionary = VariantInternal::get_dictionary(src);
			if (dictionary->get_typed_key_builtin() != (uint32_t)key_type_word || dictionary->get_typed_key_class_name() != fn->_global_names_ptr[key_native_idx] || dictionary->get_typed_key_script() != *key_script_type ||
					dictionary->get_typed_value_builtin() != (uint32_t)value_type_word || dictionary->get_typed_value_class_name() != fn->_global_names_ptr[value_native_idx] || dictionary->get_typed_value_script() != *value_script_type) {
				JIT_DEOPT;
			}
			*dst = *src;
			return 1;
		}
		case GDScriptFunction::OPCODE_ASSIGN_TYPED_NATIVE: {
			JIT_GETV(dst, 0);
			JIT_GETV(src, 1);
			JIT_GETV(type, 2);
			GDScriptNativeClass *nc = Object::cast_to<GDScriptNativeClass>(type->operator Object *());
			if (!nc) {
				JIT_DEOPT;
			}
			if (src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL) {
				JIT_DEOPT;
			}
			if (src->get_type() == Variant::OBJECT) {
				bool was_freed = false;
				Object *src_obj = src->get_validated_object_with_check(was_freed);
				if ((src_obj == nullptr && was_freed) || (src_obj && !src_obj->is_class(nc->get_name()))) {
					JIT_DEOPT;
				}
			}
			*dst = *src;
			return 1;
		}
		case GDScriptFunction::OPCODE_ASSIGN_TYPED_SCRIPT: {
			JIT_GETV(dst, 0);
			JIT_GETV(src, 1);
			JIT_GETV(type, 2);
			Script *base_type = Object::cast_to<Script>(type->operator Object *());
			if (!base_type) {
				JIT_DEOPT;
			}
			if (src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL) {
				JIT_DEOPT;
			}
			if (src->get_type() == Variant::OBJECT) {
				bool was_freed = false;
				Object *val_obj = src->get_validated_object_with_check(was_freed);
				if (!val_obj && was_freed) {
					JIT_DEOPT;
				}
				if (val_obj) {
					ScriptInstance *scr_inst = val_obj->get_script_instance();
					if (!scr_inst) {
						JIT_DEOPT;
					}
					Script *src_type = scr_inst->get_script();
					bool valid_type = false;
					while (src_type) {
						if (src_type == base_type) {
							valid_type = true;
							break;
						}
						src_type = src_type->get_base_script().ptr();
					}
					if (!valid_type) {
						JIT_DEOPT;
					}
				}
			}
			*dst = *src;
			return 1;
		}
		case GDScriptFunction::OPCODE_CAST_TO_BUILTIN: {
			JIT_GETV(src, 0);
			JIT_GETV(dst, 1);
			JIT_WORD(type_word, 2);
			if (type_word < 0 || type_word >= Variant::VARIANT_MAX) {
				JIT_DEOPT;
			}
			if (src->operator Object *() && !src->get_validated_object()) {
				JIT_DEOPT;
			}
			const Variant::Type to_type = (Variant::Type)type_word;
			Callable::CallError err;
			Variant ret;
			const Variant *src_ptr = src;
			Variant::construct(to_type, ret, &src_ptr, 1, err);
			if (err.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			*dst = ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_CAST_TO_NATIVE: {
			JIT_GETV(src, 0);
			JIT_GETV(dst, 1);
			JIT_GETV(to_type, 2);
			GDScriptNativeClass *nc = Object::cast_to<GDScriptNativeClass>(to_type->operator Object *());
			if (!nc) {
				JIT_DEOPT;
			}
			if ((src->operator Object *() && !src->get_validated_object()) || (src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL)) {
				JIT_DEOPT;
			}
			Object *src_obj = src->operator Object *();
			if (src_obj && !src_obj->is_class(nc->get_name())) {
				*dst = Variant();
			} else {
				*dst = *src;
			}
			return 1;
		}
		case GDScriptFunction::OPCODE_CAST_TO_SCRIPT: {
			JIT_GETV(src, 0);
			JIT_GETV(dst, 1);
			JIT_GETV(to_type, 2);
			Script *base_type = Object::cast_to<Script>(to_type->operator Object *());
			if (!base_type) {
				JIT_DEOPT;
			}
			if ((src->operator Object *() && !src->get_validated_object()) || (src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL)) {
				JIT_DEOPT;
			}
			bool valid_cast = false;
			if (src->get_type() != Variant::NIL && src->operator Object *() != nullptr) {
				ScriptInstance *scr_inst = src->operator Object *()->get_script_instance();
				if (scr_inst) {
					Script *src_type = scr_inst->get_script();
					while (src_type) {
						if (src_type == base_type) {
							valid_cast = true;
							break;
						}
						src_type = src_type->get_base_script().ptr();
					}
				}
			}
			if (valid_cast) {
				*dst = *src;
			} else {
				*dst = Variant();
			}
			return 1;
		}

		case GDScriptFunction::OPCODE_CONSTRUCT: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(type_word, 1);
			if (argc_word < 0 || type_word < 0 || type_word >= Variant::VARIANT_MAX) {
				JIT_DEOPT;
			}
			JIT_IARG(dst, argc_word);
			Callable::CallError err;
			Variant ret;
			Variant::construct((Variant::Type)type_word, ret, (const Variant **)ctx->instruction_args, (int)argc_word, err);
			if (err.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			*dst = ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_CONSTRUCT_VALIDATED: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(ctor_idx, 1);
			if (argc_word < 0 || ctor_idx < 0 || ctor_idx >= fn->_constructors_count) {
				JIT_DEOPT;
			}
			JIT_IARG(dst, argc_word);
			Variant ret;
			fn->_constructors_ptr[ctor_idx](&ret, (const Variant **)ctx->instruction_args);
			*dst = ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_CONSTRUCT_ARRAY: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			if (argc_word < 0) {
				JIT_DEOPT;
			}
			JIT_IARG(dst, argc_word);
			Array array;
			array.resize((int)argc_word);
			for (int32_t i = 0; i < argc_word; i++) {
				array[i] = *ctx->instruction_args[i];
			}
			*dst = Variant();
			*dst = array;
			return 1;
		}
		case GDScriptFunction::OPCODE_CONSTRUCT_TYPED_ARRAY: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(type_word, 1);
			JIT_POST(native_idx, 2);
			if (argc_word < 0 || type_word < 0 || type_word >= Variant::VARIANT_MAX || native_idx < 0 || native_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			JIT_IARG(script_type, argc_word + 1);
			JIT_IARG(dst, argc_word);
			Array array;
			array.set_typed((Variant::Type)type_word, fn->_global_names_ptr[native_idx], *script_type);
			array.resize((int)argc_word);
			for (int32_t i = 0; i < argc_word; i++) {
				array.set((int)i, *ctx->instruction_args[i]);
			}
			*dst = Variant();
			*dst = array;
			return 1;
		}
		case GDScriptFunction::OPCODE_CONSTRUCT_DICTIONARY: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			if (argc_word < 0) {
				JIT_DEOPT;
			}
			JIT_IARG(dst, argc_word * 2);
			Dictionary dict;
			dict.reserve((int)argc_word);
			for (int32_t i = 0; i < argc_word; i++) {
				dict[*ctx->instruction_args[i * 2 + 0]] = *ctx->instruction_args[i * 2 + 1];
			}
			*dst = Variant();
			*dst = dict;
			return 1;
		}
		case GDScriptFunction::OPCODE_CONSTRUCT_TYPED_DICTIONARY: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(key_type_word, 1);
			JIT_POST(key_native_idx, 2);
			JIT_POST(value_type_word, 3);
			JIT_POST(value_native_idx, 4);
			if (argc_word < 0 || key_type_word < 0 || key_type_word >= Variant::VARIANT_MAX || value_type_word < 0 || value_type_word >= Variant::VARIANT_MAX || key_native_idx < 0 || key_native_idx >= fn->_global_names_count || value_native_idx < 0 || value_native_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			JIT_IARG(key_script_type, argc_word * 2 + 1);
			JIT_IARG(value_script_type, argc_word * 2 + 2);
			JIT_IARG(dst, argc_word * 2);
			Dictionary dict;
			dict.set_typed((Variant::Type)key_type_word, fn->_global_names_ptr[key_native_idx], *key_script_type, (Variant::Type)value_type_word, fn->_global_names_ptr[value_native_idx], *value_script_type);
			dict.reserve((int)argc_word);
			for (int32_t i = 0; i < argc_word; i++) {
				dict.set(*ctx->instruction_args[i * 2 + 0], *ctx->instruction_args[i * 2 + 1]);
			}
			*dst = Variant();
			*dst = dict;
			return 1;
		}

		case GDScriptFunction::OPCODE_CALL:
		case GDScriptFunction::OPCODE_CALL_RETURN:
		case GDScriptFunction::OPCODE_CALL_ASYNC: {
			const bool call_ret = p_kind != GDScriptFunction::OPCODE_CALL;
			const bool call_async = p_kind == GDScriptFunction::OPCODE_CALL_ASYNC;
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(name_idx, 1);
			if (argc_word < 0 || name_idx < 0 || name_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			JIT_IARG(base, argc_word);
			Variant *ret_ptr = nullptr;
			if (call_ret) {
				JIT_IARG(ret, argc_word + 1);
				ret_ptr = ret;
			}
			Variant temp_ret;
			Variant &out_ret = call_ret ? *ret_ptr : temp_ret;
			Callable::CallError err;
#ifdef DEBUG_ENABLED
			const Variant::Type base_type = base->get_type();
#endif
			bool called_direct = false;
			static const StringName ready_name("_ready");
			static const StringName notification_name("_notification");
			const StringName &call_name = fn->_global_names_ptr[name_idx];
			if (base->get_type() == Variant::OBJECT && call_name != ready_name && call_name != notification_name) {
				// Fast path: script method on a script instance. Resolves
				// and calls GDScriptFunction directly, skipping
				// Variant::callp -> Object::callp generic dispatch.
				Object *call_obj = base->get_validated_object();
				if (call_obj && call_obj->get_script_instance()) {
					GDScriptInstance *gi = static_cast<GDScriptInstance *>(call_obj->get_script_instance());
					GDScript *gscr = gi->script.ptr();
					GDScript *gscr0 = gscr;
					GDScriptFunction *mf = nullptr;
					bool mf_cache_hit = false;
					// Class-keyed IC caching was evaluated and skipped:
					// native-object calls bypass the script walk entirely
					// (their overhead is dispatch framing, not lookup), and
					// script calls are already covered by the script-tagged
					// mf cache consulted here.
					if (ctx->call_mf_cache && ctx->call_mf_scripts && p_args_id >= 0 && ctx->call_mf_count > p_args_id) {
						GDScriptFunction *cached = ctx->call_mf_cache[p_args_id].load(std::memory_order_acquire);
						if (cached && ctx->call_mf_scripts[p_args_id] == gscr0) {
							mf = cached;
							mf_cache_hit = true;
						}
					}
					while (gscr && !mf) {
						HashMap<StringName, GDScriptFunction *>::ConstIterator mit = gscr->member_functions.find(fn->_global_names_ptr[name_idx]);
						if (mit) {
							mf = mit->value;
						}
						gscr = gscr->base.ptr();
					}
					if (mf && !mf_cache_hit && ctx->call_mf_cache && ctx->call_mf_scripts && p_args_id >= 0 && ctx->call_mf_count > p_args_id) {
						ctx->call_mf_scripts[p_args_id] = gscr0;
						ctx->call_mf_cache[p_args_id].store(mf, std::memory_order_release);
					}
					if (mf) {
						out_ret = mf->call(gi, (const Variant **)ctx->instruction_args, (int)argc_word, err, nullptr);
						called_direct = true;
					}
				}
			}
			if (!called_direct) {
				base->callp(fn->_global_names_ptr[name_idx], (const Variant **)ctx->instruction_args, (int)argc_word, out_ret, err);
			}
			if (err.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			if (call_ret) {
#ifdef DEBUG_ENABLED
				if (out_ret.get_type() == Variant::NIL) {
					const StringName &mname = fn->_global_names_ptr[name_idx];
					if (base_type == Variant::OBJECT) {
						if (mname == CoreStringName(free_)) {
							return error_exit(ctx, R"(Trying to get a return value of a method that returns "void")");
						}
						Object *base_obj = base->get_validated_object();
						if (base_obj) {
							const MethodBind *method = ClassDB::get_method(base_obj->get_class_name(), mname);
							if (method && !method->has_return()) {
								return error_exit(ctx, R"(Trying to get a return value of a method that returns "void")");
							}
						}
					} else if (Variant::has_builtin_method(base_type, mname) && !Variant::has_builtin_method_return_value(base_type, mname)) {
						return error_exit(ctx, R"(Trying to get a return value of a method that returns "void")");
					}
				}
#endif
				if (!call_async && out_ret.get_type() == Variant::OBJECT) {
					bool was_freed = false;
					Object *ret_obj = out_ret.get_validated_object_with_check(was_freed);
					if (ret_obj && ret_obj->is_class_ptr(GDScriptFunctionState::get_class_ptr_static())) {
						return error_exit(ctx, R"(Trying to call an async function without "await".)");
					}
				}
			}
			record_feedback(ctx, int(p_bytecode_ip), int(Variant::OBJECT), call_ret ? int(out_ret.get_type()) : -1);
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_METHOD_BIND:
		case GDScriptFunction::OPCODE_CALL_METHOD_BIND_RET: {
			const bool call_ret = p_kind == GDScriptFunction::OPCODE_CALL_METHOD_BIND_RET;
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(method_idx, 1);
			if (argc_word < 0 || method_idx < 0 || method_idx >= fn->_methods_count) {
				JIT_DEOPT;
			}
			const MethodBind *method = fn->_methods_ptr[method_idx];
			JIT_IARG(base, argc_word);
			bool freed = false;
			Object *base_obj = base->get_validated_object_with_check(freed);
			if (freed || !base_obj) {
				JIT_DEOPT;
			}
			Variant *ret_ptr = nullptr;
			if (call_ret) {
				JIT_IARG(ret, argc_word + 1);
				ret_ptr = ret;
			}
			Variant temp_ret;
			Callable::CallError err;
			temp_ret = method->call(base_obj, (const Variant **)ctx->instruction_args, (int)argc_word, err);
			if (err.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			if (call_ret) {
				*ret_ptr = temp_ret;
			}
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_BUILTIN_STATIC: {
			JIT_LOAD_ARGS;
			JIT_POST(type_word, 0);
			JIT_POST(name_idx, 1);
			JIT_POST(argc_word, 2);
			if (type_word < 0 || type_word >= Variant::VARIANT_MAX || name_idx < 0 || name_idx >= fn->_global_names_count || argc_word < 0) {
				JIT_DEOPT;
			}
			JIT_IARG(ret, argc_word);
			Variant temp_ret;
			Callable::CallError err;
			Variant::call_static((Variant::Type)type_word, fn->_global_names_ptr[name_idx], (const Variant **)ctx->instruction_args, (int)argc_word, temp_ret, err);
			if (err.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			*ret = temp_ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC: {
			JIT_LOAD_ARGS;
			JIT_POST(method_idx, 0);
			JIT_POST(argc_word, 1);
			if (method_idx < 0 || method_idx >= fn->_methods_count || argc_word < 0) {
				JIT_DEOPT;
			}
			JIT_IARG(ret, argc_word);
			Callable::CallError err;
			Variant temp_ret = fn->_methods_ptr[method_idx]->call(nullptr, (const Variant **)ctx->instruction_args, (int)argc_word, err);
			if (err.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			*ret = temp_ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC_VALIDATED_RETURN: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(method_idx, 1);
			if (argc_word < 0 || method_idx < 0 || method_idx >= fn->_methods_count) {
				JIT_DEOPT;
			}
			JIT_IARG(ret, argc_word);
			fn->_methods_ptr[method_idx]->validated_call(nullptr, (const Variant **)ctx->instruction_args, ret);
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC_VALIDATED_NO_RETURN: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(method_idx, 1);
			if (argc_word < 0 || method_idx < 0 || method_idx >= fn->_methods_count) {
				JIT_DEOPT;
			}
			JIT_IARG(ret, argc_word);
			VariantInternal::initialize(ret, Variant::NIL);
			fn->_methods_ptr[method_idx]->validated_call(nullptr, (const Variant **)ctx->instruction_args, nullptr);
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_RETURN: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(method_idx, 1);
			if (argc_word < 0 || method_idx < 0 || method_idx >= fn->_methods_count) {
				JIT_DEOPT;
			}
			const MethodBind *method = fn->_methods_ptr[method_idx];
			JIT_IARG(base, argc_word);
			bool freed = false;
			Object *base_obj = base->get_validated_object_with_check(freed);
			if (freed || !base_obj) {
				JIT_DEOPT;
			}
			JIT_IARG(ret, argc_word + 1);
			method->validated_call(base_obj, (const Variant **)ctx->instruction_args, ret);
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(method_idx, 1);
			if (argc_word < 0 || method_idx < 0 || method_idx >= fn->_methods_count) {
				JIT_DEOPT;
			}
			const MethodBind *method = fn->_methods_ptr[method_idx];
			JIT_IARG(base, argc_word);
			bool freed = false;
			Object *base_obj = base->get_validated_object_with_check(freed);
			if (freed || !base_obj) {
				JIT_DEOPT;
			}
			JIT_IARG(ret, argc_word + 1);
			VariantInternal::initialize(ret, Variant::NIL);
			method->validated_call(base_obj, (const Variant **)ctx->instruction_args, nullptr);
			return 1;
		}

		case GDScriptFunction::OPCODE_CALL_BUILTIN_TYPE_VALIDATED: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(method_idx, 1);
			if (argc_word < 0 || method_idx < 0 || method_idx >= fn->_builtin_methods_count) {
				JIT_DEOPT;
			}
			JIT_IARG(base, argc_word);
			JIT_IARG(ret, argc_word + 1);
			fn->_builtin_methods_ptr[method_idx](base, (const Variant **)ctx->instruction_args, (int)argc_word, ret);
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_UTILITY: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(name_idx, 1);
			if (argc_word < 0 || name_idx < 0 || name_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			JIT_IARG(dst, argc_word);
			Variant temp_ret;
			Callable::CallError err;
			Variant::call_utility_function(fn->_global_names_ptr[name_idx], &temp_ret, (const Variant **)ctx->instruction_args, (int)argc_word, err);
			if (err.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			*dst = temp_ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_UTILITY_VALIDATED: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(func_idx, 1);
			if (argc_word < 0 || func_idx < 0 || func_idx >= fn->_utilities_count) {
				JIT_DEOPT;
			}
			JIT_IARG(dst, argc_word);
			fn->_utilities_ptr[func_idx](dst, (const Variant **)ctx->instruction_args, (int)argc_word);
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_GDSCRIPT_UTILITY: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(func_idx, 1);
			if (argc_word < 0 || func_idx < 0 || func_idx >= fn->_gds_utilities_count) {
				JIT_DEOPT;
			}
			JIT_IARG(dst, argc_word);
			Variant temp_ret;
			Callable::CallError err;
			fn->_gds_utilities_ptr[func_idx](&temp_ret, (const Variant **)ctx->instruction_args, (int)argc_word, err);
			if (err.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			*dst = temp_ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_CALL_SELF_BASE: {
			JIT_LOAD_ARGS;
			JIT_POST(argc_word, 0);
			JIT_POST(name_idx, 1);
			if (argc_word < 0 || name_idx < 0 || name_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			JIT_IARG(dst, argc_word);
			const StringName &methodname = fn->_global_names_ptr[name_idx];
			const GDScript *gds = fn->get_script();
			if (!gds) {
				JIT_DEOPT;
			}
			GDScriptFunction *target_func = nullptr;
			while (gds->base.ptr()) {
				gds = gds->base.ptr();
				HashMap<StringName, GDScriptFunction *>::ConstIterator it = gds->member_functions.find(methodname);
				if (it) {
					target_func = it->value;
					break;
				}
			}
			Callable::CallError err;
			Variant temp_ret;
			if (target_func) {
				temp_ret = target_func->call(ctx->instance, (const Variant **)ctx->instruction_args, (int)argc_word, err);
			} else if (gds->native.ptr()) {
				if (methodname != GDScriptLanguage::get_singleton()->strings._init) {
					if (!ctx->instance || !ctx->instance->owner) {
						JIT_DEOPT;
					}
					const MethodBind *mb = ClassDB::get_method(gds->native->get_name(), methodname);
					if (!mb) {
						err.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
					} else {
						temp_ret = mb->call(ctx->instance->owner, (const Variant **)ctx->instruction_args, (int)argc_word, err);
					}
				} else {
					err.error = Callable::CallError::CALL_OK;
				}
			} else {
				if (methodname != GDScriptLanguage::get_singleton()->strings._init) {
					err.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
				} else {
					err.error = Callable::CallError::CALL_OK;
				}
			}
			if (err.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			*dst = temp_ret;
			return 1;
		}
		case GDScriptFunction::OPCODE_CREATE_LAMBDA: {
			JIT_LOAD_ARGS;
			JIT_POST(captures_word, 0);
			JIT_POST(lambda_idx, 1);
			if (captures_word < 0 || lambda_idx < 0 || lambda_idx >= fn->_lambdas_count) {
				JIT_DEOPT;
			}
			JIT_IARG(result, captures_word);
			GDScriptFunction *lambda = fn->_lambdas_ptr[lambda_idx];
			Vector<Variant> captures;
			captures.resize((int)captures_word);
			for (int32_t i = 0; i < captures_word; i++) {
				captures.write[(int)i] = *ctx->instruction_args[i];
			}
			GDScript *owner_script = ctx->script ? ctx->script : fn->_script;
			if (!owner_script) {
				JIT_DEOPT;
			}
			GDScriptLambdaCallable *callable = memnew(GDScriptLambdaCallable(Ref<GDScript>(owner_script), lambda, captures));
			*result = Callable(callable);
			return 1;
		}
		case GDScriptFunction::OPCODE_CREATE_SELF_LAMBDA: {
			JIT_LOAD_ARGS;
			JIT_POST(captures_word, 0);
			JIT_POST(lambda_idx, 1);
			if (!ctx->instance || !ctx->instance->owner || captures_word < 0 || lambda_idx < 0 || lambda_idx >= fn->_lambdas_count) {
				JIT_DEOPT;
			}
			JIT_IARG(result, captures_word);
			GDScriptFunction *lambda = fn->_lambdas_ptr[lambda_idx];
			Vector<Variant> captures;
			captures.resize((int)captures_word);
			for (int32_t i = 0; i < captures_word; i++) {
				captures.write[(int)i] = *ctx->instruction_args[i];
			}
			GDScriptLambdaSelfCallable *callable = nullptr;
			if (Object::cast_to<RefCounted>(ctx->instance->owner)) {
				callable = memnew(GDScriptLambdaSelfCallable(Ref<RefCounted>(Object::cast_to<RefCounted>(ctx->instance->owner)), lambda, captures));
			} else {
				callable = memnew(GDScriptLambdaSelfCallable(ctx->instance->owner, lambda, captures));
			}
			*result = Callable(callable);
			return 1;
		}
		case GDScriptFunction::OPCODE_AWAIT:
		case GDScriptFunction::OPCODE_AWAIT_RESUME: {
			JIT_DEOPT;
		}

		case GDScriptFunction::OPCODE_JUMP: {
			JIT_DEOPT;
		}
		case GDScriptFunction::OPCODE_JUMP_IF: {
			Variant *test = nullptr;
			if (!getv(0, test)) {
				return -1;
			}
			return test->booleanize() ? 1 : 0;
		}
		case GDScriptFunction::OPCODE_JUMP_IF_NOT: {
			Variant *test = nullptr;
			if (!getv(0, test)) {
				return -1;
			}
			return test->booleanize() ? 1 : 0;
		}
		case GDScriptFunction::OPCODE_JUMP_IF_SHARED: {
			Variant *val = nullptr;
			if (!getv(0, val)) {
				return -1;
			}
			return val->is_shared() ? 1 : 0;
		}
		case GDScriptFunction::OPCODE_JUMP_TO_DEF_ARGUMENT: {
			if (ctx->defarg < 0 || ctx->defarg >= fn->_default_arg_count || !fn->_default_arg_ptr) {
				return -1;
			}
			const int target = fn->_default_arg_ptr[ctx->defarg];
			return target >= 0 ? target : -1;
		}
		case GDScriptFunction::OPCODE_RETURN: {
			JIT_GETV(r, 0);
			if (!ctx->retvalue) {
				JIT_DEOPT;
			}
			*ctx->retvalue = *r;
			return 1;
		}
		case GDScriptFunction::OPCODE_RETURN_TYPED_BUILTIN: {
			JIT_GETV(r, 0);
			JIT_WORD(type_word, 1);
			if (type_word < 0 || type_word >= Variant::VARIANT_MAX || !ctx->retvalue) {
				JIT_DEOPT;
			}
			const Variant::Type ret_type = (Variant::Type)type_word;
			if (r->get_type() != ret_type) {
				if (!Variant::can_convert_strict(r->get_type(), ret_type)) {
					JIT_DEOPT;
				}
				Callable::CallError ce;
				Variant ret;
				const Variant *r_ptr = r;
				Variant::construct(ret_type, ret, &r_ptr, 1, ce);
				if (ce.error != Callable::CallError::CALL_OK) {
					JIT_DEOPT;
				}
				*ctx->retvalue = ret;
			} else {
				*ctx->retvalue = *r;
			}
			return 1;
		}
		case GDScriptFunction::OPCODE_RETURN_TYPED_ARRAY: {
			JIT_GETV(r, 0);
			JIT_GETV(script_type, 1);
			JIT_WORD(type_word, 2);
			JIT_WORD(native_idx, 3);
			if (type_word < 0 || type_word >= Variant::VARIANT_MAX || native_idx < 0 || native_idx >= fn->_global_names_count || !ctx->retvalue || r->get_type() != Variant::ARRAY) {
				JIT_DEOPT;
			}
			Array *array = VariantInternal::get_array(r);
			if (array->get_typed_builtin() != (uint32_t)type_word || array->get_typed_class_name() != fn->_global_names_ptr[native_idx] || array->get_typed_script() != *script_type) {
				JIT_DEOPT;
			}
			*ctx->retvalue = *array;
			return 1;
		}
		case GDScriptFunction::OPCODE_RETURN_TYPED_DICTIONARY: {
			JIT_GETV(r, 0);
			JIT_GETV(key_script_type, 1);
			JIT_WORD(key_type_word, 3);
			JIT_WORD(key_native_idx, 4);
			JIT_GETV(value_script_type, 2);
			JIT_WORD(value_type_word, 5);
			JIT_WORD(value_native_idx, 6);
			if (key_type_word < 0 || key_type_word >= Variant::VARIANT_MAX || value_type_word < 0 || value_type_word >= Variant::VARIANT_MAX || key_native_idx < 0 || key_native_idx >= fn->_global_names_count || value_native_idx < 0 || value_native_idx >= fn->_global_names_count || !ctx->retvalue || r->get_type() != Variant::DICTIONARY) {
				JIT_DEOPT;
			}
			Dictionary *dictionary = VariantInternal::get_dictionary(r);
			if (dictionary->get_typed_key_builtin() != (uint32_t)key_type_word || dictionary->get_typed_key_class_name() != fn->_global_names_ptr[key_native_idx] || dictionary->get_typed_key_script() != *key_script_type ||
					dictionary->get_typed_value_builtin() != (uint32_t)value_type_word || dictionary->get_typed_value_class_name() != fn->_global_names_ptr[value_native_idx] || dictionary->get_typed_value_script() != *value_script_type) {
				JIT_DEOPT;
			}
			*ctx->retvalue = *dictionary;
			return 1;
		}
		case GDScriptFunction::OPCODE_RETURN_TYPED_NATIVE: {
			JIT_GETV(r, 0);
			JIT_GETV(type, 1);
			GDScriptNativeClass *nc = Object::cast_to<GDScriptNativeClass>(type->operator Object *());
			if (!nc || !ctx->retvalue) {
				JIT_DEOPT;
			}
			if (r->get_type() != Variant::OBJECT && r->get_type() != Variant::NIL) {
				JIT_DEOPT;
			}
			bool freed = false;
			Object *ret_obj = r->get_validated_object_with_check(freed);
			if (freed || (ret_obj && !ret_obj->is_class(nc->get_name()))) {
				JIT_DEOPT;
			}
			*ctx->retvalue = *r;
			return 1;
		}
		case GDScriptFunction::OPCODE_RETURN_TYPED_SCRIPT: {
			JIT_GETV(r, 0);
			JIT_GETV(type, 1);
			Script *base_type = Object::cast_to<Script>(type->operator Object *());
			if (!base_type || !ctx->retvalue) {
				JIT_DEOPT;
			}
			if (r->get_type() != Variant::OBJECT && r->get_type() != Variant::NIL) {
				JIT_DEOPT;
			}
			bool freed = false;
			Object *ret_obj = r->get_validated_object_with_check(freed);
			if (freed) {
				JIT_DEOPT;
			}
			if (ret_obj) {
				ScriptInstance *ret_inst = ret_obj->get_script_instance();
				if (!ret_inst) {
					JIT_DEOPT;
				}
				Script *ret_type = ret_inst->get_script();
				bool valid_type = false;
				while (ret_type) {
					if (ret_type == base_type) {
						valid_type = true;
						break;
					}
					ret_type = ret_type->get_base_script().ptr();
				}
				if (!valid_type) {
					JIT_DEOPT;
				}
			}
			*ctx->retvalue = *r;
			return 1;
		}

		case GDScriptFunction::OPCODE_ITERATE_BEGIN: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			Variant temp_counter;
			bool valid = false;
			if (!container->iter_init(temp_counter, valid)) {
				if (!valid) {
					JIT_DEOPT;
				}
				*counter = temp_counter;
				return 2;
			}
			Variant item = container->iter_get(temp_counter, valid);
			if (!valid) {
				JIT_DEOPT;
			}
			*counter = temp_counter;
			*iterator = item;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_INT: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::INT) {
				JIT_DEOPT;
			}
			const int64_t size = *VariantInternal::get_int(container);
			VariantInternal::initialize(counter, Variant::INT);
			*VariantInternal::get_int(counter) = 0;
			if (size <= 0) {
				return 2;
			}
			VariantInternal::initialize(iterator, Variant::INT);
			*VariantInternal::get_int(iterator) = 0;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_FLOAT: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::FLOAT) {
				JIT_DEOPT;
			}
			const double size = *VariantInternal::get_float(container);
			VariantInternal::initialize(counter, Variant::FLOAT);
			*VariantInternal::get_float(counter) = 0.0;
			if (size <= 0) {
				return 2;
			}
			VariantInternal::initialize(iterator, Variant::FLOAT);
			*VariantInternal::get_float(iterator) = 0;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_VECTOR2: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::VECTOR2) {
				JIT_DEOPT;
			}
			Vector2 *bounds = VariantInternal::get_vector2(container);
			const double from = bounds->x;
			const double to = bounds->y;
			VariantInternal::initialize(counter, Variant::FLOAT);
			*VariantInternal::get_float(counter) = from;
			if (!(from < to)) {
				return 2;
			}
			VariantInternal::initialize(iterator, Variant::FLOAT);
			*VariantInternal::get_float(iterator) = from;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_VECTOR2I: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::VECTOR2I) {
				JIT_DEOPT;
			}
			Vector2i *bounds = VariantInternal::get_vector2i(container);
			const int64_t from = bounds->x;
			const int64_t to = bounds->y;
			VariantInternal::initialize(counter, Variant::FLOAT);
			*VariantInternal::get_int(counter) = from;
			if (!(from < to)) {
				return 2;
			}
			VariantInternal::initialize(iterator, Variant::INT);
			*VariantInternal::get_int(iterator) = from;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_VECTOR3: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::VECTOR3) {
				JIT_DEOPT;
			}
			Vector3 *bounds = VariantInternal::get_vector3(container);
			const double from = bounds->x;
			const double to = bounds->y;
			const double step = bounds->z;
			VariantInternal::initialize(counter, Variant::FLOAT);
			*VariantInternal::get_float(counter) = from;
			const bool do_continue = from == to ? false : (from < to ? step > 0 : step < 0);
			if (!do_continue) {
				return 2;
			}
			VariantInternal::initialize(iterator, Variant::FLOAT);
			*VariantInternal::get_float(iterator) = from;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_VECTOR3I: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::VECTOR3I) {
				JIT_DEOPT;
			}
			Vector3i *bounds = VariantInternal::get_vector3i(container);
			const int64_t from = bounds->x;
			const int64_t to = bounds->y;
			const int64_t step = bounds->z;
			VariantInternal::initialize(counter, Variant::INT);
			*VariantInternal::get_int(counter) = from;
			const bool do_continue = from == to ? false : (from < to ? step > 0 : step < 0);
			if (!do_continue) {
				return 2;
			}
			VariantInternal::initialize(iterator, Variant::INT);
			*VariantInternal::get_int(iterator) = from;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_STRING: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::STRING) {
				JIT_DEOPT;
			}
			String *str = VariantInternal::get_string(container);
			VariantInternal::initialize(counter, Variant::INT);
			*VariantInternal::get_int(counter) = 0;
			if (str->is_empty()) {
				return 2;
			}
			VariantInternal::initialize(iterator, Variant::STRING);
			*VariantInternal::get_string(iterator) = str->substr(0, 1);
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_DICTIONARY: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::DICTIONARY) {
				JIT_DEOPT;
			}
			Dictionary *dict = VariantInternal::get_dictionary(container);
			if (dict->is_empty()) {
				return 2;
			}
			const Variant *next = dict->next(nullptr);
			if (!next) {
				return 2;
			}
			*counter = *next;
			*iterator = *next;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_ARRAY: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::ARRAY) {
				JIT_DEOPT;
			}
			record_feedback(ctx, int(p_bytecode_ip), int(Variant::ARRAY), -1);
			Array *array = VariantInternal::get_array(container);
			VariantInternal::initialize(counter, Variant::INT);
			*VariantInternal::get_int(counter) = 0;
			if (array->is_empty()) {
				return 2;
			}
			*iterator = array->get(0);
			return 1;
		}

#define JIT_ITERATE_BEGIN_PACKED(m_opcode, m_type, m_get, m_ret_type, m_ret_get) \
	case m_opcode: { \
		JIT_GETV(counter, 0); \
		JIT_GETV(container, 1); \
		JIT_GETV(iterator, 2); \
		if (container->get_type() != m_type) { \
			JIT_DEOPT; \
		} \
		auto *array = VariantInternal::m_get(container); \
		VariantInternal::initialize(counter, Variant::INT); \
		*VariantInternal::get_int(counter) = 0; \
		if (array->is_empty()) { \
			return 2; \
		} \
		VariantInternal::initialize(iterator, Variant::m_ret_type); \
		*VariantInternal::m_ret_get(iterator) = array->get(0); \
		return 1; \
	}
			JIT_ITERATE_BEGIN_PACKED(GDScriptFunction::OPCODE_ITERATE_BEGIN_PACKED_BYTE_ARRAY, Variant::PACKED_BYTE_ARRAY, get_byte_array, INT, get_int);
			JIT_ITERATE_BEGIN_PACKED(GDScriptFunction::OPCODE_ITERATE_BEGIN_PACKED_INT32_ARRAY, Variant::PACKED_INT32_ARRAY, get_int32_array, INT, get_int);
			JIT_ITERATE_BEGIN_PACKED(GDScriptFunction::OPCODE_ITERATE_BEGIN_PACKED_INT64_ARRAY, Variant::PACKED_INT64_ARRAY, get_int64_array, INT, get_int);
			JIT_ITERATE_BEGIN_PACKED(GDScriptFunction::OPCODE_ITERATE_BEGIN_PACKED_FLOAT32_ARRAY, Variant::PACKED_FLOAT32_ARRAY, get_float32_array, FLOAT, get_float);
			JIT_ITERATE_BEGIN_PACKED(GDScriptFunction::OPCODE_ITERATE_BEGIN_PACKED_FLOAT64_ARRAY, Variant::PACKED_FLOAT64_ARRAY, get_float64_array, FLOAT, get_float);
			JIT_ITERATE_BEGIN_PACKED(GDScriptFunction::OPCODE_ITERATE_BEGIN_PACKED_STRING_ARRAY, Variant::PACKED_STRING_ARRAY, get_string_array, STRING, get_string);
			JIT_ITERATE_BEGIN_PACKED(GDScriptFunction::OPCODE_ITERATE_BEGIN_PACKED_VECTOR2_ARRAY, Variant::PACKED_VECTOR2_ARRAY, get_vector2_array, VECTOR2, get_vector2);
			JIT_ITERATE_BEGIN_PACKED(GDScriptFunction::OPCODE_ITERATE_BEGIN_PACKED_VECTOR3_ARRAY, Variant::PACKED_VECTOR3_ARRAY, get_vector3_array, VECTOR3, get_vector3);
			JIT_ITERATE_BEGIN_PACKED(GDScriptFunction::OPCODE_ITERATE_BEGIN_PACKED_COLOR_ARRAY, Variant::PACKED_COLOR_ARRAY, get_color_array, COLOR, get_color);
			JIT_ITERATE_BEGIN_PACKED(GDScriptFunction::OPCODE_ITERATE_BEGIN_PACKED_VECTOR4_ARRAY, Variant::PACKED_VECTOR4_ARRAY, get_vector4_array, VECTOR4, get_vector4);
#undef JIT_ITERATE_BEGIN_PACKED
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_OBJECT: {
			JIT_GETV(state, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			bool freed = false;
			Object *obj = container->get_validated_object_with_check(freed);
			if (freed || !obj) {
				JIT_DEOPT;
			}
			Array ref = { Variant() };
			VariantInternal::initialize(state, Variant::ARRAY);
			*VariantInternal::get_array(state) = ref;
			Callable::CallError ce;
			Variant has_next = obj->callp(CoreStringName(_iter_init), const_cast<const Variant **>(&state), 1, ce);
			if (ce.error != Callable::CallError::CALL_OK || ref.size() != 1) {
				JIT_DEOPT;
			}
			if (!has_next.booleanize()) {
				return 2;
			}
			Variant *state_ptr = &(ref[0]);
			Variant item = obj->callp(CoreStringName(_iter_get), const_cast<const Variant **>(&state_ptr), 1, ce);
			if (ce.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			*iterator = item;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE: {
			JIT_GETV(counter, 0);
			JIT_GETV(from_ptr, 1);
			JIT_GETV(to_ptr, 2);
			JIT_GETV(step_ptr, 3);
			JIT_GETV(iterator, 4);
			if (from_ptr->get_type() != Variant::INT || to_ptr->get_type() != Variant::INT || step_ptr->get_type() != Variant::INT) {
				JIT_DEOPT;
			}
			const int64_t from = *VariantInternal::get_int(from_ptr);
			const int64_t to = *VariantInternal::get_int(to_ptr);
			const int64_t step = *VariantInternal::get_int(step_ptr);
			VariantInternal::initialize(counter, Variant::INT);
			*VariantInternal::get_int(counter) = from;
			const bool do_continue = from == to ? false : (from < to ? step > 0 : step < 0);
			if (!do_continue) {
				return 2;
			}
			VariantInternal::initialize(iterator, Variant::INT);
			*VariantInternal::get_int(iterator) = from;
			return 1;
		}

		case GDScriptFunction::OPCODE_ITERATE: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			bool valid = false;
			if (!container->iter_next(*counter, valid)) {
				if (!valid) {
					JIT_DEOPT;
				}
				return 2;
			}
			Variant item = container->iter_get(*counter, valid);
			if (!valid) {
				JIT_DEOPT;
			}
			*iterator = item;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_INT: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::INT || counter->get_type() != Variant::INT) {
				JIT_DEOPT;
			}
			const int64_t size = *VariantInternal::get_int(container);
			int64_t *count = VariantInternal::get_int(counter);
			(*count)++;
			if (*count >= size) {
				return 2;
			}
			*VariantInternal::get_int(iterator) = *count;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_FLOAT: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::FLOAT || counter->get_type() != Variant::FLOAT) {
				JIT_DEOPT;
			}
			const double size = *VariantInternal::get_float(container);
			double *count = VariantInternal::get_float(counter);
			(*count)++;
			if (*count >= size) {
				return 2;
			}
			*VariantInternal::get_float(iterator) = *count;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_VECTOR2: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::VECTOR2 || counter->get_type() != Variant::FLOAT) {
				JIT_DEOPT;
			}
			const Vector2 *bounds = VariantInternal::get_vector2(container);
			double *count = VariantInternal::get_float(counter);
			(*count)++;
			if (*count >= bounds->y) {
				return 2;
			}
			*VariantInternal::get_float(iterator) = *count;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_VECTOR2I: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::VECTOR2I) {
				JIT_DEOPT;
			}
			const Vector2i *bounds = VariantInternal::get_vector2i(container);
			int64_t *count = VariantInternal::get_int(counter);
			(*count)++;
			if (*count >= bounds->y) {
				return 2;
			}
			*VariantInternal::get_int(iterator) = *count;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_VECTOR3: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::VECTOR3 || counter->get_type() != Variant::FLOAT) {
				JIT_DEOPT;
			}
			const Vector3 *bounds = VariantInternal::get_vector3(container);
			double *count = VariantInternal::get_float(counter);
			*count += bounds->z;
			if ((bounds->z < 0 && *count <= bounds->y) || (bounds->z > 0 && *count >= bounds->y)) {
				return 2;
			}
			*VariantInternal::get_float(iterator) = *count;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_VECTOR3I: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::VECTOR3I || counter->get_type() != Variant::INT) {
				JIT_DEOPT;
			}
			const Vector3i *bounds = VariantInternal::get_vector3i(container);
			int64_t *count = VariantInternal::get_int(counter);
			*count += bounds->z;
			if ((bounds->z < 0 && *count <= bounds->y) || (bounds->z > 0 && *count >= bounds->y)) {
				return 2;
			}
			*VariantInternal::get_int(iterator) = *count;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_STRING: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::STRING || counter->get_type() != Variant::INT) {
				JIT_DEOPT;
			}
			const String *str = VariantInternal::get_string(container);
			int64_t *idx = VariantInternal::get_int(counter);
			(*idx)++;
			if (*idx >= str->length()) {
				return 2;
			}
			*VariantInternal::get_string(iterator) = str->substr(*idx, 1);
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_DICTIONARY: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::DICTIONARY) {
				JIT_DEOPT;
			}
			const Dictionary *dict = VariantInternal::get_dictionary(container);
			const Variant *next = dict->next(counter);
			if (!next) {
				return 2;
			}
			Variant item = *next;
			*counter = item;
			*iterator = item;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_ARRAY: {
			JIT_GETV(counter, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			if (container->get_type() != Variant::ARRAY || counter->get_type() != Variant::INT) {
				JIT_DEOPT;
			}
			record_feedback(ctx, int(p_bytecode_ip), int(Variant::ARRAY), -1);
			const Array *array = VariantInternal::get_array(container);
			int64_t *idx = VariantInternal::get_int(counter);
			(*idx)++;
			if (*idx >= array->size()) {
				return 2;
			}
			*iterator = array->get(*idx);
			return 1;
		}

#define JIT_ITERATE_PACKED(m_opcode, m_type, m_get, m_ret_get) \
	case m_opcode: { \
		JIT_GETV(counter, 0); \
		JIT_GETV(container, 1); \
		JIT_GETV(iterator, 2); \
		if (container->get_type() != m_type || counter->get_type() != Variant::INT) { \
			JIT_DEOPT; \
		} \
		const auto *array = VariantInternal::m_get(container); \
		int64_t *idx = VariantInternal::get_int(counter); \
		(*idx)++; \
		if (*idx >= array->size()) { \
			return 2; \
		} \
		*VariantInternal::m_ret_get(iterator) = array->get(*idx); \
		return 1; \
	}
			JIT_ITERATE_PACKED(GDScriptFunction::OPCODE_ITERATE_PACKED_BYTE_ARRAY, Variant::PACKED_BYTE_ARRAY, get_byte_array, get_int);
			JIT_ITERATE_PACKED(GDScriptFunction::OPCODE_ITERATE_PACKED_INT32_ARRAY, Variant::PACKED_INT32_ARRAY, get_int32_array, get_int);
			JIT_ITERATE_PACKED(GDScriptFunction::OPCODE_ITERATE_PACKED_INT64_ARRAY, Variant::PACKED_INT64_ARRAY, get_int64_array, get_int);
			JIT_ITERATE_PACKED(GDScriptFunction::OPCODE_ITERATE_PACKED_FLOAT32_ARRAY, Variant::PACKED_FLOAT32_ARRAY, get_float32_array, get_float);
			JIT_ITERATE_PACKED(GDScriptFunction::OPCODE_ITERATE_PACKED_FLOAT64_ARRAY, Variant::PACKED_FLOAT64_ARRAY, get_float64_array, get_float);
			JIT_ITERATE_PACKED(GDScriptFunction::OPCODE_ITERATE_PACKED_STRING_ARRAY, Variant::PACKED_STRING_ARRAY, get_string_array, get_string);
			JIT_ITERATE_PACKED(GDScriptFunction::OPCODE_ITERATE_PACKED_VECTOR2_ARRAY, Variant::PACKED_VECTOR2_ARRAY, get_vector2_array, get_vector2);
			JIT_ITERATE_PACKED(GDScriptFunction::OPCODE_ITERATE_PACKED_VECTOR3_ARRAY, Variant::PACKED_VECTOR3_ARRAY, get_vector3_array, get_vector3);
			JIT_ITERATE_PACKED(GDScriptFunction::OPCODE_ITERATE_PACKED_COLOR_ARRAY, Variant::PACKED_COLOR_ARRAY, get_color_array, get_color);
			JIT_ITERATE_PACKED(GDScriptFunction::OPCODE_ITERATE_PACKED_VECTOR4_ARRAY, Variant::PACKED_VECTOR4_ARRAY, get_vector4_array, get_vector4);
#undef JIT_ITERATE_PACKED
		case GDScriptFunction::OPCODE_ITERATE_OBJECT: {
			JIT_GETV(state, 0);
			JIT_GETV(container, 1);
			JIT_GETV(iterator, 2);
			bool freed = false;
			Object *obj = container->get_validated_object_with_check(freed);
			if (freed || !obj || state->get_type() != Variant::ARRAY) {
				JIT_DEOPT;
			}
			Callable::CallError ce;
			Variant has_next = obj->callp(CoreStringName(_iter_next), const_cast<const Variant **>(&state), 1, ce);
			if (ce.error != Callable::CallError::CALL_OK || VariantInternal::get_array(state)->size() != 1) {
				JIT_DEOPT;
			}
			if (!has_next.booleanize()) {
				return 2;
			}
			Variant *state_ptr = &((*VariantInternal::get_array(state))[0]);
			Variant item = obj->callp(CoreStringName(_iter_get), const_cast<const Variant **>(&state_ptr), 1, ce);
			if (ce.error != Callable::CallError::CALL_OK) {
				JIT_DEOPT;
			}
			*iterator = item;
			return 1;
		}
		case GDScriptFunction::OPCODE_ITERATE_RANGE: {
			JIT_GETV(counter, 0);
			JIT_GETV(to_ptr, 1);
			JIT_GETV(step_ptr, 2);
			JIT_GETV(iterator, 3);
			if (counter->get_type() != Variant::INT || to_ptr->get_type() != Variant::INT || step_ptr->get_type() != Variant::INT) {
				JIT_DEOPT;
			}
			const int64_t to = *VariantInternal::get_int(to_ptr);
			const int64_t step = *VariantInternal::get_int(step_ptr);
			int64_t *count = VariantInternal::get_int(counter);
			*count += step;
			if ((step < 0 && *count <= to) || (step > 0 && *count >= to)) {
				return 2;
			}
			*VariantInternal::get_int(iterator) = *count;
			return 1;
		}
		case GDScriptFunction::OPCODE_STORE_GLOBAL: {
			JIT_GETV(dst, 0);
			JIT_WORD(global_idx, 1);
			GDScriptLanguage *lang = GDScriptLanguage::get_singleton();
			if (!lang || global_idx < 0 || global_idx >= lang->get_global_array_size()) {
				JIT_DEOPT;
			}
			*dst = lang->get_global_array()[global_idx];
			return 1;
		}
		case GDScriptFunction::OPCODE_STORE_NAMED_GLOBAL: {
			JIT_GETV(dst, 0);
			JIT_WORD(name_idx, 1);
			if (name_idx < 0 || name_idx >= fn->_global_names_count) {
				JIT_DEOPT;
			}
			GDScriptLanguage *lang = GDScriptLanguage::get_singleton();
			const StringName &globalname = fn->_global_names_ptr[name_idx];
			if (!lang || !lang->get_named_globals_map().has(globalname)) {
				JIT_DEOPT;
			}
			*dst = lang->get_named_globals_map()[globalname];
			return 1;
		}

#define JIT_TYPE_ADJUST(m_opcode, m_ctype) \
	case m_opcode: { \
		JIT_GETV(arg, 0); \
		VariantTypeAdjust<m_ctype>::adjust(arg); \
		return 1; \
	}
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_BOOL, bool);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_INT, int64_t);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_FLOAT, double);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_STRING, String);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR2, Vector2);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR2I, Vector2i);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_RECT2, Rect2);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_RECT2I, Rect2i);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR3, Vector3);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR3I, Vector3i);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_TRANSFORM2D, Transform2D);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR4, Vector4);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR4I, Vector4i);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PLANE, Plane);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_QUATERNION, Quaternion);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_AABB, AABB);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_BASIS, Basis);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_TRANSFORM3D, Transform3D);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PROJECTION, Projection);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_COLOR, Color);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_STRING_NAME, StringName);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_NODE_PATH, NodePath);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_RID, RID);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_OBJECT, Object *);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_CALLABLE, Callable);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_SIGNAL, Signal);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_DICTIONARY, Dictionary);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_ARRAY, Array);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_BYTE_ARRAY, PackedByteArray);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_INT32_ARRAY, PackedInt32Array);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_INT64_ARRAY, PackedInt64Array);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_FLOAT32_ARRAY, PackedFloat32Array);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_FLOAT64_ARRAY, PackedFloat64Array);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_STRING_ARRAY, PackedStringArray);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_VECTOR2_ARRAY, PackedVector2Array);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_VECTOR3_ARRAY, PackedVector3Array);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_COLOR_ARRAY, PackedColorArray);
			JIT_TYPE_ADJUST(GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_VECTOR4_ARRAY, PackedVector4Array);
#undef JIT_TYPE_ADJUST
		case GDScriptFunction::OPCODE_ASSERT: {
#ifdef DEBUG_ENABLED
			JIT_GETV(test, 0);
			if (!test->booleanize()) {
				JIT_DEOPT;
			}
#endif
			return 1;
		}
		case GDScriptFunction::OPCODE_BREAKPOINT: {
			JIT_DEOPT;
		}
		case GDScriptFunction::OPCODE_LINE: {
			JIT_WORD(line_word, 0);
			if (!ctx->line_ptr) {
				JIT_DEOPT;
			}
			*ctx->line_ptr = (int)line_word;
			if (EngineDebugger::is_active()) {
				ScriptDebugger *debugger = EngineDebugger::get_script_debugger();
				bool do_break = false;
				if (debugger) {
					const int lines_left = debugger->get_lines_left();
					if (lines_left > 0) {
						const int effective = debugger->get_depth() <= 0 ? lines_left - 1 : lines_left;
						if (effective <= 0) {
							do_break = true;
						}
					}
					if (debugger->is_breakpoint((int)line_word, fn->get_source())) {
						do_break = true;
					}
				}
				if (do_break) {
					JIT_DEOPT;
				}
				EngineDebugger::get_singleton()->line_poll();
			}
			return 1;
		}
		case GDScriptFunction::OPCODE_END: {
			return 1;
		}
		default: {
			JIT_DEOPT;
		}
	}
}

#undef JIT_DEOPT
#undef JIT_GETV
#undef JIT_WORD
#undef JIT_LOAD_ARGS
#undef JIT_POST
#undef JIT_IARG