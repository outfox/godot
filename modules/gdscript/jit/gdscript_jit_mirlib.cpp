/**************************************************************************/
/*  gdscript_jit_mirlib.cpp                                               */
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
#include "gdscript_jit.h"
#include "mir/mir-gen.h"
#include "mir/mir.h"

#include <csetjmp>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

static thread_local jmp_buf mir_jmp;
static thread_local char mir_error_buf[512];
static thread_local bool mir_trap_active = false;

// 2dog: libmir callbacks must never return and clang enforces it, so crash when no trap can unwind.
static void MIR_NO_RETURN mir_error_throw(MIR_error_type_t p_type, const char *p_fmt, ...) {
	// See mir_lift_error_throw: never format nested errors.
	static thread_local int mir_error_depth = 0;
	if (mir_error_depth > 0) {
		if (mir_trap_active) {
			longjmp(mir_jmp, 1);
		}
		CRASH_NOW_MSG("Nested libmir error outside a trap.");
	}
	mir_error_depth++;
	va_list ap;
	va_start(ap, p_fmt);
	vsnprintf(mir_error_buf, sizeof(mir_error_buf), p_fmt, ap);
	va_end(ap);
	mir_error_depth--;
	if (std::getenv("GODOT_GDSCRIPT_MIR_JIT_TRACE")) {
		fprintf(stderr, "GDScript MIR JIT: libmir error %d: %s\n", (int)p_type, mir_error_buf);
	}
	if (mir_trap_active) {
		longjmp(mir_jmp, 1);
	}
	CRASH_NOW_MSG(vformat("libmir error outside a trap: %s", mir_error_buf));
}

extern "C" void gdjit_mir_finish_ctx(void *p_ctx) {
	if (p_ctx) {
		MIR_finish(reinterpret_cast<MIR_context_t>(p_ctx));
	}
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static void *gdjit_mir_code_map(size_t p_len, void *) {
	return VirtualAlloc(nullptr, p_len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}
static int gdjit_mir_code_unmap(void *p_addr, size_t, void *) {
	// MEM_RELEASE requires a zero size; passing the mapped length fails.
	return VirtualFree(p_addr, 0, MEM_RELEASE) ? 0 : -1;
}
static int gdjit_mir_code_protect(void *p_addr, size_t p_len, MIR_mem_protect_t p_prot, void *) {
	const DWORD prot = p_prot == PROT_WRITE_EXEC ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
	DWORD old_prot = 0;
	return VirtualProtect(p_addr, p_len, prot, &old_prot) ? 0 : -1;
}
static struct MIR_code_alloc gdjit_mir_code_alloc = {
	gdjit_mir_code_map,
	gdjit_mir_code_unmap,
	gdjit_mir_code_protect,
	nullptr
};
#endif

extern "C" void *gdjit_mir_init_ctx() {
#ifdef _WIN32
	return reinterpret_cast<void *>(MIR_init2(nullptr, &gdjit_mir_code_alloc));
#else
	return reinterpret_cast<void *>(MIR_init2(nullptr, nullptr));
#endif
}

void *GDScriptMIRJIT::emit_native(Entry &p_entry, String &r_error, TierMode p_tier) {
	MIR_context_t ctx = reinterpret_cast<MIR_context_t>(p_tier == TierMode::Tier2 ? p_entry.tier2_mir_ctx : p_entry.mir_ctx);
	MIR_module_t module = reinterpret_cast<MIR_module_t>(p_tier == TierMode::Tier2 ? p_entry.tier2_module : p_entry.module);
	MIR_item_t func_item = reinterpret_cast<MIR_item_t>(p_tier == TierMode::Tier2 ? p_entry.tier2_func_item : p_entry.func_item);
	if (!ctx || !module || !func_item) {
		r_error = "missing libmir state";
		return nullptr;
	}
	const TierData &td = p_entry.tier_data(p_tier);
	for (int oi = 0; td.outlined_calls.size() > oi; oi++) {
		const OutlinedCall &oc = td.outlined_calls[oi];
		Entry *te = find_entry(oc.target);
		if (!te || !te->mir_built) {
			r_error = "outlined call target missing";
			return nullptr;
		}
		if (te == &p_entry) {
			CharString iname = oc.import_name.utf8();
			MIR_load_external(ctx, iname.get_data(), (void *)&gdjit_self_outlined_call);
			continue;
		}
		if (!te->code) {
			String terr;
			te->code = emit_native(*te, terr, TierMode::Tier1);
			if (!te->code) {
				r_error = terr;
				return nullptr;
			}
			te->state = State::Compiled;
		}
		CharString iname = oc.import_name.utf8();
		MIR_load_external(ctx, iname.get_data(), te->code);
	}
	MIR_load_external(ctx, "gdjit_self_assign", (void *)&gdjit_self_assign);
	MIR_load_external(ctx, "gdjit_class_assign", (void *)&gdjit_class_assign);
	MIR_load_external(ctx, "gdjit_variant_assign", (void *)&gdjit_variant_assign);
	MIR_load_external(ctx, "gdjit_variant_dtor", (void *)&gdjit_variant_dtor);
	MIR_set_error_func(ctx, &mir_error_throw);
	if (setjmp(mir_jmp) != 0) {
		mir_trap_active = false;
		r_error = String(mir_error_buf);
		// Leak the half-linked ctx (see lift trap path): MIR_finish on
		// it dereferences freed state. Detach so free_entry_mir no-ops.
		if (p_tier == TierMode::Tier2) {
			p_entry.tier2_mir_ctx = nullptr;
			p_entry.tier2_module = nullptr;
			p_entry.tier2_func_item = nullptr;
			p_entry.tier2_code = nullptr;
		} else {
			p_entry.mir_ctx = nullptr;
			p_entry.module = nullptr;
			p_entry.func_item = nullptr;
			p_entry.dispatch_proto = nullptr;
			p_entry.code = nullptr;
		}
		return nullptr;
	}
	mir_trap_active = true;
	MIR_load_module(ctx, module);
	MIR_load_external(ctx, "gdjit_dispatch", (void *)&GDScriptMIRJIT::dispatch);
	MIR_load_external(ctx, "gdjit_feedback_miss", (void *)&gdjit_feedback_miss);
	MIR_load_external(ctx, "gdjit_string_add", (void *)&gdjit_string_add);
	MIR_load_external(ctx, "gdjit_vec2_rotated", (void *)&gdjit_vec2_rotated);
	MIR_load_external(ctx, "gdjit_validated_bind_call", (void *)&gdjit_validated_bind_call);
	MIR_load_external(ctx, "gdjit_variant_hash", (void *)&gdjit_variant_hash);
	MIR_load_external(ctx, "gdjit_dict_capacity", (void *)&gdjit_dict_capacity);
	MIR_load_external(ctx, "gdjit_string_equal", (void *)&gdjit_string_equal);
	MIR_load_external(ctx, "gdjit_dict_set_missing", (void *)&gdjit_dict_set_missing);
	MIR_load_external(ctx, "gdjit_string_length", (void *)&gdjit_string_length);
	MIR_load_external(ctx, "gdjit_array_size", (void *)&gdjit_array_size);
	MIR_load_external(ctx, "gdjit_dict_size", (void *)&gdjit_dict_size);
	MIR_load_external(ctx, "gdjit_array_or_dict_size", (void *)&gdjit_array_or_dict_size);
	MIR_load_external(ctx, "gdjit_array_try_set", (void *)&gdjit_array_try_set);
	MIR_load_external(ctx, "gdjit_dict_try_set", (void *)&gdjit_dict_try_set);
	MIR_load_external(ctx, "gdjit_array_set_guard", (void *)&gdjit_array_set_guard);
	MIR_load_external(ctx, "gdjit_dict_set_guard", (void *)&gdjit_dict_set_guard);
	MIR_load_external(ctx, "gdjit_vec2_from_angle", (void *)&gdjit_vec2_from_angle);
	MIR_load_external(ctx, "gdjit_color_from_hsv", (void *)&gdjit_color_from_hsv);
	MIR_load_external(ctx, "gdjit_string_chr", (void *)&gdjit_string_chr);
	MIR_load_external(ctx, "gdjit_indexed_get", (void *)&gdjit_indexed_get);
	MIR_load_external(ctx, "gdjit_indexed_set", (void *)&gdjit_indexed_set);
	MIR_load_external(ctx, "gdjit_string_format", (void *)&gdjit_string_format);
	MIR_load_external(ctx, "gdjit_validated_op", (void *)&gdjit_validated_op);
	MIR_load_external(ctx, "gdjit_named_get_validated", (void *)&gdjit_named_get_validated);
	MIR_load_external(ctx, "gdjit_named_set_validated", (void *)&gdjit_named_set_validated);
	MIR_load_external(ctx, "gdjit_named_get", (void *)&gdjit_named_get);
	MIR_load_external(ctx, "gdjit_named_set", (void *)&gdjit_named_set);
	MIR_load_external(ctx, "gdjit_get_member", (void *)&gdjit_get_member);
	MIR_load_external(ctx, "gdjit_set_member", (void *)&gdjit_set_member);
	MIR_load_external(ctx, "gdjit_str_value", (void *)&gdjit_str_value);
	MIR_load_external(ctx, "gdjit_variant_operator", (void *)&gdjit_variant_operator);
	MIR_load_external(ctx, "gdjit_loop_osr", (void *)&gdjit_loop_osr);
	gdjit_register_helper_externals([](void *p_ctx, const char *p_name, void *p_ptr) {
		MIR_load_external(reinterpret_cast<MIR_context_t>(p_ctx), p_name, p_ptr);
	},
			ctx);
	MIR_gen_init(ctx);
	int opt_level = 2;
	if (const char *env_level = std::getenv("GODOT_GDSCRIPT_MIR_OPT_LEVEL")) {
		opt_level = std::atoi(env_level);
	}
	MIR_gen_set_optimize_level(ctx, (unsigned)opt_level);
	MIR_link(ctx, MIR_set_gen_interface, nullptr);
	if (std::getenv("GODOT_GDSCRIPT_MIR_JIT_DUMP")) {
		MIR_output(ctx, stderr);
	}
	void *code = MIR_gen(ctx, func_item);
	MIR_gen_finish(ctx);
	mir_trap_active = false;
	if (!code) {
		r_error = "MIR_gen returned null";
		return nullptr;
	}
	return code;
}
