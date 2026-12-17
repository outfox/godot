#pragma once

#include "../gdscript_function.h"

#include "core/object/ref_counted.h"
#include "core/templates/hash_map.h"
#include "core/templates/vector.h"
#include "core/os/mutex.h"

#include <atomic>

// Experimental MIR-based runtime JIT for GDScript (see jit/mir/UPSTREAM.md).
// Bytecode is lifted to vendored vnmakarov/mir at script compile time
// (GDScriptByteCodeGenerator::write_end hook); native code is generated lazily
// on first call. The interpreter remains the semantics of record: unsupported
// functions and mid-execution failures deopt to GDScriptFunction::call().

class GDScript;
class GDScriptInstance;

enum class JITResult { Done = 0, Deopt = 1 };

struct JITCtx;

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
	std::atomic<GDScriptFunction *> *call_mf_cache = nullptr;
	GDScript **call_mf_scripts = nullptr;
	int call_mf_count = 0;
	void *entry = nullptr; // GDScriptMIRJIT::Entry (opaque here)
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

// Shared scalar utility fastpath kinds (see gdscript_jit_helpers.cpp).
static constexpr int64_t JIT_UTIL_SIN = 26;
static constexpr int64_t JIT_UTIL_COS = 27;
static constexpr int64_t JIT_UTIL_TAN = 28;
static constexpr int64_t JIT_UTIL_ASIN = 29;
static constexpr int64_t JIT_UTIL_ACOS = 30;
static constexpr int64_t JIT_UTIL_ATAN = 31;
static constexpr int64_t JIT_UTIL_SINH = 32;
static constexpr int64_t JIT_UTIL_COSH = 33;
static constexpr int64_t JIT_UTIL_TANH = 34;
static constexpr int64_t JIT_UTIL_ASINH = 35;
static constexpr int64_t JIT_UTIL_ACOSH = 36;
static constexpr int64_t JIT_UTIL_ATANH = 37;
static constexpr int64_t JIT_UTIL_DEG_TO_RAD = 38;
static constexpr int64_t JIT_UTIL_RAD_TO_DEG = 39;
static constexpr int64_t JIT_UTIL_LINEAR_TO_DB = 40;
static constexpr int64_t JIT_UTIL_DB_TO_LINEAR = 41;
static constexpr int64_t JIT_UTIL_IS_NAN = 42;
static constexpr int64_t JIT_UTIL_IS_INF = 43;
static constexpr int64_t JIT_UTIL_IS_FINITE = 44;
static constexpr int64_t JIT_UTIL_IS_ZERO_APPROX = 45;
static constexpr int64_t JIT_UTIL_FMOD = 46;
static constexpr int64_t JIT_UTIL_FPOSMOD = 47;
static constexpr int64_t JIT_UTIL_ATAN2 = 48;
static constexpr int64_t JIT_UTIL_SNAPPEDF = 49;
static constexpr int64_t JIT_UTIL_PINGPONG = 50;
static constexpr int64_t JIT_UTIL_ANGLE_DIFFERENCE = 51;
static constexpr int64_t JIT_UTIL_RANDF = 52;
static constexpr int64_t JIT_UTIL_RANDI = 53;
static constexpr int64_t JIT_UTIL_RANDF_RANGE = 54;
static constexpr int64_t JIT_UTIL_RANDI_RANGE = 55;
static constexpr int64_t JIT_UTIL_RANDN = 56;
static constexpr int64_t JIT_UTIL_IS_EQUAL_APPROX = 57;
static constexpr int64_t JIT_UTIL_POSMOD = 58;
static constexpr int64_t JIT_UTIL_SNAPPEDI = 59;
static constexpr int64_t JIT_UTIL_WRAPI = 60;
static constexpr int64_t JIT_UTIL_NEAREST_PO2 = 61;
static constexpr int64_t JIT_UTIL_LERPF = 62;
static constexpr int64_t JIT_UTIL_INVERSE_LERP = 63;
static constexpr int64_t JIT_UTIL_SMOOTHSTEP = 64;
static constexpr int64_t JIT_UTIL_MOVE_TOWARD = 65;
static constexpr int64_t JIT_UTIL_LERP_ANGLE = 66;
static constexpr int64_t JIT_UTIL_ROTATE_TOWARD = 67;
static constexpr int64_t JIT_UTIL_WRAPF = 68;
static constexpr int64_t JIT_UTIL_REMAP = 69;

// Shared builtin-method fastpath kinds (see gdscript_jit_helpers.cpp).
static constexpr int64_t JIT_BM_VEC2_LENGTH = 100;
static constexpr int64_t JIT_BM_VEC2_LENGTH_SQUARED = 101;
static constexpr int64_t JIT_BM_VEC2_NORMALIZED = 102;
static constexpr int64_t JIT_BM_VEC2_DOT = 103;
static constexpr int64_t JIT_BM_VEC2_DISTANCE_TO = 104;
static constexpr int64_t JIT_BM_VEC2_DISTANCE_SQUARED_TO = 105;
static constexpr int64_t JIT_BM_VEC2_ANGLE = 106;
static constexpr int64_t JIT_BM_VEC2_ANGLE_TO = 107;
static constexpr int64_t JIT_BM_VEC2_ANGLE_TO_POINT = 108;
static constexpr int64_t JIT_BM_VEC2_MOVE_TOWARD = 109;
static constexpr int64_t JIT_BM_VEC2_LERP = 110;
static constexpr int64_t JIT_BM_VEC3_LENGTH = 120;
static constexpr int64_t JIT_BM_VEC3_LENGTH_SQUARED = 121;
static constexpr int64_t JIT_BM_VEC3_NORMALIZED = 122;
static constexpr int64_t JIT_BM_VEC3_DOT = 123;
static constexpr int64_t JIT_BM_VEC3_CROSS = 124;
static constexpr int64_t JIT_BM_VEC3_DISTANCE_TO = 125;
static constexpr int64_t JIT_BM_VEC3_DISTANCE_SQUARED_TO = 126;
static constexpr int64_t JIT_BM_VEC3_ANGLE_TO = 127;
static constexpr int64_t JIT_BM_VEC3_MOVE_TOWARD = 128;
static constexpr int64_t JIT_BM_VEC3_LERP = 129;
static constexpr int64_t JIT_BM_ARRAY_SIZE = 140;
static constexpr int64_t JIT_BM_ARRAY_APPEND = 141;
static constexpr int64_t JIT_BM_ARRAY_POP_BACK = 142;
static constexpr int64_t JIT_BM_ARRAY_HAS = 143;
static constexpr int64_t JIT_BM_ARRAY_FIND = 144;
static constexpr int64_t JIT_BM_ARRAY_CLEAR = 145;
static constexpr int64_t JIT_BM_ARRAY_RESIZE = 146;
static constexpr int64_t JIT_BM_ARRAY_PUSH_FRONT = 147;
static constexpr int64_t JIT_BM_ARRAY_POP_FRONT = 148;
static constexpr int64_t JIT_BM_DICT_SIZE = 160;
static constexpr int64_t JIT_BM_DICT_HAS = 161;
static constexpr int64_t JIT_BM_DICT_GET = 162;
static constexpr int64_t JIT_BM_DICT_ERASE = 163;
static constexpr int64_t JIT_BM_DICT_CLEAR = 164;
static constexpr int64_t JIT_BM_DICT_KEYS = 165;
static constexpr int64_t JIT_BM_DICT_VALUES = 166;
static constexpr int64_t JIT_BM_PACKED_SIZE = 180;
static constexpr int64_t JIT_BM_PACKED_APPEND = 181;
static constexpr int64_t JIT_BM_PACKED_RESIZE = 182;
static constexpr int64_t JIT_BM_STRING_LENGTH = 200;
static constexpr int64_t JIT_BM_STRING_IS_EMPTY = 201;
static constexpr int64_t JIT_BM_STRING_BEGINS_WITH = 202;
static constexpr int64_t JIT_BM_STRING_ENDS_WITH = 203;
static constexpr int64_t JIT_BM_STRING_CONTAINS = 204;
static constexpr int64_t JIT_BM_STRING_FIND = 205;
static constexpr int64_t JIT_BM_STRING_SUBSTR = 206;
static constexpr int64_t JIT_BM_STRING_REPLACE = 207;
static constexpr int64_t JIT_BM_STRING_TO_LOWER = 208;
static constexpr int64_t JIT_BM_STRING_TO_UPPER = 209;
static constexpr int64_t JIT_BM_STRING_STRIP_EDGES = 210;
static constexpr int64_t JIT_BM_STRING_FORMAT = 211;
static constexpr int64_t JIT_BM_STATIC_VEC2_FROM_ANGLE = 240;
static constexpr int64_t JIT_BM_STATIC_COLOR_FROM_HSV = 241;
static constexpr int64_t JIT_BM_STATIC_STRING_CHR = 242;
static constexpr int64_t JIT_DM_LENGTH = 300;
static constexpr int64_t JIT_DM_HAS = 301;
static constexpr int64_t JIT_DM_FIND = 302;
static constexpr int64_t JIT_DM_CLEAR = 303;
static constexpr int64_t JIT_DM_APPEND = 304;
static constexpr int64_t JIT_DM_PUSH_BACK = 305;
static constexpr int64_t JIT_DM_POP_BACK = 306;
static constexpr int64_t JIT_DM_PUSH_FRONT = 307;
static constexpr int64_t JIT_DM_POP_FRONT = 308;
static constexpr int64_t JIT_DM_RESIZE = 309;
static constexpr int64_t JIT_DM_GET = 310;
static constexpr int64_t JIT_DM_ERASE = 311;
static constexpr int64_t JIT_DM_KEYS = 312;
static constexpr int64_t JIT_DM_VALUES = 313;
static constexpr int64_t JIT_DM_IS_EMPTY = 314;
static constexpr int64_t JIT_DM_BEGINS_WITH = 315;
static constexpr int64_t JIT_DM_ENDS_WITH = 316;
static constexpr int64_t JIT_DM_CONTAINS = 317;
static constexpr int64_t JIT_DM_SUBSTR = 318;
static constexpr int64_t JIT_DM_REPLACE = 319;
static constexpr int64_t JIT_DM_TO_LOWER = 320;
static constexpr int64_t JIT_DM_TO_UPPER = 321;
static constexpr int64_t JIT_DM_STRIP_EDGES = 322;
static constexpr int64_t JIT_DM_FORMAT = 323;
static constexpr int64_t JIT_DM_LENGTH_SQUARED = 324;
static constexpr int64_t JIT_DM_NORMALIZED = 325;
static constexpr int64_t JIT_DM_DOT = 326;
static constexpr int64_t JIT_DM_DISTANCE_TO = 327;
static constexpr int64_t JIT_DM_DISTANCE_SQUARED_TO = 328;
static constexpr int64_t JIT_DM_ANGLE = 329;
static constexpr int64_t JIT_DM_ANGLE_TO = 330;
static constexpr int64_t JIT_DM_ANGLE_TO_POINT = 331;
static constexpr int64_t JIT_DM_CROSS = 332;
static constexpr int64_t JIT_DM_MOVE_TOWARD = 333;
static constexpr int64_t JIT_DM_LERP = 334;
extern "C" void gdjit_self_assign(void *p_slot, void *p_instance);
extern "C" void gdjit_class_assign(void *p_slot, void *p_script);
extern "C" void gdjit_variant_assign(void *p_dst, void *p_src);
extern "C" void gdjit_variant_dtor(void *p_slot);
extern "C" void gdjit_obj_unref_zero(void *p_obj);
extern "C" void gdjit_feedback_miss(void *p_ctx, int64_t p_ip);
extern "C" int64_t gdjit_string_add(void *p_dst, void *p_a, void *p_b);
extern "C" int64_t gdjit_vec2_rotated(void *p_dst, void *p_base, double p_angle);
extern "C" int64_t gdjit_validated_bind_call(const void *p_method, void *p_receiver, const void *p_args, int64_t p_argc, Variant *p_dst);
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
extern "C" int64_t gdjit_math_op(void *p_dst, int64_t p_kind, const void *p_a, const void *p_b, const void *p_c);
extern "C" double gdjit_math_du(int64_t p_kind, double p_x);
extern "C" int64_t gdjit_math_iu(int64_t p_kind, double p_x);
extern "C" double gdjit_math_db(int64_t p_kind, double p_a, double p_b);
extern "C" double gdjit_math_d3(int64_t p_kind, double p_a, double p_b, double p_c);
extern "C" double gdjit_math_d5(int64_t p_kind, double p_a, double p_b, double p_c, double p_d, double p_e);
extern "C" int64_t gdjit_math_bd(int64_t p_kind, double p_a, double p_b);
extern "C" int64_t gdjit_math_ii(int64_t p_kind, int64_t p_a, int64_t p_b);
extern "C" int64_t gdjit_math_iii(int64_t p_kind, int64_t p_a, int64_t p_b, int64_t p_c);
extern "C" int64_t gdjit_math_di(int64_t p_kind, double p_a, int64_t p_b);
extern "C" int64_t gdjit_vec2_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2);
extern "C" int64_t gdjit_vec3_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2);
extern "C" int64_t gdjit_array_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2);
extern "C" int64_t gdjit_dict_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2);
extern "C" int64_t gdjit_packed_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2);
extern "C" int64_t gdjit_string_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2);
extern "C" int64_t gdjit_static_method(void *p_dst, void *p_a3, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2);
extern "C" int64_t gdjit_dynamic_method(void *p_dst, void *p_base, int64_t p_kind, const void *p_a0, const void *p_a1, const void *p_a2);
extern "C" int64_t gdjit_vec2_from_angle(void *p_dst, double p_angle);
extern "C" int64_t gdjit_color_from_hsv(void *p_dst, double p_h, double p_s, double p_v, double p_a);
extern "C" int64_t gdjit_string_chr(void *p_dst, int64_t p_code);
extern "C" int64_t gdjit_indexed_get(void *p_dst, const void *p_base, const void *p_index, int64_t p_getter);
extern "C" int64_t gdjit_indexed_set(void *p_base, const void *p_index, const void *p_value, int64_t p_setter);
extern "C" int64_t gdjit_string_format(void *p_dst, const void *p_left, const void *p_right);
extern "C" int64_t gdjit_validated_op(void *p_dst, const void *p_a, const void *p_b, int64_t p_fn);
extern "C" int64_t gdjit_named_get_validated(void *p_dst, const void *p_base, int64_t p_getter);
extern "C" int64_t gdjit_named_set_validated(void *p_base, const void *p_value, int64_t p_setter);
extern "C" int64_t gdjit_named_get(void *p_dst, const void *p_base, const void *p_name);
extern "C" int64_t gdjit_named_set(void *p_base, const void *p_value, const void *p_name, void *p_ctx);
extern "C" int64_t gdjit_get_member(void *p_dst, void *p_ctx, const void *p_name);
extern "C" int64_t gdjit_set_member(void *p_value, void *p_ctx, const void *p_name);
extern "C" int64_t gdjit_str_value(void *p_dst, const void *p_arg);
extern "C" int64_t gdjit_variant_operator(void *p_dst, const void *p_a, const void *p_b, int64_t p_op);
extern "C" int64_t gdjit_loop_osr(void *p_ctx, int64_t p_resume_ip);




class GDScriptMIRJIT {
public:
	enum class State { Uncompiled, Building, Compiled, Unsupported };
	enum class TierMode { Tier1, Tier2 };

	struct OutlinedCall {
		GDScriptFunction *target = nullptr;
		String import_name;
	};
	struct SiteFeedback {
		std::atomic<uint64_t> total{ 0 };
		std::atomic<uint64_t> mask{ 0 };
		std::atomic<uint32_t> top1_count{ 0 };
		std::atomic<uint32_t> top2_count{ 0 };
		int32_t top1_type = -1;
		int32_t top2_type = -1;
	};
	struct Entry {
		State state = State::Uncompiled;
		bool mir_built = false;
		String unsupported_reason;
		void *mir_ctx = nullptr; // MIR_context_t (libmir), owns generated code
		void *module = nullptr; // MIR_module_t
		void *func_item = nullptr; // MIR_item_t
		void *dispatch_proto = nullptr; // MIR_item_t
		void *inline_blocks = nullptr; // opaque lifter scratch (freed with entry)
		void *code = nullptr; // generated native code (JITResult (*)(void*))
		Vector<Variant> shadow_constants;
		Vector<Vector<int32_t>> call_arg_lists;
		int inline_site_count = 0;
		std::atomic<GDScriptFunction *> *call_mf_cache = nullptr;
		GDScript **call_mf_scripts = nullptr;
		int call_mf_count = 0;
		SiteFeedback *feedback = nullptr;
		int feedback_size = 0;
		std::atomic<uint64_t> exec_count{ 0 };
		std::atomic<uint64_t> tier2_deopts{ 0 };
		bool tier2_blacklisted = false;
		void *tier2_mir_ctx = nullptr;
		void *tier2_module = nullptr;
		void *tier2_code = nullptr;
		void *tier2_func_item = nullptr;
		std::atomic<int> tier2_state{ 0 };
		std::atomic<uint64_t> samples_total{ 0 };
		Vector<OutlinedCall> outlined_calls;
		const int *fingerprint_code = nullptr;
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
	static int64_t dispatch(JITCtx *p_ctx, int64_t p_kind, int64_t p_args_id, int64_t p_bytecode_ip, int64_t p_extra, int64_t p_extra2);
	static Variant *resolve_addr(JITCtx *p_ctx, int32_t p_packed);

	static GDScriptMIRJIT *get_singleton();
	static void lift_aot(GDScriptFunction *p_fn);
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
};
