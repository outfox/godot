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

// SPDX-License-Identifier: MIT
// 2dog: this file is part of https://2dog.dev
#include "../gdscript.h"
#include "../gdscript_helper.h"
#include "../gdscript_lambda_callable.h"
#include "gdscript_jit.h"

#include "core/debugger/engine_debugger.h"
#include "core/debugger/script_debugger.h"
#include "core/math/math_funcs.h"
#include "core/object/class_db.h"
#include "core/object/gdtype.h"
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

#ifdef DEBUG_ENABLED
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
#else
// 2dog: error_exit() ignores its message in release builds, as the VM does, so no type name is needed.
static String jit_get_var_type(const Variant *p_var) {
	return String();
}
#endif // DEBUG_ENABLED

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

int64_t GDScriptMIRJIT::inline_prepare_common(JITCtx *p_ctx, int32_t p_callsite_args_id, GDScriptFunction *target, Entry *entry, JITInlineBlock *block, GDScriptInstance *instance, bool p_skip_ctx_setup) {
	if (!target || !block || !entry || gdjit_inline_depth > 4096) {
		return 0;
	}
	if (!p_ctx || !p_ctx->call_arg_lists || p_callsite_args_id < 0 || p_callsite_args_id >= p_ctx->call_arg_lists->size()) {
		return 0;
	}
	const Vector<int32_t> &words = (*p_ctx->call_arg_lists)[p_callsite_args_id];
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
		cctx.instance = instance;
		cctx.script = target->get_script();
		cctx.constants = target->_constants_ptr;
		// Inlined code was lifted into the caller's tier, so all argument
		// lists, shadow constants, and caches must be the caller's tier data.
		cctx.shadow_constants_vec = p_ctx->shadow_constants_vec;
		cctx.entry = entry;
		cctx.owner_entry = p_ctx->owner_entry ? p_ctx->owner_entry : p_ctx->entry;
		cctx.call_arg_lists = p_ctx->call_arg_lists;
		cctx.call_mf_cache = p_ctx->call_mf_cache;
		cctx.call_mf_count = p_ctx->call_mf_count;
		cctx.call_native_methods = p_ctx->call_native_methods;
		cctx.call_native_count = p_ctx->call_native_count;
		cctx.prop_cache = p_ctx->prop_cache;
		cctx.prop_cache_count = p_ctx->prop_cache_count;
		cctx.debugger_active = p_ctx->debugger_active;
		cctx.members = instance ? instance->members.ptr() : nullptr;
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
	if (instance) {
		stack[GDScriptFunction::ADDR_STACK_SELF] = Variant(instance->owner);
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
	return inline_prepare_common(p_ctx, p_args[0], target, entry, block, p_ctx ? p_ctx->instance : nullptr, p_skip_ctx_setup);
}

GDScriptInstance *GDScriptMIRJIT::resolve_dynamic_inline_instance(const void *p_base_variant, int64_t p_target64, const void *p_name) {
	GDScriptFunction *target = (GDScriptFunction *)(uintptr_t)p_target64;
	if (!target || !p_base_variant || !p_name || target->is_static() || target->is_vararg()) {
		return nullptr;
	}
	const Variant *base = (const Variant *)p_base_variant;
	if (base->get_type() != Variant::OBJECT) {
		return nullptr;
	}
	Object *obj = base->get_validated_object();
	if (!obj) {
		return nullptr;
	}
	ScriptInstance *si = obj->get_script_instance();
	if (!si || si->is_placeholder() || si->get_language() != GDScriptLanguage::get_singleton()) {
		return nullptr;
	}
	GDScript *gscr = Object::cast_to<GDScript>(si->get_script());
	if (!gscr) {
		return nullptr;
	}
	if (gscr != target->get_script()) {
		const StringName &name = *(const StringName *)p_name;
		GDScriptFunction *resolved = nullptr;
		for (GDScript *g = gscr; g && !resolved; g = g->base.ptr()) {
			HashMap<StringName, GDScriptFunction *>::ConstIterator it = g->member_functions.find(name);
			if (it) {
				resolved = it->value;
			}
		}
		if (resolved != target) {
			return nullptr;
		}
	}
	return static_cast<GDScriptInstance *>(si);
}

int64_t GDScriptMIRJIT::inline_prepare_dynamic(JITCtx *p_ctx, int64_t p_callsite_args_id, int64_t p_target64, int64_t p_block64, const void *p_base_variant, const void *p_name) {
	GDScriptFunction *target = (GDScriptFunction *)(uintptr_t)p_target64;
	JITInlineBlock *block = (JITInlineBlock *)(uintptr_t)p_block64;
	if (!p_ctx || !target || !block) {
		return 0;
	}
	GDScriptInstance *instance = resolve_dynamic_inline_instance(p_base_variant, p_target64, p_name);
	if (!instance) {
		return 0;
	}
	Entry *entry = get_singleton()->find_entry(target);
	if (!entry || !entry->mir_built) {
		return 0;
	}
	return inline_prepare_common(p_ctx, (int32_t)p_callsite_args_id, target, entry, block, instance, false);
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
	state.instance = block->ctx.instance ? block->ctx.instance : p_ctx->instance;
	state.stack_size = target->_stack_size;
	state.ip = callee_ip >= 0 ? callee_ip : block->ctx.deopt_ip;
	state.line = block->line;
	state.defarg = 0;
	const int heap_size = sizeof(Variant) * target->_stack_size + sizeof(Variant *) * target->_instruction_args_size;
	state.stack.resize(heap_size);
	Variant *heap_stack = (Variant *)state.stack.ptr();
	// Fixed slots are constructed by the interpreter call; copy only the
	// normal stack range so self/class references are not duplicated.
	for (int i = GDScriptFunction::FIXED_ADDRESSES_MAX; i < target->_stack_size; i++) {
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

extern "C" int64_t gdjit_inline_prepare_dynamic(void *p_ctx, int64_t p_args_id, int64_t p_target, int64_t p_block, const void *p_base_variant, const void *p_name) {
	return GDScriptMIRJIT::inline_prepare_dynamic((JITCtx *)p_ctx, p_args_id, p_target, p_block, p_base_variant, p_name);
}

int64_t GDScriptMIRJIT::inline_prepare_dynamic_guard(JITInlineBlock *p_block, const void *p_base_variant, int64_t p_target, const void *p_name) {
	if (!p_block) {
		return 0;
	}
	GDScriptInstance *instance = resolve_dynamic_inline_instance(p_base_variant, p_target, p_name);
	if (!instance) {
		return 0;
	}
	p_block->ctx.instance = instance;
	p_block->ctx.members = instance->members.ptr();
	return int64_t(uintptr_t(instance));
}

extern "C" int64_t gdjit_inline_prepare_dynamic_guard(void *p_block, const void *p_base_variant, int64_t p_target, const void *p_name) {
	return GDScriptMIRJIT::inline_prepare_dynamic_guard((JITInlineBlock *)p_block, p_base_variant, p_target, p_name);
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
extern "C" volatile int32_t gdjit_outlined_depth = 0;

static void record_call_target(JITCtx *p_ctx, int p_ip, GDScriptFunction *p_fn) {
	if (!p_ctx || !p_fn || !p_ctx->entry) {
		return;
	}
	GDScriptMIRJIT *jit = GDScriptMIRJIT::get_singleton();
	if (!jit || !jit->feedback_enabled.load(std::memory_order_relaxed)) {
		return;
	}
	// Cross-script targets may be replaced by hot reload while the caller
	// script object remains alive. Keep feedback and specialization within
	// one script ownership unit so reload tears down both together.
	if (!p_ctx->fn || !p_fn->get_script() || p_ctx->fn->get_script() != p_fn->get_script()) {
		return;
	}
	GDScriptMIRJIT::Entry *entry = (GDScriptMIRJIT::Entry *)p_ctx->entry;
	if (!entry->feedback || 0 > p_ip || p_ip >= entry->feedback_size) {
		return;
	}
	GDScriptMIRJIT::Entry *owner = (GDScriptMIRJIT::Entry *)(p_ctx->owner_entry ? p_ctx->owner_entry : p_ctx->entry);
	if (owner && owner->tier2_state.load(std::memory_order_relaxed) == 0) {
		owner->samples_total.fetch_add(1, std::memory_order_relaxed);
	}
	GDScriptMIRJIT::SiteFeedback &fb = entry->feedback[p_ip];
	void *expected = (void *)p_fn;
	void *current = fb.call_target.load(std::memory_order_relaxed);
	if (!current) {
		fb.call_target.store(expected, std::memory_order_relaxed);
	} else if (current != expected) {
		fb.call_target_conflict.store(1, std::memory_order_relaxed);
	}
}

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
	if (p_type1 == fb.top1_type.load(std::memory_order_relaxed)) {
		fb.top1_count.fetch_add(1, std::memory_order_relaxed);
	} else if (p_type1 == fb.top2_type.load(std::memory_order_relaxed)) {
		fb.top2_count.fetch_add(1, std::memory_order_relaxed);
	} else if (fb.top1_count.load(std::memory_order_relaxed) == 0) {
		fb.top1_type.store(p_type1, std::memory_order_relaxed);
		fb.top1_count.store(1, std::memory_order_relaxed);
	} else {
		fb.top2_type.store(p_type1, std::memory_order_relaxed);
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
// One scalar external per utility function; the lifter selects the
// external from its utility table and passes raw scalar registers.
// Polymorphic utilities (abs/sign/floor/ceil/round/clamp) take Variant
// pointers and perform their own type selection.
#define GDJIT_UTIL_D1_D(NAME, EXPR) \
	extern "C" double gdjit_util_##NAME(double p_x) { \
		return (EXPR); \
	}
#define GDJIT_UTIL_D1_I(NAME, EXPR) \
	extern "C" int64_t gdjit_util_##NAME(double p_x) { \
		return int64_t(EXPR); \
	}
#define GDJIT_UTIL_D2_D(NAME, EXPR) \
	extern "C" double gdjit_util_##NAME(double p_a, double p_b) { \
		return (EXPR); \
	}
#define GDJIT_UTIL_D2_I(NAME, EXPR) \
	extern "C" int64_t gdjit_util_##NAME(double p_a, double p_b) { \
		return int64_t(EXPR); \
	}
#define GDJIT_UTIL_D3_D(NAME, EXPR) \
	extern "C" double gdjit_util_##NAME(double p_a, double p_b, double p_c) { \
		return (EXPR); \
	}
#define GDJIT_UTIL_D5_D(NAME, EXPR) \
	extern "C" double gdjit_util_##NAME(double p_a, double p_b, double p_c, double p_d, double p_e) { \
		return (EXPR); \
	}
#define GDJIT_UTIL_I1_I(NAME, EXPR) \
	extern "C" int64_t gdjit_util_##NAME(int64_t p_a) { \
		return (EXPR); \
	}
#define GDJIT_UTIL_I2_I(NAME, EXPR) \
	extern "C" int64_t gdjit_util_##NAME(int64_t p_a, int64_t p_b) { \
		return (EXPR); \
	}
#define GDJIT_UTIL_I3_I(NAME, EXPR) \
	extern "C" int64_t gdjit_util_##NAME(int64_t p_a, int64_t p_b, int64_t p_c) { \
		return (EXPR); \
	}
#define GDJIT_UTIL_DI_I(NAME, EXPR) \
	extern "C" int64_t gdjit_util_##NAME(double p_a, int64_t p_b) { \
		return (EXPR); \
	}
#define GDJIT_UTIL_D0_D(NAME, EXPR) \
	extern "C" double gdjit_util_##NAME() { \
		return (EXPR); \
	}
#define GDJIT_UTIL_D0_I(NAME, EXPR) \
	extern "C" int64_t gdjit_util_##NAME() { \
		return (EXPR); \
	}

GDJIT_UTIL_D1_D(absf, VariantUtilityFunctions::absf(p_x))
GDJIT_UTIL_D1_D(signf, VariantUtilityFunctions::signf(p_x))
GDJIT_UTIL_D1_D(sin, VariantUtilityFunctions::sin(p_x))
GDJIT_UTIL_D1_D(cos, VariantUtilityFunctions::cos(p_x))
GDJIT_UTIL_D1_D(tan, VariantUtilityFunctions::tan(p_x))
GDJIT_UTIL_D1_D(asin, VariantUtilityFunctions::asin(p_x))
GDJIT_UTIL_D1_D(acos, VariantUtilityFunctions::acos(p_x))
GDJIT_UTIL_D1_D(atan, VariantUtilityFunctions::atan(p_x))
GDJIT_UTIL_D1_D(sinh, VariantUtilityFunctions::sinh(p_x))
GDJIT_UTIL_D1_D(cosh, VariantUtilityFunctions::cosh(p_x))
GDJIT_UTIL_D1_D(tanh, VariantUtilityFunctions::tanh(p_x))
GDJIT_UTIL_D1_D(asinh, VariantUtilityFunctions::asinh(p_x))
GDJIT_UTIL_D1_D(acosh, VariantUtilityFunctions::acosh(p_x))
GDJIT_UTIL_D1_D(atanh, VariantUtilityFunctions::atanh(p_x))
GDJIT_UTIL_D1_D(deg_to_rad, VariantUtilityFunctions::deg_to_rad(p_x))
GDJIT_UTIL_D1_D(rad_to_deg, VariantUtilityFunctions::rad_to_deg(p_x))
GDJIT_UTIL_D1_D(linear_to_db, VariantUtilityFunctions::linear_to_db(p_x))
GDJIT_UTIL_D1_D(db_to_linear, VariantUtilityFunctions::db_to_linear(p_x))
GDJIT_UTIL_D1_D(floorf, VariantUtilityFunctions::floorf(p_x))
GDJIT_UTIL_D1_D(ceilf, VariantUtilityFunctions::ceilf(p_x))
GDJIT_UTIL_D1_D(roundf, VariantUtilityFunctions::roundf(p_x))
GDJIT_UTIL_D1_D(sqrt, VariantUtilityFunctions::sqrt(p_x))
GDJIT_UTIL_D1_D(log, VariantUtilityFunctions::log(p_x))
GDJIT_UTIL_D1_D(exp, VariantUtilityFunctions::exp(p_x))
GDJIT_UTIL_D1_I(is_nan, VariantUtilityFunctions::is_nan(p_x) ? 1 : 0)
GDJIT_UTIL_D1_I(is_inf, VariantUtilityFunctions::is_inf(p_x) ? 1 : 0)
GDJIT_UTIL_D1_I(is_finite, VariantUtilityFunctions::is_finite(p_x) ? 1 : 0)
GDJIT_UTIL_D1_I(is_zero_approx, VariantUtilityFunctions::is_zero_approx(p_x) ? 1 : 0)
GDJIT_UTIL_D1_I(floori, VariantUtilityFunctions::floori(p_x))
GDJIT_UTIL_D1_I(ceili, VariantUtilityFunctions::ceili(p_x))
GDJIT_UTIL_D1_I(roundi, VariantUtilityFunctions::roundi(p_x))
GDJIT_UTIL_D2_D(pow, VariantUtilityFunctions::pow(p_a, p_b))
GDJIT_UTIL_D2_D(minf, VariantUtilityFunctions::minf(p_a, p_b))
GDJIT_UTIL_D2_D(maxf, VariantUtilityFunctions::maxf(p_a, p_b))
GDJIT_UTIL_D2_D(fmod, VariantUtilityFunctions::fmod(p_a, p_b))
GDJIT_UTIL_D2_D(fposmod, VariantUtilityFunctions::fposmod(p_a, p_b))
GDJIT_UTIL_D2_D(atan2, VariantUtilityFunctions::atan2(p_a, p_b))
GDJIT_UTIL_D2_D(snappedf, VariantUtilityFunctions::snappedf(p_a, p_b))
GDJIT_UTIL_D2_D(pingpong, VariantUtilityFunctions::pingpong(p_a, p_b))
GDJIT_UTIL_D2_D(angle_difference, VariantUtilityFunctions::angle_difference(p_a, p_b))
GDJIT_UTIL_D2_D(randf_range, VariantUtilityFunctions::randf_range(p_a, p_b))
GDJIT_UTIL_D2_D(randfn, VariantUtilityFunctions::randfn(p_a, p_b))
GDJIT_UTIL_D2_I(is_equal_approx, VariantUtilityFunctions::is_equal_approx(p_a, p_b) ? 1 : 0)
GDJIT_UTIL_D3_D(clampf, VariantUtilityFunctions::clampf(p_a, p_b, p_c))
GDJIT_UTIL_D3_D(lerpf, VariantUtilityFunctions::lerpf(p_a, p_b, p_c))
GDJIT_UTIL_D3_D(inverse_lerp, VariantUtilityFunctions::inverse_lerp(p_a, p_b, p_c))
GDJIT_UTIL_D3_D(smoothstep, VariantUtilityFunctions::smoothstep(p_a, p_b, p_c))
GDJIT_UTIL_D3_D(move_toward, VariantUtilityFunctions::move_toward(p_a, p_b, p_c))
GDJIT_UTIL_D3_D(lerp_angle, VariantUtilityFunctions::lerp_angle(p_a, p_b, p_c))
GDJIT_UTIL_D3_D(rotate_toward, VariantUtilityFunctions::rotate_toward(p_a, p_b, p_c))
GDJIT_UTIL_D3_D(wrapf, VariantUtilityFunctions::wrapf(p_a, p_b, p_c))
GDJIT_UTIL_D5_D(remap, VariantUtilityFunctions::remap(p_a, p_b, p_c, p_d, p_e))
GDJIT_UTIL_I1_I(nearest_po2, VariantUtilityFunctions::nearest_po2(p_a))
GDJIT_UTIL_I2_I(randi_range, VariantUtilityFunctions::randi_range(p_a, p_b))
GDJIT_UTIL_I2_I(posmod, VariantUtilityFunctions::posmod(p_a, p_b))
GDJIT_UTIL_I3_I(wrapi, VariantUtilityFunctions::wrapi(p_a, p_b, p_c))
GDJIT_UTIL_DI_I(snappedi, VariantUtilityFunctions::snappedi(p_a, p_b))
GDJIT_UTIL_D0_D(randf, VariantUtilityFunctions::randf())
GDJIT_UTIL_D0_I(randi, VariantUtilityFunctions::randi())

#undef GDJIT_UTIL_D1_D
#undef GDJIT_UTIL_D1_I
#undef GDJIT_UTIL_D2_D
#undef GDJIT_UTIL_D2_I
#undef GDJIT_UTIL_D3_D
#undef GDJIT_UTIL_D5_D
#undef GDJIT_UTIL_I1_I
#undef GDJIT_UTIL_I2_I
#undef GDJIT_UTIL_I3_I
#undef GDJIT_UTIL_DI_I
#undef GDJIT_UTIL_D0_D
#undef GDJIT_UTIL_D0_I

extern "C" int64_t gdjit_util_abs(void *p_dst, const void *p_a) {
	if (!p_dst || !p_a) {
		return 0;
	}
	Callable::CallError err;
	Variant ret = VariantUtilityFunctions::abs(*(const Variant *)p_a, err);
	if (err.error != Callable::CallError::CALL_OK) {
		return 0;
	}
	*(Variant *)p_dst = ret;
	return 1;
}

extern "C" int64_t gdjit_util_sign(void *p_dst, const void *p_a) {
	if (!p_dst || !p_a) {
		return 0;
	}
	Callable::CallError err;
	Variant ret = VariantUtilityFunctions::sign(*(const Variant *)p_a, err);
	if (err.error != Callable::CallError::CALL_OK) {
		return 0;
	}
	*(Variant *)p_dst = ret;
	return 1;
}

extern "C" int64_t gdjit_util_floor(void *p_dst, const void *p_a) {
	if (!p_dst || !p_a) {
		return 0;
	}
	Callable::CallError err;
	Variant ret = VariantUtilityFunctions::floor(*(const Variant *)p_a, err);
	if (err.error != Callable::CallError::CALL_OK) {
		return 0;
	}
	*(Variant *)p_dst = ret;
	return 1;
}

extern "C" int64_t gdjit_util_ceil(void *p_dst, const void *p_a) {
	if (!p_dst || !p_a) {
		return 0;
	}
	Callable::CallError err;
	Variant ret = VariantUtilityFunctions::ceil(*(const Variant *)p_a, err);
	if (err.error != Callable::CallError::CALL_OK) {
		return 0;
	}
	*(Variant *)p_dst = ret;
	return 1;
}

extern "C" int64_t gdjit_util_round(void *p_dst, const void *p_a) {
	if (!p_dst || !p_a) {
		return 0;
	}
	Callable::CallError err;
	Variant ret = VariantUtilityFunctions::round(*(const Variant *)p_a, err);
	if (err.error != Callable::CallError::CALL_OK) {
		return 0;
	}
	*(Variant *)p_dst = ret;
	return 1;
}

extern "C" int64_t gdjit_util_clamp(void *p_dst, const void *p_a, const void *p_b, const void *p_c) {
	if (!p_dst || !p_a || !p_b || !p_c) {
		return 0;
	}
	Callable::CallError err;
	Variant ret = VariantUtilityFunctions::clamp(*(const Variant *)p_a, *(const Variant *)p_b, *(const Variant *)p_c, err);
	if (err.error != Callable::CallError::CALL_OK) {
		return 0;
	}
	*(Variant *)p_dst = ret;
	return 1;
}

static void gdjit_register_builtin_externals(GDJITExternalLoader p_loader, void *p_ctx);

extern "C" float gdjit_vec_sqrtf(float p_x);
extern "C" int64_t gdjit_variant_ensure_struct(void *p_variant, int64_t p_type);

void gdjit_register_helper_externals(GDJITExternalLoader p_loader, void *p_ctx) {
#define GDJIT_REG_FN(FN) p_loader(p_ctx, #FN, (void *)&FN)
	GDJIT_REG_FN(gdjit_util_absf);
	GDJIT_REG_FN(gdjit_util_signf);
	GDJIT_REG_FN(gdjit_util_sin);
	GDJIT_REG_FN(gdjit_util_cos);
	GDJIT_REG_FN(gdjit_util_tan);
	GDJIT_REG_FN(gdjit_util_asin);
	GDJIT_REG_FN(gdjit_util_acos);
	GDJIT_REG_FN(gdjit_util_atan);
	GDJIT_REG_FN(gdjit_util_sinh);
	GDJIT_REG_FN(gdjit_util_cosh);
	GDJIT_REG_FN(gdjit_util_tanh);
	GDJIT_REG_FN(gdjit_util_asinh);
	GDJIT_REG_FN(gdjit_util_acosh);
	GDJIT_REG_FN(gdjit_util_atanh);
	GDJIT_REG_FN(gdjit_util_deg_to_rad);
	GDJIT_REG_FN(gdjit_util_rad_to_deg);
	GDJIT_REG_FN(gdjit_util_linear_to_db);
	GDJIT_REG_FN(gdjit_util_db_to_linear);
	GDJIT_REG_FN(gdjit_util_floorf);
	GDJIT_REG_FN(gdjit_util_ceilf);
	GDJIT_REG_FN(gdjit_util_roundf);
	GDJIT_REG_FN(gdjit_util_sqrt);
	GDJIT_REG_FN(gdjit_util_log);
	GDJIT_REG_FN(gdjit_util_exp);
	GDJIT_REG_FN(gdjit_util_is_nan);
	GDJIT_REG_FN(gdjit_util_is_inf);
	GDJIT_REG_FN(gdjit_util_is_finite);
	GDJIT_REG_FN(gdjit_util_is_zero_approx);
	GDJIT_REG_FN(gdjit_util_floori);
	GDJIT_REG_FN(gdjit_util_ceili);
	GDJIT_REG_FN(gdjit_util_roundi);
	GDJIT_REG_FN(gdjit_util_pow);
	GDJIT_REG_FN(gdjit_util_minf);
	GDJIT_REG_FN(gdjit_util_maxf);
	GDJIT_REG_FN(gdjit_util_fmod);
	GDJIT_REG_FN(gdjit_util_fposmod);
	GDJIT_REG_FN(gdjit_util_atan2);
	GDJIT_REG_FN(gdjit_util_snappedf);
	GDJIT_REG_FN(gdjit_util_pingpong);
	GDJIT_REG_FN(gdjit_util_angle_difference);
	GDJIT_REG_FN(gdjit_util_randf_range);
	GDJIT_REG_FN(gdjit_util_randfn);
	GDJIT_REG_FN(gdjit_util_is_equal_approx);
	GDJIT_REG_FN(gdjit_util_clampf);
	GDJIT_REG_FN(gdjit_util_lerpf);
	GDJIT_REG_FN(gdjit_util_inverse_lerp);
	GDJIT_REG_FN(gdjit_util_smoothstep);
	GDJIT_REG_FN(gdjit_util_move_toward);
	GDJIT_REG_FN(gdjit_util_lerp_angle);
	GDJIT_REG_FN(gdjit_util_rotate_toward);
	GDJIT_REG_FN(gdjit_util_wrapf);
	GDJIT_REG_FN(gdjit_util_remap);
	GDJIT_REG_FN(gdjit_util_nearest_po2);
	GDJIT_REG_FN(gdjit_util_randi_range);
	GDJIT_REG_FN(gdjit_util_posmod);
	GDJIT_REG_FN(gdjit_util_wrapi);
	GDJIT_REG_FN(gdjit_util_snappedi);
	GDJIT_REG_FN(gdjit_util_randf);
	GDJIT_REG_FN(gdjit_util_randi);
	GDJIT_REG_FN(gdjit_util_abs);
	GDJIT_REG_FN(gdjit_util_sign);
	GDJIT_REG_FN(gdjit_util_floor);
	GDJIT_REG_FN(gdjit_util_ceil);
	GDJIT_REG_FN(gdjit_util_round);
	GDJIT_REG_FN(gdjit_util_clamp);
	GDJIT_REG_FN(gdjit_inline_prepare_dynamic);
	GDJIT_REG_FN(gdjit_inline_prepare_dynamic_guard);
	GDJIT_REG_FN(gdjit_vec_sqrtf);
	GDJIT_REG_FN(gdjit_variant_ensure_struct);
#undef GDJIT_REG_FN
	gdjit_register_builtin_externals(p_loader, p_ctx);
}

extern "C" int64_t gdjit_variant_ensure_struct(void *p_variant, int64_t p_type) {
	if (!p_variant) {
		return 0;
	}
	Variant *v = (Variant *)p_variant;
	const Variant::Type want = Variant::Type(p_type);
	if (v->get_type() == want) {
		return 1;
	}
	Variant tmp;
	VariantInternal::initialize(&tmp, want);
	*v = tmp;
	return 1;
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

#define GDJIT_VEC2_0_D(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_vec2_##NAME(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a0; \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::VECTOR2) { \
			return 0; \
		} \
		const Vector2 &v = *VariantInternal::get_vector2(base); \
		*(Variant *)p_dst = Variant(double(EXPR)); \
		return 1; \
	}
#define GDJIT_VEC2_0_V(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_vec2_##NAME(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a0; \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::VECTOR2) { \
			return 0; \
		} \
		const Vector2 &v = *VariantInternal::get_vector2(base); \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_VEC2_1_VEC_D(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_vec2_##NAME(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::VECTOR2) { \
			return 0; \
		} \
		const Vector2 &v = *VariantInternal::get_vector2(base); \
		Vector2 other; \
		if (!jit_arg_vector2(p_a0, other)) { \
			return 0; \
		} \
		*(Variant *)p_dst = Variant(double(EXPR)); \
		return 1; \
	}
#define GDJIT_VEC2_2_VEC_D_VEC(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_vec2_##NAME(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::VECTOR2) { \
			return 0; \
		} \
		const Vector2 &v = *VariantInternal::get_vector2(base); \
		Vector2 other; \
		double weight = 0.0; \
		if (!jit_arg_vector2(p_a0, other) || !jit_arg_double(p_a1, weight)) { \
			return 0; \
		} \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_VEC3_0_D(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_vec3_##NAME(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a0; \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::VECTOR3) { \
			return 0; \
		} \
		const Vector3 &v = *VariantInternal::get_vector3(base); \
		*(Variant *)p_dst = Variant(double(EXPR)); \
		return 1; \
	}
#define GDJIT_VEC3_0_V(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_vec3_##NAME(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a0; \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::VECTOR3) { \
			return 0; \
		} \
		const Vector3 &v = *VariantInternal::get_vector3(base); \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_VEC3_1_VEC_D(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_vec3_##NAME(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::VECTOR3) { \
			return 0; \
		} \
		const Vector3 &v = *VariantInternal::get_vector3(base); \
		Vector3 other; \
		if (!jit_arg_vector3(p_a0, other)) { \
			return 0; \
		} \
		*(Variant *)p_dst = Variant(double(EXPR)); \
		return 1; \
	}
#define GDJIT_VEC3_1_VEC_V(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_vec3_##NAME(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::VECTOR3) { \
			return 0; \
		} \
		const Vector3 &v = *VariantInternal::get_vector3(base); \
		Vector3 other; \
		if (!jit_arg_vector3(p_a0, other)) { \
			return 0; \
		} \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_VEC3_2_VEC_D_VEC(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_vec3_##NAME(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::VECTOR3) { \
			return 0; \
		} \
		const Vector3 &v = *VariantInternal::get_vector3(base); \
		Vector3 other; \
		double weight = 0.0; \
		if (!jit_arg_vector3(p_a0, other) || !jit_arg_double(p_a1, weight)) { \
			return 0; \
		} \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}

GDJIT_VEC2_0_D(length, v.length())
GDJIT_VEC2_0_D(length_squared, v.length_squared())
GDJIT_VEC2_0_V(normalized, v.normalized())
GDJIT_VEC2_0_D(angle, v.angle())
GDJIT_VEC2_1_VEC_D(dot, v.dot(other))
GDJIT_VEC2_1_VEC_D(distance_to, v.distance_to(other))
GDJIT_VEC2_1_VEC_D(distance_squared_to, v.distance_squared_to(other))
GDJIT_VEC2_1_VEC_D(angle_to, v.angle_to(other))
GDJIT_VEC2_1_VEC_D(angle_to_point, v.angle_to_point(other))
GDJIT_VEC2_2_VEC_D_VEC(move_toward, v.move_toward(other, real_t(weight)))
GDJIT_VEC2_2_VEC_D_VEC(lerp, v.lerp(other, real_t(weight)))

GDJIT_VEC3_0_D(length, v.length())
GDJIT_VEC3_0_D(length_squared, v.length_squared())
GDJIT_VEC3_0_V(normalized, v.normalized())
GDJIT_VEC3_1_VEC_D(dot, v.dot(other))
GDJIT_VEC3_1_VEC_D(distance_to, v.distance_to(other))
GDJIT_VEC3_1_VEC_D(distance_squared_to, v.distance_squared_to(other))
GDJIT_VEC3_1_VEC_D(angle_to, v.angle_to(other))
GDJIT_VEC3_1_VEC_V(cross, v.cross(other))
GDJIT_VEC3_2_VEC_D_VEC(move_toward, v.move_toward(other, real_t(weight)))
GDJIT_VEC3_2_VEC_D_VEC(lerp, v.lerp(other, real_t(weight)))

#undef GDJIT_VEC2_0_D
#undef GDJIT_VEC2_0_V
#undef GDJIT_VEC2_1_VEC_D
#undef GDJIT_VEC2_2_VEC_D_VEC
#undef GDJIT_VEC3_0_D
#undef GDJIT_VEC3_0_V
#undef GDJIT_VEC3_1_VEC_D
#undef GDJIT_VEC3_1_VEC_V
#undef GDJIT_VEC3_2_VEC_D_VEC

extern "C" int64_t gdjit_bm_array_size(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a0;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::ARRAY) {
		return 0;
	}
	Array *arr = VariantInternal::get_array(base);
	*(Variant *)p_dst = Variant(int64_t(arr->size()));
	return 1;
}

extern "C" int64_t gdjit_bm_array_append(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_dst;
	(void)p_a1;
	(void)p_a2;
	if (!p_base || !p_a0) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::ARRAY) {
		return 0;
	}
	VariantInternal::get_array(base)->push_back(*(const Variant *)p_a0);
	return 1;
}

extern "C" int64_t gdjit_bm_array_push_back(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	return gdjit_bm_array_append(p_dst, p_base, p_a0, p_a1, p_a2);
}

extern "C" int64_t gdjit_bm_array_push_front(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_dst;
	(void)p_a1;
	(void)p_a2;
	if (!p_base || !p_a0) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::ARRAY) {
		return 0;
	}
	VariantInternal::get_array(base)->push_front(*(const Variant *)p_a0);
	return 1;
}

extern "C" int64_t gdjit_bm_array_pop_back(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a0;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::ARRAY) {
		return 0;
	}
	*(Variant *)p_dst = VariantInternal::get_array(base)->pop_back();
	return 1;
}

extern "C" int64_t gdjit_bm_array_pop_front(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a0;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::ARRAY) {
		return 0;
	}
	*(Variant *)p_dst = VariantInternal::get_array(base)->pop_front();
	return 1;
}

extern "C" int64_t gdjit_bm_array_has(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::ARRAY) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_array(base)->has(*(const Variant *)p_a0));
	return 1;
}

extern "C" int64_t gdjit_bm_array_find(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::ARRAY) {
		return 0;
	}
	int64_t from = 0;
	if (p_a1 && !jit_arg_int(p_a1, from)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_array(base)->find(*(const Variant *)p_a0, int(from))));
	return 1;
}

extern "C" int64_t gdjit_bm_array_clear(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_dst;
	(void)p_a0;
	(void)p_a1;
	(void)p_a2;
	if (!p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::ARRAY) {
		return 0;
	}
	VariantInternal::get_array(base)->clear();
	return 1;
}

extern "C" int64_t gdjit_bm_array_resize(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a1;
	(void)p_a2;
	if (!p_base || !p_a0) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::ARRAY) {
		return 0;
	}
	int64_t size = 0;
	if (!jit_arg_int(p_a0, size)) {
		return 0;
	}
	const Error err = VariantInternal::get_array(base)->resize(int(size));
	if (p_dst) {
		*(Variant *)p_dst = Variant(int64_t(err));
	}
	return 1;
}

extern "C" int64_t gdjit_bm_dict_size(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a0;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::DICTIONARY) {
		return 0;
	}
	*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_dictionary(base)->size()));
	return 1;
}

extern "C" int64_t gdjit_bm_dict_has(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::DICTIONARY) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_dictionary(base)->has(*(const Variant *)p_a0));
	return 1;
}

extern "C" int64_t gdjit_bm_dict_get(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::DICTIONARY) {
		return 0;
	}
	Dictionary *dict = VariantInternal::get_dictionary(base);
	if (p_a1) {
		*(Variant *)p_dst = dict->get(*(const Variant *)p_a0, *(const Variant *)p_a1);
	} else {
		*(Variant *)p_dst = dict->get(*(const Variant *)p_a0, Variant());
	}
	return 1;
}

extern "C" int64_t gdjit_bm_dict_erase(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::DICTIONARY) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_dictionary(base)->erase(*(const Variant *)p_a0));
	return 1;
}

extern "C" int64_t gdjit_bm_dict_clear(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_dst;
	(void)p_a0;
	(void)p_a1;
	(void)p_a2;
	if (!p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::DICTIONARY) {
		return 0;
	}
	VariantInternal::get_dictionary(base)->clear();
	return 1;
}

extern "C" int64_t gdjit_bm_dict_keys(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a0;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::DICTIONARY) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_dictionary(base)->keys());
	return 1;
}

extern "C" int64_t gdjit_bm_dict_values(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_a0;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	Variant *base = (Variant *)p_base;
	if (base->get_type() != Variant::DICTIONARY) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_dictionary(base)->values());
	return 1;
}

#define GDJIT_DEF_PACKED_OPS(TAG, ENUM, GETTER, APPEND_BODY) \
	extern "C" int64_t gdjit_bm_packed_##TAG##_size(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a0; \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		Variant *base = (Variant *)p_base; \
		if (base->get_type() != ENUM) { \
			return 0; \
		} \
		*(Variant *)p_dst = Variant(int64_t(VariantInternal::GETTER(base)->size())); \
		return 1; \
	} \
	extern "C" int64_t gdjit_bm_packed_##TAG##_resize(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_base || !p_a0) { \
			return 0; \
		} \
		Variant *base = (Variant *)p_base; \
		if (base->get_type() != ENUM) { \
			return 0; \
		} \
		int64_t size = 0; \
		if (!jit_arg_int(p_a0, size)) { \
			return 0; \
		} \
		const Error err = VariantInternal::GETTER(base)->resize_initialized(int(size)); \
		if (p_dst) { \
			*(Variant *)p_dst = Variant(int64_t(err)); \
		} \
		return 1; \
	} \
	extern "C" int64_t gdjit_bm_packed_##TAG##_append(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_base || !p_a0) { \
			return 0; \
		} \
		Variant *base = (Variant *)p_base; \
		if (base->get_type() != ENUM) { \
			return 0; \
		} \
		auto *arr = VariantInternal::GETTER(base); \
		bool append_ok = true; \
		APPEND_BODY \
		if (p_dst) { \
			*(Variant *)p_dst = Variant(append_ok); \
		} \
		return 1; \
	} \
	extern "C" int64_t gdjit_bm_packed_##TAG##_push_back(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) { \
		return gdjit_bm_packed_##TAG##_append(p_dst, p_base, p_a0, p_a1, p_a2); \
	}

GDJIT_DEF_PACKED_OPS(byte_array, Variant::PACKED_BYTE_ARRAY, get_byte_array, int64_t v = 0; if (!jit_arg_int(p_a0, v)) { return 0; } append_ok = arr->push_back(uint8_t(v));)
GDJIT_DEF_PACKED_OPS(int32_array, Variant::PACKED_INT32_ARRAY, get_int32_array, int64_t v = 0; if (!jit_arg_int(p_a0, v)) { return 0; } append_ok = arr->push_back(int32_t(v));)
GDJIT_DEF_PACKED_OPS(int64_array, Variant::PACKED_INT64_ARRAY, get_int64_array, int64_t v = 0; if (!jit_arg_int(p_a0, v)) { return 0; } append_ok = arr->push_back(v);)
GDJIT_DEF_PACKED_OPS(float32_array, Variant::PACKED_FLOAT32_ARRAY, get_float32_array, double v = 0.0; if (!jit_arg_double(p_a0, v)) { return 0; } append_ok = arr->push_back(float(v));)
GDJIT_DEF_PACKED_OPS(float64_array, Variant::PACKED_FLOAT64_ARRAY, get_float64_array, double v = 0.0; if (!jit_arg_double(p_a0, v)) { return 0; } append_ok = arr->push_back(v);)
GDJIT_DEF_PACKED_OPS(string_array, Variant::PACKED_STRING_ARRAY, get_string_array, const String *v = nullptr; if (!jit_arg_string(p_a0, v)) { return 0; } append_ok = arr->push_back(*v);)
GDJIT_DEF_PACKED_OPS(vector2_array, Variant::PACKED_VECTOR2_ARRAY, get_vector2_array, Vector2 v; if (!jit_arg_vector2(p_a0, v)) { return 0; } append_ok = arr->push_back(v);)
GDJIT_DEF_PACKED_OPS(vector3_array, Variant::PACKED_VECTOR3_ARRAY, get_vector3_array, Vector3 v; if (!jit_arg_vector3(p_a0, v)) { return 0; } append_ok = arr->push_back(v);)
GDJIT_DEF_PACKED_OPS(color_array, Variant::PACKED_COLOR_ARRAY, get_color_array, if (((const Variant *)p_a0)->get_type() != Variant::COLOR) { return 0; } append_ok = arr->push_back(*VariantInternal::get_color((const Variant *)p_a0));)
GDJIT_DEF_PACKED_OPS(vector4_array, Variant::PACKED_VECTOR4_ARRAY, get_vector4_array, if (((const Variant *)p_a0)->get_type() != Variant::VECTOR4) { return 0; } append_ok = arr->push_back(*VariantInternal::get_vector4((const Variant *)p_a0));)

#undef GDJIT_DEF_PACKED_OPS

#define GDJIT_DEF_STRING_PLAIN(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_string_##NAME(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) { \
		(void)p_a0; \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::STRING) { \
			return 0; \
		} \
		const String &str = *VariantInternal::get_string(base); \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_DEF_STRING_1STR(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_string_##NAME(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) { \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base || !p_a0) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::STRING) { \
			return 0; \
		} \
		const String *arg = nullptr; \
		if (!jit_arg_string(reinterpret_cast<const void *>(p_a0), arg)) { \
			return 0; \
		} \
		const String &str = *VariantInternal::get_string(base); \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_DEF_STRING_1INT(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_string_##NAME(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) { \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::STRING) { \
			return 0; \
		} \
		const String &str = *VariantInternal::get_string(base); \
		const int64_t v = p_a0; \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_DEF_STRING_2INT(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_string_##NAME(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) { \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::STRING) { \
			return 0; \
		} \
		const String &str = *VariantInternal::get_string(base); \
		const int64_t v0 = p_a0; \
		const int64_t v1 = p_a1; \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_DEF_STRING_1STR1INT(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_string_##NAME(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) { \
		(void)p_a2; \
		if (!p_dst || !p_base || !p_a0) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::STRING) { \
			return 0; \
		} \
		const String *arg = nullptr; \
		if (!jit_arg_string(reinterpret_cast<const void *>(p_a0), arg)) { \
			return 0; \
		} \
		const String &str = *VariantInternal::get_string(base); \
		const int64_t v = p_a1; \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_DEF_STRING_1STR2INT(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_string_##NAME(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) { \
		if (!p_dst || !p_base || !p_a0) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::STRING) { \
			return 0; \
		} \
		const String *arg = nullptr; \
		if (!jit_arg_string(reinterpret_cast<const void *>(p_a0), arg)) { \
			return 0; \
		} \
		const String &str = *VariantInternal::get_string(base); \
		const int64_t v0 = p_a1; \
		const int64_t v1 = p_a2; \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_DEF_STRING_1INT1STR(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_string_##NAME(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) { \
		(void)p_a2; \
		if (!p_dst || !p_base || !p_a1) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::STRING) { \
			return 0; \
		} \
		const String *arg = nullptr; \
		if (!jit_arg_string(reinterpret_cast<const void *>(p_a1), arg)) { \
			return 0; \
		} \
		const String &str = *VariantInternal::get_string(base); \
		const int64_t v = p_a0; \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_DEF_STRING_1INT1STROPT(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_string_##NAME(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) { \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::STRING) { \
			return 0; \
		} \
		const String *arg = nullptr; \
		if (p_a1 && !jit_arg_string(reinterpret_cast<const void *>(p_a1), arg)) { \
			return 0; \
		} \
		const String &str = *VariantInternal::get_string(base); \
		const int64_t v = p_a0; \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_DEF_STRING_1BOOL(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_string_##NAME(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) { \
		(void)p_a1; \
		(void)p_a2; \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::STRING) { \
			return 0; \
		} \
		const String &str = *VariantInternal::get_string(base); \
		const bool v = p_a0 != 0; \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}
#define GDJIT_DEF_STRING_1STR1BOOL1INT(NAME, EXPR) \
	extern "C" int64_t gdjit_bm_string_##NAME(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) { \
		if (!p_dst || !p_base) { \
			return 0; \
		} \
		const Variant *base = (const Variant *)p_base; \
		if (base->get_type() != Variant::STRING) { \
			return 0; \
		} \
		const String *arg = nullptr; \
		if (p_a0 && !jit_arg_string(reinterpret_cast<const void *>(p_a0), arg)) { \
			return 0; \
		} \
		const String &str = *VariantInternal::get_string(base); \
		const String &delim = arg ? *arg : String(); \
		const bool allow_empty = p_a1 != 0; \
		const int64_t maxsplit = p_a2; \
		*(Variant *)p_dst = Variant(EXPR); \
		return 1; \
	}

GDJIT_DEF_STRING_PLAIN(length, int64_t(str.length()))
GDJIT_DEF_STRING_PLAIN(is_empty, str.is_empty())
GDJIT_DEF_STRING_PLAIN(to_lower, str.to_lower())
GDJIT_DEF_STRING_PLAIN(to_upper, str.to_upper())
GDJIT_DEF_STRING_PLAIN(reverse, str.reverse())
GDJIT_DEF_STRING_PLAIN(capitalize, str.capitalize())
GDJIT_DEF_STRING_PLAIN(to_camel_case, str.to_camel_case())
GDJIT_DEF_STRING_PLAIN(to_pascal_case, str.to_pascal_case())
GDJIT_DEF_STRING_PLAIN(to_snake_case, str.to_snake_case())
GDJIT_DEF_STRING_PLAIN(to_kebab_case, str.to_kebab_case())
GDJIT_DEF_STRING_PLAIN(strip_escapes, str.strip_escapes())
GDJIT_DEF_STRING_PLAIN(dedent, str.dedent())
GDJIT_DEF_STRING_PLAIN(simplify_path, str.simplify_path())
GDJIT_DEF_STRING_PLAIN(get_base_dir, str.get_base_dir())
GDJIT_DEF_STRING_PLAIN(get_file, str.get_file())
GDJIT_DEF_STRING_PLAIN(get_extension, str.get_extension())
GDJIT_DEF_STRING_PLAIN(get_basename, str.get_basename())
GDJIT_DEF_STRING_PLAIN(md5_text, str.md5_text())
GDJIT_DEF_STRING_PLAIN(sha1_text, str.sha1_text())
GDJIT_DEF_STRING_PLAIN(sha256_text, str.sha256_text())
GDJIT_DEF_STRING_PLAIN(uri_encode, str.uri_encode())
GDJIT_DEF_STRING_PLAIN(uri_decode, str.uri_decode())
GDJIT_DEF_STRING_PLAIN(uri_file_decode, str.uri_file_decode())
GDJIT_DEF_STRING_PLAIN(c_escape, str.c_escape())
GDJIT_DEF_STRING_PLAIN(c_unescape, str.c_unescape())
GDJIT_DEF_STRING_PLAIN(json_escape, str.json_escape())
GDJIT_DEF_STRING_PLAIN(xml_unescape, str.xml_unescape())
GDJIT_DEF_STRING_PLAIN(validate_node_name, str.validate_node_name())
GDJIT_DEF_STRING_PLAIN(validate_filename, str.validate_filename())
GDJIT_DEF_STRING_PLAIN(is_absolute_path, str.is_absolute_path())
GDJIT_DEF_STRING_PLAIN(is_relative_path, str.is_relative_path())
GDJIT_DEF_STRING_PLAIN(is_valid_int, str.is_valid_int())
GDJIT_DEF_STRING_PLAIN(is_valid_float, str.is_valid_float())
GDJIT_DEF_STRING_PLAIN(is_valid_html_color, str.is_valid_html_color())
GDJIT_DEF_STRING_PLAIN(is_valid_ip_address, str.is_valid_ip_address())
GDJIT_DEF_STRING_PLAIN(is_valid_filename, str.is_valid_filename())
GDJIT_DEF_STRING_PLAIN(is_valid_identifier, str.is_valid_identifier())
GDJIT_DEF_STRING_PLAIN(is_valid_ascii_identifier, str.is_valid_ascii_identifier())
GDJIT_DEF_STRING_PLAIN(is_valid_unicode_identifier, str.is_valid_unicode_identifier())
GDJIT_DEF_STRING_PLAIN(to_int, str.to_int())
GDJIT_DEF_STRING_PLAIN(to_float, str.to_float())
GDJIT_DEF_STRING_PLAIN(hex_to_int, str.hex_to_int())
GDJIT_DEF_STRING_PLAIN(bin_to_int, str.bin_to_int())
GDJIT_DEF_STRING_PLAIN(hash, int64_t(str.hash()))

GDJIT_DEF_STRING_1STR(is_subsequence_of, str.is_subsequence_of(*arg))
GDJIT_DEF_STRING_1STR(is_subsequence_ofn, str.is_subsequence_ofn(*arg))
GDJIT_DEF_STRING_1STR(similarity, double(str.similarity(*arg)))
GDJIT_DEF_STRING_1STR(casecmp_to, int64_t(str.casecmp_to(*arg)))
GDJIT_DEF_STRING_1STR(nocasecmp_to, int64_t(str.nocasecmp_to(*arg)))
GDJIT_DEF_STRING_1STR(naturalcasecmp_to, int64_t(str.naturalcasecmp_to(*arg)))
GDJIT_DEF_STRING_1STR(naturalnocasecmp_to, int64_t(str.naturalnocasecmp_to(*arg)))
GDJIT_DEF_STRING_1STR(filecasecmp_to, int64_t(str.filecasecmp_to(*arg)))
GDJIT_DEF_STRING_1STR(filenocasecmp_to, int64_t(str.filenocasecmp_to(*arg)))
GDJIT_DEF_STRING_1STR(match, str.match(*arg))
GDJIT_DEF_STRING_1STR(matchn, str.matchn(*arg))
GDJIT_DEF_STRING_1STR(containsn, str.containsn(*arg))
GDJIT_DEF_STRING_1STR(lstrip, str.lstrip(*arg))
GDJIT_DEF_STRING_1STR(rstrip, str.rstrip(*arg))
GDJIT_DEF_STRING_1STR(trim_prefix, str.trim_prefix(*arg))
GDJIT_DEF_STRING_1STR(trim_suffix, str.trim_suffix(*arg))
GDJIT_DEF_STRING_1STR(path_join, str.path_join(*arg))
GDJIT_DEF_STRING_1STR(indent, str.indent(*arg))
GDJIT_DEF_STRING_1STR(get_slice_count, int64_t(str.get_slice_count(*arg)))

GDJIT_DEF_STRING_1INT(repeat, str.repeat(int(v)))
GDJIT_DEF_STRING_1INT(left, str.left(int(v)))
GDJIT_DEF_STRING_1INT(right, str.right(int(v)))
GDJIT_DEF_STRING_1INT(unicode_at, int64_t(str.unicode_at(int(v))))
GDJIT_DEF_STRING_1INT(pad_decimals, str.pad_decimals(int(v)))
GDJIT_DEF_STRING_1INT(pad_zeros, str.pad_zeros(int(v)))
GDJIT_DEF_STRING_2INT(get_slicec, str.get_slicec(char32_t(v0), int(v1)))
GDJIT_DEF_STRING_1STR1INT(get_slice, str.get_slice(*arg, int(v)))
GDJIT_DEF_STRING_1STR1INT(findn, int64_t(str.findn(*arg, int(v))))
GDJIT_DEF_STRING_1STR1INT(rfind, int64_t(str.rfind(*arg, int(v))))
GDJIT_DEF_STRING_1STR1INT(rfindn, int64_t(str.rfindn(*arg, int(v))))
GDJIT_DEF_STRING_1STR2INT(count, int64_t(str.count(*arg, int(v0), int(v1))))
GDJIT_DEF_STRING_1STR2INT(countn, int64_t(str.countn(*arg, int(v0), int(v1))))
GDJIT_DEF_STRING_1INT1STR(insert, str.insert(int(v), *arg))
GDJIT_DEF_STRING_1INT1STROPT(lpad, str.lpad(int(v), arg ? *arg : String(" ")))
GDJIT_DEF_STRING_1INT1STROPT(rpad, str.rpad(int(v), arg ? *arg : String(" ")))
GDJIT_DEF_STRING_1BOOL(is_valid_hex_number, str.is_valid_hex_number(v))
GDJIT_DEF_STRING_1BOOL(xml_escape, str.xml_escape(v))
GDJIT_DEF_STRING_1STR1BOOL1INT(split, str.split(delim, allow_empty, int(maxsplit)))
GDJIT_DEF_STRING_1STR1BOOL1INT(rsplit, str.rsplit(delim, allow_empty, int(maxsplit)))

extern "C" int64_t gdjit_bm_string_erase(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) {
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::STRING) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_string(base)->erase(int(p_a0), int(p_a1)));
	return 1;
}

#undef GDJIT_DEF_STRING_PLAIN
#undef GDJIT_DEF_STRING_1STR
#undef GDJIT_DEF_STRING_1INT
#undef GDJIT_DEF_STRING_2INT
#undef GDJIT_DEF_STRING_1STR1INT
#undef GDJIT_DEF_STRING_1STR2INT
#undef GDJIT_DEF_STRING_1INT1STR
#undef GDJIT_DEF_STRING_1INT1STROPT
#undef GDJIT_DEF_STRING_1BOOL
#undef GDJIT_DEF_STRING_1STR1BOOL1INT

extern "C" int64_t gdjit_bm_string_begins_with(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) {
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::STRING) {
		return 0;
	}
	const String *needle = nullptr;
	if (!jit_arg_string(reinterpret_cast<const void *>(p_a0), needle)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_string(base)->begins_with(*needle));
	return 1;
}

extern "C" int64_t gdjit_bm_string_ends_with(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) {
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::STRING) {
		return 0;
	}
	const String *needle = nullptr;
	if (!jit_arg_string(reinterpret_cast<const void *>(p_a0), needle)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_string(base)->ends_with(*needle));
	return 1;
}

extern "C" int64_t gdjit_bm_string_contains(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) {
	(void)p_a1;
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::STRING) {
		return 0;
	}
	const String *needle = nullptr;
	if (!jit_arg_string(reinterpret_cast<const void *>(p_a0), needle)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_string(base)->contains(*needle));
	return 1;
}

extern "C" int64_t gdjit_bm_string_find(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) {
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::STRING) {
		return 0;
	}
	const String *needle = nullptr;
	if (!jit_arg_string(reinterpret_cast<const void *>(p_a0), needle)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(int64_t(VariantInternal::get_string(base)->find(*needle, int(p_a1))));
	return 1;
}

extern "C" int64_t gdjit_bm_string_substr(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) {
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::STRING) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_string(base)->substr(int(p_a0), int(p_a1)));
	return 1;
}

extern "C" int64_t gdjit_bm_string_replace(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) {
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0 || !p_a1) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::STRING) {
		return 0;
	}
	const String *what = nullptr;
	const String *with = nullptr;
	if (!jit_arg_string(reinterpret_cast<const void *>(p_a0), what) || !jit_arg_string(reinterpret_cast<const void *>(p_a1), with)) {
		return 0;
	}
	String copy = *VariantInternal::get_string(base);
	*(Variant *)p_dst = Variant(copy.replace(*what, *with));
	return 1;
}

extern "C" int64_t gdjit_bm_string_strip_edges(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) {
	(void)p_a2;
	if (!p_dst || !p_base) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::STRING) {
		return 0;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_string(base)->strip_edges(p_a0 != 0, p_a1 != 0));
	return 1;
}

extern "C" int64_t gdjit_bm_string_format(void *p_dst, const void *p_base, int64_t p_a0, int64_t p_a1, int64_t p_a2) {
	(void)p_a2;
	if (!p_dst || !p_base || !p_a0) {
		return 0;
	}
	const Variant *base = (const Variant *)p_base;
	if (base->get_type() != Variant::STRING) {
		return 0;
	}
	String placeholder = "{_}";
	if (p_a1) {
		const String *ph = nullptr;
		if (!jit_arg_string(reinterpret_cast<const void *>(p_a1), ph)) {
			return 0;
		}
		placeholder = *ph;
	}
	*(Variant *)p_dst = Variant(VariantInternal::get_string(base)->format(*reinterpret_cast<const Variant *>(p_a0), placeholder));
	return 1;
}

extern "C" int64_t gdjit_bm_static_vec2_from_angle(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	double angle = 0.0;
	if (!jit_arg_double(p_a0, angle)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Vector2::from_angle(real_t(angle)));
	return 1;
}

extern "C" int64_t gdjit_bm_static_color_from_hsv(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	if (!p_dst) {
		return 0;
	}
	double h = 0.0;
	double s = 0.0;
	double v = 0.0;
	double a = 1.0;
	if (!jit_arg_double(p_a0, h) || !jit_arg_double(p_a1, s) || !jit_arg_double(p_a2, v)) {
		return 0;
	}
	if (p_base && !jit_arg_double(p_base, a)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Color::from_hsv(float(h), float(s), float(v), float(a)));
	return 1;
}

extern "C" int64_t gdjit_bm_static_string_chr(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	int64_t code = 0;
	if (!jit_arg_int(p_a0, code)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(String::chr(char32_t(code)));
	return 1;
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

extern "C" int64_t gdjit_bm_static_string_num_scientific(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	double v = 0.0;
	if (!jit_arg_double(p_a0, v)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(String::num_scientific(v));
	return 1;
}

extern "C" int64_t gdjit_bm_static_string_num(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	double v = 0.0;
	if (!jit_arg_double(p_a0, v)) {
		return 0;
	}
	int64_t decimals = -1;
	if (p_a1 && !jit_arg_int(p_a1, decimals)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(String::num(v, int(decimals)));
	return 1;
}

extern "C" int64_t gdjit_bm_static_string_num_int64(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	if (!p_dst) {
		return 0;
	}
	int64_t v = 0;
	if (!jit_arg_int(p_a0, v)) {
		return 0;
	}
	int64_t base = 10;
	bool cap = false;
	if (p_a1 && !jit_arg_int(p_a1, base)) {
		return 0;
	}
	if (p_a2 && !jit_arg_bool(p_a2, cap)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(String::num_int64(v, int(base), cap));
	return 1;
}

extern "C" int64_t gdjit_bm_static_string_num_uint64(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	if (!p_dst) {
		return 0;
	}
	int64_t v = 0;
	if (!jit_arg_int(p_a0, v)) {
		return 0;
	}
	int64_t base = 10;
	bool cap = false;
	if (p_a1 && !jit_arg_int(p_a1, base)) {
		return 0;
	}
	if (p_a2 && !jit_arg_bool(p_a2, cap)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(String::num_uint64(uint64_t(v), int(base), cap));
	return 1;
}

extern "C" int64_t gdjit_bm_static_string_humanize_size(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	int64_t v = 0;
	if (!jit_arg_int(p_a0, v)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(String::humanize_size(uint64_t(v)));
	return 1;
}

extern "C" int64_t gdjit_bm_static_vector3_octahedron_decode(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	Vector2 uv;
	if (!jit_arg_vector2(p_a0, uv)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Vector3::octahedron_decode(uv));
	return 1;
}

extern "C" int64_t gdjit_bm_static_quaternion_from_euler(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	Vector3 euler;
	if (!jit_arg_vector3(p_a0, euler)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Quaternion::from_euler(euler));
	return 1;
}

extern "C" int64_t gdjit_bm_static_color_hex(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	int64_t v = 0;
	if (!jit_arg_int(p_a0, v)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Color::hex(uint32_t(v)));
	return 1;
}

extern "C" int64_t gdjit_bm_static_color_hex64(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	int64_t v = 0;
	if (!jit_arg_int(p_a0, v)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Color::hex64(uint64_t(v)));
	return 1;
}

extern "C" int64_t gdjit_bm_static_color_html(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	const String *s = nullptr;
	if (!jit_arg_string(p_a0, s)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Color::html(*s));
	return 1;
}

extern "C" int64_t gdjit_bm_static_color_html_is_valid(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	const String *s = nullptr;
	if (!jit_arg_string(p_a0, s)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Color::html_is_valid(*s));
	return 1;
}

extern "C" int64_t gdjit_bm_static_color_from_string(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	const String *s = nullptr;
	if (!jit_arg_string(p_a0, s)) {
		return 0;
	}
	Color def;
	if (p_a1) {
		if (((const Variant *)p_a1)->get_type() != Variant::COLOR) {
			return 0;
		}
		def = *VariantInternal::get_color((const Variant *)p_a1);
	}
	*(Variant *)p_dst = Variant(Color::from_string(*s, def));
	return 1;
}

extern "C" int64_t gdjit_bm_static_color_from_ok_hsl(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	if (!p_dst) {
		return 0;
	}
	double h = 0.0, s = 0.0, l = 0.0, a = 1.0;
	if (!jit_arg_double(p_a0, h) || !jit_arg_double(p_a1, s) || !jit_arg_double(p_a2, l)) {
		return 0;
	}
	if (p_base && !jit_arg_double(p_base, a)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Color::from_ok_hsl(float(h), float(s), float(l), float(a)));
	return 1;
}

extern "C" int64_t gdjit_bm_static_color_from_rgbe9995(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	(void)p_base;
	(void)p_a1;
	(void)p_a2;
	if (!p_dst) {
		return 0;
	}
	int64_t v = 0;
	if (!jit_arg_int(p_a0, v)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Color::from_rgbe9995(uint32_t(v)));
	return 1;
}

extern "C" int64_t gdjit_bm_static_color_from_rgba8(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2) {
	if (!p_dst) {
		return 0;
	}
	int64_t r = 0, g = 0, b = 0, a = 255;
	if (!jit_arg_int(p_a0, r) || !jit_arg_int(p_a1, g) || !jit_arg_int(p_a2, b)) {
		return 0;
	}
	if (p_base && !jit_arg_int(p_base, a)) {
		return 0;
	}
	*(Variant *)p_dst = Variant(Color::from_rgba8(r, g, b, a));
	return 1;
}

extern "C" int64_t gdjit_validated_builtin_call(void *p_dst, void *p_base, const void *p_a0, const void *p_a1, const void *p_a2, const void *p_a3, int64_t p_argc, int64_t p_fn) {
	if (!p_dst || !p_base || !p_fn || p_argc < 0 || p_argc > 4) {
		return 0;
	}
	if ((p_argc > 0 && !p_a0) || (p_argc > 1 && !p_a1) || (p_argc > 2 && !p_a2) || (p_argc > 3 && !p_a3)) {
		return 0;
	}
	const Variant *args[4] = {
		reinterpret_cast<const Variant *>(p_a0),
		reinterpret_cast<const Variant *>(p_a1),
		reinterpret_cast<const Variant *>(p_a2),
		reinterpret_cast<const Variant *>(p_a3),
	};
	typedef void (*Evaluator)(Variant *, const Variant **, int, Variant *);
	reinterpret_cast<Evaluator>(uintptr_t(p_fn))(reinterpret_cast<Variant *>(p_base), args, int(p_argc), reinterpret_cast<Variant *>(p_dst));
	return 1;
}

static void gdjit_register_builtin_externals(GDJITExternalLoader p_loader, void *p_ctx) {
#define GDJIT_REG_FN(FN) p_loader(p_ctx, #FN, (void *)&FN)
	GDJIT_REG_FN(gdjit_validated_builtin_call);
	GDJIT_REG_FN(gdjit_bm_vec2_length);
	GDJIT_REG_FN(gdjit_bm_vec2_length_squared);
	GDJIT_REG_FN(gdjit_bm_vec2_normalized);
	GDJIT_REG_FN(gdjit_bm_vec2_dot);
	GDJIT_REG_FN(gdjit_bm_vec2_distance_to);
	GDJIT_REG_FN(gdjit_bm_vec2_distance_squared_to);
	GDJIT_REG_FN(gdjit_bm_vec2_angle);
	GDJIT_REG_FN(gdjit_bm_vec2_angle_to);
	GDJIT_REG_FN(gdjit_bm_vec2_angle_to_point);
	GDJIT_REG_FN(gdjit_bm_vec2_move_toward);
	GDJIT_REG_FN(gdjit_bm_vec2_lerp);
	GDJIT_REG_FN(gdjit_bm_vec3_length);
	GDJIT_REG_FN(gdjit_bm_vec3_length_squared);
	GDJIT_REG_FN(gdjit_bm_vec3_normalized);
	GDJIT_REG_FN(gdjit_bm_vec3_dot);
	GDJIT_REG_FN(gdjit_bm_vec3_cross);
	GDJIT_REG_FN(gdjit_bm_vec3_distance_to);
	GDJIT_REG_FN(gdjit_bm_vec3_distance_squared_to);
	GDJIT_REG_FN(gdjit_bm_vec3_angle_to);
	GDJIT_REG_FN(gdjit_bm_vec3_move_toward);
	GDJIT_REG_FN(gdjit_bm_vec3_lerp);
	GDJIT_REG_FN(gdjit_bm_array_size);
	GDJIT_REG_FN(gdjit_bm_array_append);
	GDJIT_REG_FN(gdjit_bm_array_push_back);
	GDJIT_REG_FN(gdjit_bm_array_push_front);
	GDJIT_REG_FN(gdjit_bm_array_pop_back);
	GDJIT_REG_FN(gdjit_bm_array_pop_front);
	GDJIT_REG_FN(gdjit_bm_array_has);
	GDJIT_REG_FN(gdjit_bm_array_find);
	GDJIT_REG_FN(gdjit_bm_array_clear);
	GDJIT_REG_FN(gdjit_bm_array_resize);
	GDJIT_REG_FN(gdjit_bm_dict_size);
	GDJIT_REG_FN(gdjit_bm_dict_has);
	GDJIT_REG_FN(gdjit_bm_dict_get);
	GDJIT_REG_FN(gdjit_bm_dict_erase);
	GDJIT_REG_FN(gdjit_bm_dict_clear);
	GDJIT_REG_FN(gdjit_bm_dict_keys);
	GDJIT_REG_FN(gdjit_bm_dict_values);
	GDJIT_REG_FN(gdjit_bm_packed_byte_array_size);
	GDJIT_REG_FN(gdjit_bm_packed_byte_array_resize);
	GDJIT_REG_FN(gdjit_bm_packed_byte_array_append);
	GDJIT_REG_FN(gdjit_bm_packed_byte_array_push_back);
	GDJIT_REG_FN(gdjit_bm_packed_int32_array_size);
	GDJIT_REG_FN(gdjit_bm_packed_int32_array_resize);
	GDJIT_REG_FN(gdjit_bm_packed_int32_array_append);
	GDJIT_REG_FN(gdjit_bm_packed_int32_array_push_back);
	GDJIT_REG_FN(gdjit_bm_packed_int64_array_size);
	GDJIT_REG_FN(gdjit_bm_packed_int64_array_resize);
	GDJIT_REG_FN(gdjit_bm_packed_int64_array_append);
	GDJIT_REG_FN(gdjit_bm_packed_int64_array_push_back);
	GDJIT_REG_FN(gdjit_bm_packed_float32_array_size);
	GDJIT_REG_FN(gdjit_bm_packed_float32_array_resize);
	GDJIT_REG_FN(gdjit_bm_packed_float32_array_append);
	GDJIT_REG_FN(gdjit_bm_packed_float32_array_push_back);
	GDJIT_REG_FN(gdjit_bm_packed_float64_array_size);
	GDJIT_REG_FN(gdjit_bm_packed_float64_array_resize);
	GDJIT_REG_FN(gdjit_bm_packed_float64_array_append);
	GDJIT_REG_FN(gdjit_bm_packed_float64_array_push_back);
	GDJIT_REG_FN(gdjit_bm_packed_string_array_size);
	GDJIT_REG_FN(gdjit_bm_packed_string_array_resize);
	GDJIT_REG_FN(gdjit_bm_packed_string_array_append);
	GDJIT_REG_FN(gdjit_bm_packed_string_array_push_back);
	GDJIT_REG_FN(gdjit_bm_packed_vector2_array_size);
	GDJIT_REG_FN(gdjit_bm_packed_vector2_array_resize);
	GDJIT_REG_FN(gdjit_bm_packed_vector2_array_append);
	GDJIT_REG_FN(gdjit_bm_packed_vector2_array_push_back);
	GDJIT_REG_FN(gdjit_bm_packed_vector3_array_size);
	GDJIT_REG_FN(gdjit_bm_packed_vector3_array_resize);
	GDJIT_REG_FN(gdjit_bm_packed_vector3_array_append);
	GDJIT_REG_FN(gdjit_bm_packed_vector3_array_push_back);
	GDJIT_REG_FN(gdjit_bm_packed_color_array_size);
	GDJIT_REG_FN(gdjit_bm_packed_color_array_resize);
	GDJIT_REG_FN(gdjit_bm_packed_color_array_append);
	GDJIT_REG_FN(gdjit_bm_packed_color_array_push_back);
	GDJIT_REG_FN(gdjit_bm_packed_vector4_array_size);
	GDJIT_REG_FN(gdjit_bm_packed_vector4_array_resize);
	GDJIT_REG_FN(gdjit_bm_packed_vector4_array_append);
	GDJIT_REG_FN(gdjit_bm_packed_vector4_array_push_back);
	GDJIT_REG_FN(gdjit_bm_string_length);
	GDJIT_REG_FN(gdjit_bm_string_is_empty);
	GDJIT_REG_FN(gdjit_bm_string_begins_with);
	GDJIT_REG_FN(gdjit_bm_string_ends_with);
	GDJIT_REG_FN(gdjit_bm_string_contains);
	GDJIT_REG_FN(gdjit_bm_string_find);
	GDJIT_REG_FN(gdjit_bm_string_substr);
	GDJIT_REG_FN(gdjit_bm_string_replace);
	GDJIT_REG_FN(gdjit_bm_string_to_lower);
	GDJIT_REG_FN(gdjit_bm_string_to_upper);
	GDJIT_REG_FN(gdjit_bm_string_strip_edges);
	GDJIT_REG_FN(gdjit_bm_string_format);
	GDJIT_REG_FN(gdjit_bm_string_reverse);
	GDJIT_REG_FN(gdjit_bm_string_capitalize);
	GDJIT_REG_FN(gdjit_bm_string_to_camel_case);
	GDJIT_REG_FN(gdjit_bm_string_to_pascal_case);
	GDJIT_REG_FN(gdjit_bm_string_to_snake_case);
	GDJIT_REG_FN(gdjit_bm_string_to_kebab_case);
	GDJIT_REG_FN(gdjit_bm_string_strip_escapes);
	GDJIT_REG_FN(gdjit_bm_string_dedent);
	GDJIT_REG_FN(gdjit_bm_string_simplify_path);
	GDJIT_REG_FN(gdjit_bm_string_get_base_dir);
	GDJIT_REG_FN(gdjit_bm_string_get_file);
	GDJIT_REG_FN(gdjit_bm_string_get_extension);
	GDJIT_REG_FN(gdjit_bm_string_get_basename);
	GDJIT_REG_FN(gdjit_bm_string_md5_text);
	GDJIT_REG_FN(gdjit_bm_string_sha1_text);
	GDJIT_REG_FN(gdjit_bm_string_sha256_text);
	GDJIT_REG_FN(gdjit_bm_string_uri_encode);
	GDJIT_REG_FN(gdjit_bm_string_uri_decode);
	GDJIT_REG_FN(gdjit_bm_string_uri_file_decode);
	GDJIT_REG_FN(gdjit_bm_string_c_escape);
	GDJIT_REG_FN(gdjit_bm_string_c_unescape);
	GDJIT_REG_FN(gdjit_bm_string_json_escape);
	GDJIT_REG_FN(gdjit_bm_string_xml_unescape);
	GDJIT_REG_FN(gdjit_bm_string_validate_node_name);
	GDJIT_REG_FN(gdjit_bm_string_validate_filename);
	GDJIT_REG_FN(gdjit_bm_string_is_absolute_path);
	GDJIT_REG_FN(gdjit_bm_string_is_relative_path);
	GDJIT_REG_FN(gdjit_bm_string_is_valid_int);
	GDJIT_REG_FN(gdjit_bm_string_is_valid_float);
	GDJIT_REG_FN(gdjit_bm_string_is_valid_html_color);
	GDJIT_REG_FN(gdjit_bm_string_is_valid_ip_address);
	GDJIT_REG_FN(gdjit_bm_string_is_valid_filename);
	GDJIT_REG_FN(gdjit_bm_string_is_valid_identifier);
	GDJIT_REG_FN(gdjit_bm_string_is_valid_ascii_identifier);
	GDJIT_REG_FN(gdjit_bm_string_is_valid_unicode_identifier);
	GDJIT_REG_FN(gdjit_bm_string_to_int);
	GDJIT_REG_FN(gdjit_bm_string_to_float);
	GDJIT_REG_FN(gdjit_bm_string_hex_to_int);
	GDJIT_REG_FN(gdjit_bm_string_bin_to_int);
	GDJIT_REG_FN(gdjit_bm_string_hash);
	GDJIT_REG_FN(gdjit_bm_string_is_subsequence_of);
	GDJIT_REG_FN(gdjit_bm_string_is_subsequence_ofn);
	GDJIT_REG_FN(gdjit_bm_string_similarity);
	GDJIT_REG_FN(gdjit_bm_string_casecmp_to);
	GDJIT_REG_FN(gdjit_bm_string_nocasecmp_to);
	GDJIT_REG_FN(gdjit_bm_string_naturalcasecmp_to);
	GDJIT_REG_FN(gdjit_bm_string_naturalnocasecmp_to);
	GDJIT_REG_FN(gdjit_bm_string_filecasecmp_to);
	GDJIT_REG_FN(gdjit_bm_string_filenocasecmp_to);
	GDJIT_REG_FN(gdjit_bm_string_match);
	GDJIT_REG_FN(gdjit_bm_string_matchn);
	GDJIT_REG_FN(gdjit_bm_string_containsn);
	GDJIT_REG_FN(gdjit_bm_string_lstrip);
	GDJIT_REG_FN(gdjit_bm_string_rstrip);
	GDJIT_REG_FN(gdjit_bm_string_trim_prefix);
	GDJIT_REG_FN(gdjit_bm_string_trim_suffix);
	GDJIT_REG_FN(gdjit_bm_string_path_join);
	GDJIT_REG_FN(gdjit_bm_string_indent);
	GDJIT_REG_FN(gdjit_bm_string_get_slice_count);
	GDJIT_REG_FN(gdjit_bm_string_repeat);
	GDJIT_REG_FN(gdjit_bm_string_left);
	GDJIT_REG_FN(gdjit_bm_string_right);
	GDJIT_REG_FN(gdjit_bm_string_unicode_at);
	GDJIT_REG_FN(gdjit_bm_string_pad_decimals);
	GDJIT_REG_FN(gdjit_bm_string_pad_zeros);
	GDJIT_REG_FN(gdjit_bm_string_get_slicec);
	GDJIT_REG_FN(gdjit_bm_string_get_slice);
	GDJIT_REG_FN(gdjit_bm_string_findn);
	GDJIT_REG_FN(gdjit_bm_string_rfind);
	GDJIT_REG_FN(gdjit_bm_string_rfindn);
	GDJIT_REG_FN(gdjit_bm_string_count);
	GDJIT_REG_FN(gdjit_bm_string_countn);
	GDJIT_REG_FN(gdjit_bm_string_insert);
	GDJIT_REG_FN(gdjit_bm_string_lpad);
	GDJIT_REG_FN(gdjit_bm_string_rpad);
	GDJIT_REG_FN(gdjit_bm_string_is_valid_hex_number);
	GDJIT_REG_FN(gdjit_bm_string_xml_escape);
	GDJIT_REG_FN(gdjit_bm_string_split);
	GDJIT_REG_FN(gdjit_bm_string_rsplit);
	GDJIT_REG_FN(gdjit_bm_string_erase);
	GDJIT_REG_FN(gdjit_bm_static_vec2_from_angle);
	GDJIT_REG_FN(gdjit_bm_static_color_from_hsv);
	GDJIT_REG_FN(gdjit_bm_static_string_chr);
	GDJIT_REG_FN(gdjit_bm_static_string_num_scientific);
	GDJIT_REG_FN(gdjit_bm_static_string_num);
	GDJIT_REG_FN(gdjit_bm_static_string_num_int64);
	GDJIT_REG_FN(gdjit_bm_static_string_num_uint64);
	GDJIT_REG_FN(gdjit_bm_static_string_humanize_size);
	GDJIT_REG_FN(gdjit_bm_static_vector3_octahedron_decode);
	GDJIT_REG_FN(gdjit_bm_static_quaternion_from_euler);
	GDJIT_REG_FN(gdjit_bm_static_color_hex);
	GDJIT_REG_FN(gdjit_bm_static_color_hex64);
	GDJIT_REG_FN(gdjit_bm_static_color_html);
	GDJIT_REG_FN(gdjit_bm_static_color_html_is_valid);
	GDJIT_REG_FN(gdjit_bm_static_color_from_string);
	GDJIT_REG_FN(gdjit_bm_static_color_from_ok_hsl);
	GDJIT_REG_FN(gdjit_bm_static_color_from_rgbe9995);
	GDJIT_REG_FN(gdjit_bm_static_color_from_rgba8);
#undef GDJIT_REG_FN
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

static bool jit_cache_lookup(JITCacheSlot *p_cache, int64_t p_index, int64_t p_count, void *p_key, void **r_value) {
	if (!p_cache || p_index < 0 || p_index >= p_count || !p_key) {
		return false;
	}
	const JITCacheSlot &slot = p_cache[p_index];
	// Seqlock reader: the first acquire load orders the payload reads after it
	// when the sequence is already published; the fence before the final
	// sequence load is required on weakly ordered CPUs so the payload reads
	// cannot be reordered past the validation load.
	const uint32_t s0 = slot.seq.load(std::memory_order_acquire);
	if (s0 & 1u) {
		return false;
	}
	if (slot.key.load(std::memory_order_relaxed) != p_key) {
		return false;
	}
	void *v = slot.value.load(std::memory_order_relaxed);
	std::atomic_thread_fence(std::memory_order_acquire);
	const uint32_t s1 = slot.seq.load(std::memory_order_relaxed);
	if (s0 != s1 || (s1 & 1u) || !v) {
		return false;
	}
	*r_value = v;
	return true;
}

static void jit_cache_store(JITCacheSlot *p_cache, int64_t p_index, int64_t p_count, void *p_key, void *p_value) {
	if (!p_cache || p_index < 0 || p_index >= p_count || !p_key || !p_value) {
		return;
	}
	JITCacheSlot &slot = p_cache[p_index];
	uint32_t s = slot.seq.load(std::memory_order_relaxed);
	if (s & 1u) {
		return;
	}
	if (!slot.seq.compare_exchange_strong(s, s + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
		return;
	}
	// Publish the odd sequence before the payload stores, then publish the
	// payload before the even sequence (store-store ordering on weak CPUs).
	std::atomic_thread_fence(std::memory_order_release);
	slot.key.store(p_key, std::memory_order_relaxed);
	slot.value.store(p_value, std::memory_order_relaxed);
	std::atomic_thread_fence(std::memory_order_release);
	slot.seq.store(s + 2, std::memory_order_release);
}

static const GDType::Member *jit_lookup_native_property(JITCtx *p_ctx, int64_t p_slot, Object *p_obj, const StringName &p_name, bool p_want_set) {
	if (!p_ctx || !p_obj || !p_ctx->prop_cache || p_slot < 0 || p_slot >= p_ctx->prop_cache_count) {
		return nullptr;
	}
	if (p_obj->get_script_instance() || p_obj->gdjit_get_extension_instance()) {
		return nullptr;
	}
	const GDType *type = &p_obj->get_gdtype();
	void *cached_member = nullptr;
	if (jit_cache_lookup(p_ctx->prop_cache, p_slot, p_ctx->prop_cache_count, (void *)type, &cached_member)) {
		const GDType::Member *member = reinterpret_cast<const GDType::Member *>(cached_member);
		if (member && member->type == GDType::Member::Type::PROPERTY) {
			const GDType::Member::Property &prop = member->payload.property;
			if (!p_want_set || prop.setter) {
				return member;
			}
		}
		return nullptr;
	}
	const GDType::Member *found = type->members().getptr(p_name);
	if (found && found->type == GDType::Member::Type::PROPERTY) {
		const GDType::Member::Property &prop = found->payload.property;
		if (!p_want_set || prop.setter) {
			jit_cache_store(p_ctx->prop_cache, p_slot, p_ctx->prop_cache_count, (void *)type, (void *)found);
			return found;
		}
	}
	return nullptr;
}

extern "C" int64_t gdjit_named_get(void *p_dst, const void *p_base, const void *p_name, void *p_ctx_v, int64_t p_slot) {
	if (!p_dst || !p_base || !p_name) {
		return 0;
	}
	const Variant *base = reinterpret_cast<const Variant *>(p_base);
	const StringName &name = *reinterpret_cast<const StringName *>(p_name);
	if (base->get_type() == Variant::OBJECT) {
		Object *obj = base->get_validated_object();
		if (obj) {
			const GDType::Member *member = jit_lookup_native_property(reinterpret_cast<JITCtx *>(p_ctx_v), p_slot, obj, name, false);
			if (member) {
				const GDType::Member::Property &prop = member->payload.property;
				if (!prop.getter) {
					*reinterpret_cast<Variant *>(p_dst) = Variant();
					return 1;
				}
				Callable::CallError ce;
				Variant ret;
				if (prop.index >= 0) {
					Variant index = prop.index;
					const Variant *args[1] = { &index };
					ret = prop.getter->call(obj, args, 1, ce);
				} else {
					ret = prop.getter->call(obj, nullptr, 0, ce);
				}
				if (ce.error != Callable::CallError::CALL_OK) {
					return 0;
				}
				*reinterpret_cast<Variant *>(p_dst) = ret;
				return 1;
			}
		}
	}
	bool valid = false;
	Variant ret = base->get_named(name, valid);
	if (!valid) {
		return 0;
	}
	*reinterpret_cast<Variant *>(p_dst) = ret;
	return 1;
}

extern "C" int64_t gdjit_named_set(void *p_base, const void *p_value, const void *p_name, void *p_ctx_v, int64_t p_slot) {
	if (!p_base || !p_value || !p_name) {
		return 0;
	}
	Variant *dst = reinterpret_cast<Variant *>(p_base);
	const Variant *value = reinterpret_cast<const Variant *>(p_value);
	const StringName &name = *reinterpret_cast<const StringName *>(p_name);
	JITCtx *ctx = reinterpret_cast<JITCtx *>(p_ctx_v);
	if (dst->get_type() == Variant::OBJECT) {
		Object *obj = dst->get_validated_object();
		if (obj) {
			const GDType::Member *member = jit_lookup_native_property(ctx, p_slot, obj, name, true);
			if (member) {
				const GDType::Member::Property &prop = member->payload.property;
				Callable::CallError ce;
				if (prop.index >= 0) {
					Variant index = prop.index;
					const Variant *args[2] = { &index, value };
					prop.setter->call(obj, args, 2, ce);
				} else {
					const Variant *args[1] = { value };
					prop.setter->call(obj, args, 1, ce);
				}
				if (ce.error == Callable::CallError::CALL_OK) {
					return 1;
				}
				return 0;
			}
		}
	}
	bool valid = false;
	dst->set_named(name, *value, valid);
	if (valid) {
		return 1;
	}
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
	const GDScriptMIRJIT::TierData &td = entry->tier2;
	const Vector<Variant> *prev_shadow = ctx->shadow_constants_vec;
	const Vector<Vector<int32_t>> *prev_args = ctx->call_arg_lists;
	JITCacheSlot *prev_mf_cache = ctx->call_mf_cache;
	int prev_mf_count = ctx->call_mf_count;
	JITCacheSlot *prev_native_cache = ctx->call_native_methods;
	int prev_native_count = ctx->call_native_count;
	JITCacheSlot *prev_prop_cache = ctx->prop_cache;
	int prev_prop_count = ctx->prop_cache_count;
	ctx->shadow_constants_vec = &td.shadow_constants;
	ctx->call_arg_lists = &td.call_arg_lists;
	ctx->call_mf_cache = td.call_mf_cache;
	ctx->call_mf_count = td.call_mf_count;
	ctx->call_native_methods = td.call_native_methods;
	ctx->call_native_count = td.call_native_count;
	ctx->prop_cache = td.prop_cache;
	ctx->prop_cache_count = td.prop_cache_count;
	typedef JITResult (*NativeFn)(void *);
	JITResult result = reinterpret_cast<NativeFn>(entry->tier2_code)(ctx);
	ctx->shadow_constants_vec = prev_shadow;
	ctx->call_arg_lists = prev_args;
	ctx->call_mf_cache = prev_mf_cache;
	ctx->call_mf_count = prev_mf_count;
	ctx->call_native_methods = prev_native_cache;
	ctx->call_native_count = prev_native_count;
	ctx->prop_cache = prev_prop_cache;
	ctx->prop_cache_count = prev_prop_count;
	ctx->osr_ip = 0;
	if (result == JITResult::Deopt) {
		const uint64_t deopts = entry->tier2_deopts.fetch_add(1, std::memory_order_relaxed) + 1;
		if (deopts > 10000) {
			entry->tier2_blacklisted.store(true, std::memory_order_release);
			entry->tier2_state.store(3, std::memory_order_release);
		}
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

extern "C" int64_t gdjit_validated_bind_call(const void *p_method_v, const void *p_receiver, const void *p_args, int64_t p_argc, Variant *p_dst) {
	(void)p_argc;
	const MethodBind *method = (const MethodBind *)p_method_v;
	const Variant *base = (const Variant *)p_receiver;
	if (!method || !base || base->get_type() != Variant::OBJECT) {
		return false;
	}
	bool was_freed = false;
	Object *obj = base->get_validated_object_with_check(was_freed);
	if (!obj || !obj->is_class(method->get_instance_class())) {
		return false;
	}
	method->validated_call(obj, (const Variant **)p_args, p_dst);
	return true;
}
extern "C" float gdjit_vec_sqrtf(float p_x) {
	return Math::sqrt(p_x);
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
		GDScriptMIRJIT::Entry *entry = (GDScriptMIRJIT::Entry *)ctx->entry;
		if (entry->tier2_state.load(std::memory_order_relaxed) == 0 && !entry->tier2_blacklisted.load(std::memory_order_relaxed) &&
				(entry->samples_total.load(std::memory_order_relaxed) >= 200000 || entry->exec_count.load(std::memory_order_relaxed) >= 100000 || entry->tier2_deopts.load(std::memory_order_relaxed) > 10000)) {
			GDScriptMIRJIT *jit = get_singleton();
			if (jit && jit->feedback_enabled.load(std::memory_order_relaxed)) {
				jit->maybe_build_tier2(entry, ctx->fn);
			}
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
				// Fast path: script method on a GDScript instance. Other
				// ScriptInstance implementations (C#, placeholders, etc.)
				// have a different object layout and must use dispatch.
				Object *call_obj = base->get_validated_object();
				ScriptInstance *si = call_obj ? call_obj->get_script_instance() : nullptr;
				if (si && !si->is_placeholder() && si->get_language() == GDScriptLanguage::get_singleton()) {
					GDScriptInstance *gi = static_cast<GDScriptInstance *>(si);
					GDScript *gscr = gi->script.ptr();
					GDScript *gscr0 = gscr;
					const GDScript *caller_script = fn->get_script();
					// Hot reload can replace functions in another script while
					// this caller survives. Only share pointer caches/feedback
					// within the same script ownership unit.
					const bool cacheable_script = gscr0 && caller_script == gscr0;
					GDScriptFunction *mf = nullptr;
					bool mf_cache_hit = false;
					void *cached_fn = nullptr;
					if (cacheable_script && jit_cache_lookup(ctx->call_mf_cache, p_args_id, ctx->call_mf_count, (void *)gscr0, &cached_fn)) {
						mf = (GDScriptFunction *)cached_fn;
						mf_cache_hit = true;
					}
					while (gscr && !mf) {
						HashMap<StringName, GDScriptFunction *>::ConstIterator mit = gscr->member_functions.find(fn->_global_names_ptr[name_idx]);
						if (mit) {
							mf = mit->value;
						}
						gscr = gscr->base.ptr();
					}
					if (mf && !mf_cache_hit && cacheable_script && mf->get_script() == gscr0) {
						jit_cache_store(ctx->call_mf_cache, p_args_id, ctx->call_mf_count, (void *)gscr0, (void *)mf);
					}
					if (mf) {
						if (cacheable_script) {
							record_call_target(ctx, int(p_bytecode_ip), mf);
						}
						out_ret = mf->call(gi, (const Variant **)ctx->instruction_args, (int)argc_word, err, nullptr);
						called_direct = true;
					}
				}
			}
			if (!called_direct && base->get_type() == Variant::OBJECT) {
				Object *call_obj = base->get_validated_object();
				if (call_obj && !call_obj->get_script_instance() && !call_obj->gdjit_get_extension_instance() && !Object::cast_to<GDScriptNativeClass>(call_obj) && !Object::cast_to<Script>(call_obj)) {
					const GDType *type = &call_obj->get_gdtype();
					const MethodBind *method = nullptr;
					void *cached_method = nullptr;
					if (jit_cache_lookup(ctx->call_native_methods, p_args_id, ctx->call_native_count, (void *)type, &cached_method)) {
						method = reinterpret_cast<const MethodBind *>(cached_method);
					} else {
						method = ClassDB::get_method(call_obj->get_class_name(), call_name);
						if (method) {
							jit_cache_store(ctx->call_native_methods, p_args_id, ctx->call_native_count, (void *)type, (void *)method);
						}
					}
					if (method) {
						out_ret = method->call(call_obj, (const Variant **)ctx->instruction_args, (int)argc_word, err);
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
