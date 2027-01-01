/**************************************************************************/
/*  gdscript_jit.h                                                        */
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

#pragma once

// SPDX-License-Identifier: MIT
// 2dog: this file is part of https://2dog.dev

#include "../gdscript_function.h"

#include "core/object/ref_counted.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/templates/vector.h"

#include <atomic>

// Experimental MIR-based runtime JIT for GDScript (see jit/mir/UPSTREAM.md).
// Bytecode is lifted to vendored vnmakarov/mir at script compile time
// (GDScriptByteCodeGenerator::write_end hook); native code is generated lazily
// on first call. The interpreter remains the semantics of record: unsupported
// functions and mid-execution failures deopt to GDScriptFunction::call().

class GDScript;
class GDScriptInstance;

enum class JITResult { Done = 0,
	Deopt = 1 };

// Seqlock-published key/value cache slot. Writers publish an odd sequence,
// fence, store the pair, fence, then publish the next even sequence. Readers
// acquire-load the sequence, load the pair, acquire-fence, then validate the
// sequence so the payload cannot be observed across a concurrent update.
struct JITCacheSlot {
	std::atomic<uint32_t> seq{ 0 };
	std::atomic<void *> key{ nullptr };
	std::atomic<void *> value{ nullptr };
};

struct JITCtx {
	GDScriptFunction *fn = nullptr;
	GDScriptInstance *instance = nullptr;
	Variant *stack = nullptr;
	Variant *constants = nullptr; // GDScriptFunction::_constants_ptr
	const Vector<Variant> *shadow_constants_vec = nullptr; // lifted constant-fold results (live entry vector)
	const Vector<Vector<int32_t>> *call_arg_lists = nullptr;
	GDScript *script = nullptr;
	Variant *members = nullptr;
	Variant *retvalue = nullptr;
	int *ip_ptr = nullptr;
	int *line_ptr = nullptr;
	Variant **instruction_args = nullptr;
	int deopt_ip = 0;
	int osr_ip = 0;
	int defarg = 0;
	int stack_size = 0;
	JITCacheSlot *call_mf_cache = nullptr;
	int call_mf_count = 0;
	JITCacheSlot *call_native_methods = nullptr;
	int call_native_count = 0;
	JITCacheSlot *prop_cache = nullptr;
	int prop_cache_count = 0;
	int32_t debugger_active = 0;
	void *entry = nullptr; // GDScriptMIRJIT::Entry (opaque here)
	void *owner_entry = nullptr; // Top-level Entry for inlined children (opaque here)
};

// Per-inline-site frame block allocated by generated code (MIR_ALLOCA in the
// caller entry block): JITCtx, resume ip/line, result temp, then
// Variant *instruction_args[target->_instruction_args_size], then
// Variant stack[target->_stack_size] (VM fresh-call alloca layout).
struct JITInlineBlock {
	JITCtx ctx;
	int ip = 0;
	int line = 0;
	Variant result;
};

// Packed-address type for JIT-lifted shadow constants (not a bytecode type).
static constexpr int JIT_ADDR_SHADOW = 3;

// Extra dispatch kinds without a bytecode opcode.
static constexpr int64_t JIT_KIND_INLINE_PREPARE = 1000;
static constexpr int64_t JIT_KIND_INLINE_FINISH = 1001;
static constexpr int64_t JIT_KIND_INLINE_DEOPT_RESUME = 1002;
static constexpr int64_t JIT_KIND_CALL_SELF_RESOLVE = 1003;
static constexpr int64_t JIT_KIND_INLINE_GUARD_PREPARE = 1005;
static constexpr int64_t JIT_KIND_INLINE_PREPARE_ONLY = 1006;
static constexpr int64_t JIT_KIND_OUTLINED_GUARD = 1004;
static constexpr int64_t JIT_KIND_DYNAMIC_INLINE_GUARD = 1007;

typedef void (*GDJITExternalLoader)(void *p_ctx, const char *p_name, void *p_ptr);
void gdjit_register_helper_externals(GDJITExternalLoader p_loader, void *p_ctx);

extern "C" void gdjit_self_assign(void *p_slot, void *p_instance);
extern "C" void gdjit_class_assign(void *p_slot, void *p_script);
extern "C" void gdjit_variant_assign(void *p_dst, void *p_src);
extern "C" void gdjit_variant_dtor(void *p_slot);
extern "C" void gdjit_feedback_miss(void *p_ctx, int64_t p_ip);
extern "C" int64_t gdjit_string_add(void *p_dst, void *p_a, void *p_b);
extern "C" int64_t gdjit_vec2_rotated(void *p_dst, void *p_base, double p_angle);
extern "C" int64_t gdjit_validated_bind_call(const void *p_method, const void *p_receiver, const void *p_args, int64_t p_argc, Variant *p_dst);
extern "C" uint64_t gdjit_variant_hash(const void *p_key);
extern "C" uint64_t gdjit_dict_capacity(uint64_t p_capidx);
extern "C" int64_t gdjit_string_equal(const void *p_a, const void *p_b);
extern "C" int64_t gdjit_dict_set_missing(void *p_base, void *p_key, void *p_value);
extern "C" int64_t gdjit_self_outlined_call(void *p_ctx);
extern "C" int64_t gdjit_string_length(void *p_dst, const void *p_base);
extern "C" int64_t gdjit_array_size(void *p_dst, const void *p_base);
extern "C" int64_t gdjit_dict_size(void *p_dst, const void *p_base);
extern "C" int64_t gdjit_array_or_dict_size(void *p_dst, const void *p_base);
extern "C" int64_t gdjit_array_try_set(void *p_base, void *p_index, void *p_value);
extern "C" int64_t gdjit_dict_try_set(void *p_base, void *p_key, void *p_value);
extern "C" int64_t gdjit_array_set_guard(const void *p_base);
extern "C" int64_t gdjit_dict_set_guard(const void *p_base);
extern "C" int64_t gdjit_vec2_from_angle(void *p_dst, double p_angle);
extern "C" int64_t gdjit_color_from_hsv(void *p_dst, double p_h, double p_s, double p_v, double p_a);
extern "C" int64_t gdjit_string_chr(void *p_dst, int64_t p_code);
extern "C" int64_t gdjit_indexed_get(void *p_dst, const void *p_base, const void *p_index, int64_t p_getter);
extern "C" int64_t gdjit_indexed_set(void *p_base, const void *p_index, const void *p_value, int64_t p_setter);
extern "C" int64_t gdjit_string_format(void *p_dst, const void *p_left, const void *p_right);
extern "C" int64_t gdjit_validated_op(void *p_dst, const void *p_a, const void *p_b, int64_t p_fn);
extern "C" int64_t gdjit_named_get_validated(void *p_dst, const void *p_base, int64_t p_getter);
extern "C" int64_t gdjit_named_set_validated(void *p_base, const void *p_value, int64_t p_setter);
extern "C" int64_t gdjit_named_get(void *p_dst, const void *p_base, const void *p_name, void *p_ctx, int64_t p_slot);
extern "C" int64_t gdjit_named_set(void *p_base, const void *p_value, const void *p_name, void *p_ctx, int64_t p_slot);
extern "C" int64_t gdjit_get_member(void *p_dst, void *p_ctx, const void *p_name);
extern "C" int64_t gdjit_set_member(void *p_value, void *p_ctx, const void *p_name);
extern "C" int64_t gdjit_str_value(void *p_dst, const void *p_arg);
extern "C" int64_t gdjit_variant_operator(void *p_dst, const void *p_a, const void *p_b, int64_t p_op);
extern "C" int64_t gdjit_loop_osr(void *p_ctx, int64_t p_resume_ip);

class GDScriptMIRJIT {
public:
	enum class State { Uncompiled,
		Building,
		Compiled,
		Unsupported };
	enum class TierMode { Tier1,
		Tier2 };

	struct OutlinedCall {
		GDScriptFunction *target = nullptr;
		String import_name;
	};
	// Everything emitted native code references at runtime. Tier 1 and tier 2
	// each own a complete, immutable-after-build set so compiling one tier
	// never reallocates storage another thread is reading.
	struct TierData {
		Vector<Variant> shadow_constants;
		Vector<Vector<int32_t>> call_arg_lists;
		Vector<OutlinedCall> outlined_calls;
		int inline_site_count = 0;
		JITCacheSlot *call_mf_cache = nullptr;
		int call_mf_count = 0;
		JITCacheSlot *call_native_methods = nullptr;
		int call_native_count = 0;
		JITCacheSlot *prop_cache = nullptr;
		int prop_cache_count = 0;
	};
	struct SiteFeedback {
		std::atomic<uint64_t> total{ 0 };
		std::atomic<uint64_t> mask{ 0 };
		std::atomic<uint32_t> top1_count{ 0 };
		std::atomic<uint32_t> top2_count{ 0 };
		std::atomic<void *> call_target{ nullptr };
		std::atomic<uint32_t> call_target_conflict{ 0 };
		std::atomic<int32_t> top1_type{ -1 };
		std::atomic<int32_t> top2_type{ -1 };
	};
	struct Entry {
		State state = State::Uncompiled;
		bool mir_built = false;
		String unsupported_reason;
		void *mir_ctx = nullptr; // MIR_context_t (libmir), owns generated code
		void *module = nullptr; // MIR_module_t
		void *func_item = nullptr; // MIR_item_t
		void *dispatch_proto = nullptr; // MIR_item_t
		void *code = nullptr; // generated native code (JITResult (*)(void*))
		TierData tier1;
		TierData tier2;
		SiteFeedback *feedback = nullptr;
		int feedback_size = 0;
		std::atomic<uint64_t> exec_count{ 0 };
		std::atomic<uint64_t> tier2_deopts{ 0 };
		std::atomic<bool> tier2_blacklisted{ false };
		void *tier2_mir_ctx = nullptr;
		void *tier2_module = nullptr;
		void *tier2_code = nullptr;
		void *tier2_func_item = nullptr;
		std::atomic<int> tier2_state{ 0 };
		std::atomic<uint64_t> samples_total{ 0 };
		const int *fingerprint_code = nullptr;
		TierData &tier_data(TierMode p_tier) { return p_tier == TierMode::Tier2 ? tier2 : tier1; }
		const TierData &tier_data(TierMode p_tier) const { return p_tier == TierMode::Tier2 ? tier2 : tier1; }
		int fingerprint_size = 0;
		const Variant *fingerprint_consts = nullptr;
		SafeNumeric<int32_t> active;
		std::atomic<bool> retired{ false };
	};

	GDScriptMIRJIT();
	~GDScriptMIRJIT();

	std::atomic<bool> feedback_enabled{ true };
	std::atomic<bool> tier2_enabled{ true };
	std::atomic<bool> unbox_enabled{ true };
	std::atomic<bool> struct_enabled{ true };
	static int64_t dispatch(JITCtx *p_ctx, int64_t p_kind, int64_t p_args_id, int64_t p_bytecode_ip, int64_t p_extra, int64_t p_extra2);
	static Variant *resolve_addr(JITCtx *p_ctx, int32_t p_packed);

	static GDScriptMIRJIT *get_singleton();
	static void lift_aot(GDScriptFunction *p_fn);
	static void erase_if_initialized(GDScriptFunction *p_fn);
	static void shutdown();

	bool is_disabled() const { return disabled; }
	JITResult execute(GDScriptFunction *p_fn, JITCtx &p_ctx);
	void erase(GDScriptFunction *p_fn);
	Entry *find_entry(GDScriptFunction *p_fn);
	bool ensure_built_unlocked(GDScriptFunction *p_fn);
	const Vector<Vector<int32_t>> *call_arg_lists_for(GDScriptFunction *p_fn);
	int inline_site_count_for(GDScriptFunction *p_fn);
	bool build_libmir(GDScriptFunction *p_fn, Entry &p_entry, TierMode p_tier);
	void maybe_build_tier2(Entry *p_entry, GDScriptFunction *p_fn);
	bool build_tier2_for_osr(Entry *p_entry, GDScriptFunction *p_fn);
	void *emit_native(Entry &p_entry, String &r_error, TierMode p_tier);
	void free_entry_mir(Entry &p_entry);
	static int64_t error_exit(JITCtx *p_ctx, const String &p_err_text);
	static void analyze_promoted_loops(GDScriptFunction *p_fn, const int *p_code, const void *p_pre, void *p_out, HashMap<int, int> *p_typed_out = nullptr);
	static int64_t inline_prepare(JITCtx *p_ctx, const int32_t *p_args, int p_argc_words, int64_t p_target, int64_t p_block, bool p_skip_ctx_setup = false);
	static GDScriptInstance *resolve_dynamic_inline_instance(const void *p_base_variant, int64_t p_target64, const void *p_name);
	static int64_t inline_prepare_common(JITCtx *p_ctx, int32_t p_callsite_args_id, GDScriptFunction *p_target, Entry *p_entry, JITInlineBlock *p_block, GDScriptInstance *p_instance, bool p_skip_ctx_setup);
	static int64_t inline_prepare_dynamic(JITCtx *p_ctx, int64_t p_callsite_args_id, int64_t p_target, int64_t p_block, const void *p_base_variant, const void *p_name);
	static int64_t inline_prepare_dynamic_guard(JITInlineBlock *p_block, const void *p_base_variant, int64_t p_target, const void *p_name);
	static Variant **inline_iargs(JITInlineBlock *p_block);
	static Variant *inline_stack(JITInlineBlock *p_block, GDScriptFunction *p_target);
	static void inline_frame_destruct(JITInlineBlock *p_block, GDScriptFunction *p_target);
	static int64_t inline_finish(JITCtx *p_ctx, const int32_t *p_args, int p_argc_words, int64_t p_target, int64_t p_block);
	static int64_t inline_deopt_resume(JITCtx *p_ctx, const int32_t *p_args, int p_argc_words, int64_t p_target, int64_t p_block);
	void release_entry(GDScriptFunction *p_fn);
	void maybe_build_tier2_locked(Entry *p_entry, GDScriptFunction *p_fn, bool p_force = false);

private:
	HashMap<GDScriptFunction *, Entry *> entries;
	Vector<Entry *> retired;
	Mutex mutex;
	bool disabled = false;
	int counter = 0;
	// Bumped on every entry erase/recreate; TLS fast-path cache validates it.
	SafeNumeric<uint64_t> epoch;
	// Hazard pointers protecting Entry lifetime for the lock-free fast path:
	// a thread publishes the entry it is about to increment in its claimed
	// slot; the retired sweep never frees a hazard-published entry.
	static std::atomic<Entry *> hazard_slots[64];
	bool hazard_contains(Entry *p_entry);
	void sweep_retired_locked();
	void retire_entry_locked(Entry *p_entry);
};
