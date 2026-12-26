/**************************************************************************/
/*  gdscript_jit.cpp                                                      */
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

#include "../gdscript.h"

#include "core/debugger/engine_debugger.h"
#include "core/os/os.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" void gdjit_mir_finish_ctx(void *p_ctx);

static GDScriptMIRJIT *singleton = nullptr;

GDScriptMIRJIT::GDScriptMIRJIT() {
	const bool cli_enabled = OS::get_singleton() && OS::get_singleton()->is_gdscript_jit_enabled();
	const char *env = std::getenv("GODOT_GDSCRIPT_MIR_JIT");
	disabled = !cli_enabled || (env && std::strcmp(env, "0") == 0);
	const char *fb_env = std::getenv("GODOT_GDSCRIPT_MIR_JIT_FEEDBACK");
	feedback_enabled.store(!(fb_env && std::strcmp(fb_env, "0") == 0), std::memory_order_relaxed);
	const char *t2_env = std::getenv("GODOT_GDSCRIPT_MIR_JIT_TIER2");
	tier2_enabled.store(!(t2_env && std::strcmp(t2_env, "0") == 0), std::memory_order_relaxed);
	const char *ub_env = std::getenv("GODOT_GDSCRIPT_MIR_JIT_UNBOX");
	// Function-scope unboxing is opt-in while its stack-write sync paths are
	// still incomplete; default stack-backed emission is always correct.
	unbox_enabled.store(ub_env && std::strcmp(ub_env, "1") == 0, std::memory_order_relaxed);
	const char *st_env = std::getenv("GODOT_GDSCRIPT_MIR_JIT_STRUCT");
	struct_enabled.store(!(st_env && std::strcmp(st_env, "0") == 0), std::memory_order_relaxed);
}

GDScriptMIRJIT::~GDScriptMIRJIT() {
	for (KeyValue<GDScriptFunction *, Entry *> &kv : entries) {
		free_entry_mir(*kv.value);
		memdelete(kv.value);
	}
	for (Entry *e : retired) {
		free_entry_mir(*e);
		memdelete(e);
	}
}

GDScriptMIRJIT *GDScriptMIRJIT::get_singleton() {
	if (!singleton) {
		singleton = memnew(GDScriptMIRJIT);
	}
	return singleton;
}

void GDScriptMIRJIT::erase_if_initialized(GDScriptFunction *p_fn) {
	if (singleton && p_fn) {
		singleton->erase(p_fn);
	}
}

void GDScriptMIRJIT::shutdown() {
	if (singleton) {
		memdelete(singleton);
		singleton = nullptr;
	}
}

static bool fingerprint_matches(const int *p_code, int p_size, const Variant *p_consts, GDScriptMIRJIT::Entry *p_entry) {
	return p_entry->fingerprint_code == p_code && p_entry->fingerprint_size == p_size && p_entry->fingerprint_consts == p_consts;
}

static void free_tier_data(GDScriptMIRJIT::TierData &p_data) {
	if (p_data.call_mf_cache) {
		memdelete_arr(p_data.call_mf_cache);
		p_data.call_mf_cache = nullptr;
	}
	p_data.call_mf_count = 0;
	if (p_data.call_native_methods) {
		memdelete_arr(p_data.call_native_methods);
		p_data.call_native_methods = nullptr;
	}
	p_data.call_native_count = 0;
	if (p_data.prop_cache) {
		memdelete_arr(p_data.prop_cache);
		p_data.prop_cache = nullptr;
	}
	p_data.prop_cache_count = 0;
	p_data.shadow_constants.clear();
	p_data.call_arg_lists.clear();
	p_data.outlined_calls.clear();
	p_data.inline_site_count = 0;
}

void GDScriptMIRJIT::free_entry_mir(Entry &p_entry) {
	if (p_entry.mir_ctx) {
		gdjit_mir_finish_ctx(p_entry.mir_ctx);
		p_entry.mir_ctx = nullptr;
	}
	p_entry.module = nullptr;
	p_entry.func_item = nullptr;
	p_entry.dispatch_proto = nullptr;
	p_entry.code = nullptr;
	free_tier_data(p_entry.tier1);
	free_tier_data(p_entry.tier2);
	if (p_entry.tier2_mir_ctx) {
		gdjit_mir_finish_ctx(p_entry.tier2_mir_ctx);
		p_entry.tier2_mir_ctx = nullptr;
	}
	p_entry.tier2_module = nullptr;
	p_entry.tier2_func_item = nullptr;
	p_entry.tier2_code = nullptr;
	if (p_entry.feedback) {
		memdelete_arr(p_entry.feedback);
		p_entry.feedback = nullptr;
	}
	p_entry.feedback_size = 0;
}

static void stamp_fingerprint(const int *p_code, int p_size, const Variant *p_consts, GDScriptMIRJIT::Entry *p_entry) {
	p_entry->fingerprint_code = p_code;
	p_entry->fingerprint_size = p_size;
	p_entry->fingerprint_consts = p_consts;
}
static thread_local bool tier2_building_tls = false;
static void alloc_feedback_for(GDScriptMIRJIT::Entry *p_entry, int p_code_size) {
	GDScriptMIRJIT *jit = GDScriptMIRJIT::get_singleton();
	if (!p_entry || p_entry->feedback || !p_entry->mir_built || 0 >= p_code_size || !jit || !jit->feedback_enabled.load(std::memory_order_relaxed)) {
		return;
	}
	p_entry->feedback = memnew_arr(GDScriptMIRJIT::SiteFeedback, p_code_size);
	p_entry->feedback_size = p_code_size;
	for (int i = 0; p_code_size > i; i++) {
		GDScriptMIRJIT::SiteFeedback &fb = p_entry->feedback[i];
		fb.total.store(0, std::memory_order_relaxed);
		fb.mask.store(0, std::memory_order_relaxed);
		fb.top1_count.store(0, std::memory_order_relaxed);
		fb.top2_count.store(0, std::memory_order_relaxed);
		fb.call_target.store(nullptr, std::memory_order_relaxed);
		fb.call_target_conflict.store(0, std::memory_order_relaxed);
		fb.top1_type.store(-1, std::memory_order_relaxed);
		fb.top2_type.store(-1, std::memory_order_relaxed);
	}
}
void GDScriptMIRJIT::maybe_build_tier2_locked(Entry *p_entry, GDScriptFunction *p_fn, bool p_force) {
	if (!p_entry || tier2_building_tls || !p_fn) {
		return;
	}
	if (!tier2_enabled.load(std::memory_order_relaxed) || !feedback_enabled.load(std::memory_order_relaxed) || p_entry->tier2_blacklisted.load(std::memory_order_relaxed)) {
		return;
	}
	const int st = p_entry->tier2_state.load(std::memory_order_relaxed);
	if (st == 1 || st == 2 || st == 3) {
		return;
	}
	if (p_entry->tier2_deopts.load(std::memory_order_relaxed) > 10000) {
		p_entry->tier2_blacklisted.store(true, std::memory_order_release);
		p_entry->tier2_state.store(3, std::memory_order_release);
		return;
	}
	if (!p_entry->mir_built) {
		return;
	}
	if (!p_force && 200000 > p_entry->samples_total.load(std::memory_order_relaxed) && 100000 > p_entry->exec_count.load(std::memory_order_relaxed)) {
		return;
	}
	p_entry->tier2_state.store(1, std::memory_order_relaxed);
	tier2_building_tls = true;
	const bool built_ok = build_libmir(p_fn, *p_entry, TierMode::Tier2);
	bool ready = false;
	if (built_ok) {
		String err;
		void *code = emit_native(*p_entry, err, TierMode::Tier2);
		if (code) {
			p_entry->tier2_code = code;
			p_entry->tier2_state.store(2, std::memory_order_release);
			ready = true;
		}
	}
	if (!ready && p_entry->tier2_state.load(std::memory_order_relaxed) != 3) {
		p_entry->tier2_blacklisted.store(true, std::memory_order_release);
		p_entry->tier2_state.store(3, std::memory_order_release);
	}
	tier2_building_tls = false;
}

bool GDScriptMIRJIT::build_tier2_for_osr(Entry *p_entry, GDScriptFunction *p_fn) {
	if (!p_entry || !p_fn || disabled) {
		return false;
	}
	if (!tier2_enabled.load(std::memory_order_relaxed) || !feedback_enabled.load(std::memory_order_relaxed)) {
		return false;
	}
	if (!p_entry->mir_built) {
		return false;
	}
	const int st = p_entry->tier2_state.load(std::memory_order_acquire);
	if (st == 2 && p_entry->tier2_code) {
		return true;
	}
	if (st == 1 || st == 3 || p_entry->tier2_blacklisted.load(std::memory_order_relaxed)) {
		return false;
	}
	MutexLock lock(mutex);
	if (p_entry->tier2_state.load(std::memory_order_relaxed) == 2 && p_entry->tier2_code) {
		return true;
	}
	if (p_entry->tier2_state.load(std::memory_order_relaxed) == 1 || p_entry->tier2_state.load(std::memory_order_relaxed) == 3 || p_entry->tier2_blacklisted.load(std::memory_order_relaxed)) {
		return false;
	}
	maybe_build_tier2_locked(p_entry, p_fn, true);
	return p_entry->tier2_state.load(std::memory_order_acquire) == 2 && p_entry->tier2_code;
}

void GDScriptMIRJIT::maybe_build_tier2(Entry *p_entry, GDScriptFunction *p_fn) {
	if (!p_entry || tier2_building_tls || !p_fn) {
		return;
	}
	if (!tier2_enabled.load(std::memory_order_relaxed) || !feedback_enabled.load(std::memory_order_relaxed)) {
		return;
	}
	const int st = p_entry->tier2_state.load(std::memory_order_relaxed);
	if (st == 1 || st == 2 || st == 3 || p_entry->tier2_blacklisted.load(std::memory_order_relaxed)) {
		return;
	}
	if (200000 > p_entry->samples_total.load(std::memory_order_relaxed) && 100000 > p_entry->exec_count.load(std::memory_order_relaxed) && !(p_entry->tier2_deopts.load(std::memory_order_relaxed) > 10000)) {
		return;
	}
	MutexLock lock(mutex);
	maybe_build_tier2_locked(p_entry, p_fn);
}

void GDScriptMIRJIT::lift_aot(GDScriptFunction *p_fn) {
	if (!p_fn || !OS::get_singleton() || !OS::get_singleton()->is_gdscript_jit_enabled()) {
		return;
	}
	GDScriptMIRJIT *jit = get_singleton();
	if (jit->disabled) {
		return;
	}
	MutexLock lock(jit->mutex);
	if (jit->entries.has(p_fn)) {
		return;
	}
	Entry *e = memnew(Entry);
	jit->entries[p_fn] = e;
	stamp_fingerprint(p_fn->_code_ptr, p_fn->_code_size, p_fn->_constants_ptr, e);
	jit->build_libmir(p_fn, *e, TierMode::Tier1);
	alloc_feedback_for(e, p_fn->_code_size);
}

bool GDScriptMIRJIT::ensure_built_unlocked(GDScriptFunction *p_fn) {
	// Caller must hold mutex (lifter collect runs under lift_aot /
	// execute locks). Builds nested targets on demand so forward
	// defined functions become eligible; Building entries (including
	// the in-progress caller) return false without recursing.
	if (!p_fn) {
		return false;
	}
	Entry *e = find_entry(p_fn);
	if (!e) {
		e = memnew(Entry);
		entries[p_fn] = e;
		stamp_fingerprint(p_fn->_code_ptr, p_fn->_code_size, p_fn->_constants_ptr, e);
	}
	if (e->state == State::Building) {
		return false;
	}
	if (e->mir_built) {
		alloc_feedback_for(e, p_fn->_code_size);
		return true;
	}
	if (e->state == State::Unsupported) {
		return false;
	}
	const bool built_ok = build_libmir(p_fn, *e, TierMode::Tier1) && e->mir_built;
	alloc_feedback_for(e, p_fn->_code_size);
	return built_ok;
}
GDScriptMIRJIT::Entry *GDScriptMIRJIT::find_entry(GDScriptFunction *p_fn) {
	HashMap<GDScriptFunction *, Entry *>::Iterator it = entries.find(p_fn);
	return it ? it->value : nullptr;
}

const Vector<Vector<int32_t>> *GDScriptMIRJIT::call_arg_lists_for(GDScriptFunction *p_fn) {
	MutexLock lock(mutex);
	Entry *e = find_entry(p_fn);
	return e ? &e->tier1.call_arg_lists : nullptr;
}

int GDScriptMIRJIT::inline_site_count_for(GDScriptFunction *p_fn) {
	MutexLock lock(mutex);
	Entry *e = find_entry(p_fn);
	return e ? e->tier1.inline_site_count : 0;
}

std::atomic<GDScriptMIRJIT::Entry *> GDScriptMIRJIT::hazard_slots[64];

bool GDScriptMIRJIT::hazard_contains(Entry *p_entry) {
	for (int i = 0; 64 > i; i++) {
		if (hazard_slots[i].load(std::memory_order_acquire) == p_entry) {
			return true;
		}
	}
	return false;
}

void GDScriptMIRJIT::sweep_retired_locked() {
	for (int i = retired.size() - 1; i >= 0; i--) {
		if (!retired[i]->active.get() && !hazard_contains(retired[i])) {
			free_entry_mir(*retired[i]);
			memdelete(retired[i]);
			retired.remove_at(i);
		}
	}
}

void GDScriptMIRJIT::retire_entry_locked(Entry *p_entry) {
	p_entry->retired.store(true, std::memory_order_release);
	retired.push_back(p_entry);
	sweep_retired_locked();
}

static void setup_tier_ctx(JITCtx &p_ctx, GDScriptMIRJIT::Entry *p_entry, bool p_tier2) {
	GDScriptMIRJIT::TierData &td = p_entry->tier_data(p_tier2 ? GDScriptMIRJIT::TierMode::Tier2 : GDScriptMIRJIT::TierMode::Tier1);
	p_ctx.shadow_constants_vec = &td.shadow_constants;
	p_ctx.call_arg_lists = &td.call_arg_lists;
	p_ctx.call_mf_cache = td.call_mf_cache;
	p_ctx.call_mf_count = td.call_mf_count;
	p_ctx.call_native_methods = td.call_native_methods;
	p_ctx.call_native_count = td.call_native_count;
	p_ctx.prop_cache = td.prop_cache;
	p_ctx.prop_cache_count = td.prop_cache_count;
}

JITResult GDScriptMIRJIT::execute(GDScriptFunction *p_fn, JITCtx &p_ctx) {
	p_ctx.osr_ip = 0;
	Entry *entry = nullptr;
	void *code = nullptr;
	bool tier2_used = false;
	// Lock-free fast path via the per-function cache slot. Protocol:
	// read epoch, read cache ptr, publish hazard, re-read epoch --
	// unchanged epoch proves no erase/free raced us (erase bumps epoch
	// before clearing the cache and freeing); the hazard is then HELD
	// across the native call (depth-indexed slots for nesting), so the
	// sweep cannot free the entry mid-call. No active inc/dec needed.
	static thread_local int hazard_base = -2;
	static thread_local int hazard_depth = 0;
	static std::atomic<int> next_hazard_base = 0;
	if (hazard_base == -2) {
		const int claimed = next_hazard_base.fetch_add(8, std::memory_order_relaxed);
		hazard_base = claimed + 8 <= 64 ? claimed : -1;
	}
	int my_slot = -1;
	if (!disabled && hazard_base >= 0 && hazard_depth < 8) {
		const uint64_t ep0 = epoch.get();
		Entry *cand = (Entry *)p_fn->mir_cache_entry.load(std::memory_order_acquire);
		if (cand) {
			my_slot = hazard_base + hazard_depth;
			hazard_slots[my_slot].store(cand, std::memory_order_release);
			const uint64_t ep1 = epoch.get();
			if (ep1 == ep0 && cand->code && cand->fingerprint_code == p_fn->_code_ptr && cand->fingerprint_size == p_fn->_code_size && cand->fingerprint_consts == p_fn->_constants_ptr) {
				entry = cand;
				code = cand->code;
				if (cand->tier2_state.load(std::memory_order_acquire) == 2 && cand->tier2_code) {
					code = cand->tier2_code;
					tier2_used = true;
				}
				p_ctx.entry = entry;
				p_ctx.owner_entry = entry;
				bool tier2_try = false;
				if (feedback_enabled.load(std::memory_order_relaxed) && entry->tier2_state.load(std::memory_order_relaxed) == 0) {
					const uint64_t execs = entry->exec_count.fetch_add(1, std::memory_order_relaxed) + 1;
					if (execs == 100000 && tier2_enabled.load(std::memory_order_relaxed) && entry->tier2_state.load(std::memory_order_relaxed) == 0) {
						tier2_try = true;
					}
				}
				if (tier2_try) {
					MutexLock lock(mutex);
					maybe_build_tier2_locked(entry, p_fn);
					if (entry->tier2_state.load(std::memory_order_acquire) == 2 && entry->tier2_code) {
						code = entry->tier2_code;
						tier2_used = true;
					}
				}
				setup_tier_ctx(p_ctx, entry, tier2_used);
				hazard_depth++;
			} else {
				hazard_slots[my_slot].store(nullptr, std::memory_order_release);
				my_slot = -1;
			}
		}
	}
	if (!code) {
		MutexLock lock(mutex);
		if (disabled) {
			p_ctx.deopt_ip = 0;
			return JITResult::Deopt;
		}
		Entry *e = find_entry(p_fn);
		if (e && !fingerprint_matches(p_fn->_code_ptr, p_fn->_code_size, p_fn->_constants_ptr, e)) {
			epoch.increment();
			p_fn->mir_cache_entry.store(nullptr, std::memory_order_release);
			entries.erase(p_fn);
			retire_entry_locked(e);
			e = nullptr;
		}
		if (!e) {
			e = memnew(Entry);
			entries[p_fn] = e;
			stamp_fingerprint(p_fn->_code_ptr, p_fn->_code_size, p_fn->_constants_ptr, e);
			build_libmir(p_fn, *e, TierMode::Tier1);
		}
		alloc_feedback_for(e, p_fn->_code_size);
		maybe_build_tier2_locked(e, p_fn);
		if (e->state == State::Unsupported || !e->mir_built) {
			p_ctx.deopt_ip = 0;
			return JITResult::Deopt;
		}
		if (e->tier2_state.load(std::memory_order_acquire) == 2 && e->tier2_code) {
			code = e->tier2_code;
			tier2_used = true;
		} else if (!e->code) {
			String err;
			void *c = emit_native(*e, err, TierMode::Tier1);
			if (!c) {
				e->state = State::Unsupported;
				e->unsupported_reason = err;
				if (std::getenv("GODOT_GDSCRIPT_MIR_JIT_TRACE")) {
					fprintf(stderr, "[emit-fail] %s: %s\n", String(p_fn->get_name()).utf8().get_data(), err.utf8().get_data());
					fflush(stderr);
				}
				p_ctx.deopt_ip = 0;
				return JITResult::Deopt;
			}
			e->code = c;
			e->state = State::Compiled;
		}
		if (!tier2_used) {
			code = e->code;
		}
		entry = e;
		entry->active.increment();
		p_ctx.entry = entry;
		p_ctx.owner_entry = entry;
		setup_tier_ctx(p_ctx, entry, tier2_used);
		p_fn->mir_cache_entry.store(entry, std::memory_order_release);
	}
	p_ctx.debugger_active = EngineDebugger::is_active() ? 1 : 0;
	typedef JITResult (*NativeFn)(void *);
	JITResult result = reinterpret_cast<NativeFn>(code)(&p_ctx);
	if (tier2_used && result == JITResult::Deopt && entry) {
		const uint64_t deopts = entry->tier2_deopts.fetch_add(1, std::memory_order_relaxed) + 1;
		if (deopts > 10000) {
			entry->tier2_blacklisted.store(true, std::memory_order_release);
			entry->tier2_state.store(3, std::memory_order_release);
		}
	}
	// Read retirement state while entry is still protected; never touch the
	// entry after releasing the hazard or decrementing active below.
	const bool was_retired = entry && entry->retired.load(std::memory_order_acquire);
	if (my_slot >= 0) {
		hazard_depth--;
		hazard_slots[my_slot].store(nullptr, std::memory_order_release);
	} else {
		entry->active.decrement();
	}
	if (was_retired) {
		MutexLock lock(mutex);
		sweep_retired_locked();
	}
	return result;
}

void GDScriptMIRJIT::release_entry(GDScriptFunction *p_fn) {
	MutexLock lock(mutex);
	Entry *e = find_entry(p_fn);
	if (e) {
		e->active.decrement();
	}
	sweep_retired_locked();
}

void GDScriptMIRJIT::erase(GDScriptFunction *p_fn) {
	MutexLock lock(mutex);
	Entry *e = find_entry(p_fn);
	if (!e) {
		return;
	}
	epoch.increment();
	p_fn->mir_cache_entry.store(nullptr, std::memory_order_release);
	entries.erase(p_fn);
	retire_entry_locked(e);
}
