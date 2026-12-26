/**************************************************************************/
/*  gdscript_jit_lift.cpp                                                 */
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
#include "csetjmp"
#include "cstdarg"
#include "cstddef"
#include "cstdint"
#include "cstdio"
#include "cstdlib"
#include "cstring"
#include "functional"
#include "gdscript_jit.h"
#include "mir/mir.h"
#include "mutex"

#include "core/templates/hash_set.h"
#include "core/variant/variant_internal.h"

// Lifter for GDScript bytecode to libmir (plan step 3, core only).
// Every bytecode instruction becomes a call to GDScriptMIRJIT::dispatch
// (kind equals the opcode value, args_id indexes TierData::call_arg_lists)
// followed by MIR control flow, except unconditional jumps which become
// MIR_JMP directly. Await opcodes make the whole function Unsupported.
// Direct self-calls to eligible earlier-defined methods are inlined
// (plan step 6b) behind a CallSelfResolve guard, and validated
// INT/FLOAT add/sub/mul on stack slots take unboxed fast paths with
// the dispatch call as fallback (plan step 7).

namespace {

extern "C" volatile int32_t gdjit_outlined_depth;
extern "C" void *gdjit_mir_init_ctx();

typedef GDScriptFunction::Opcode Op;

static_assert(GDScriptFunction::OPCODE_END == 157, "opcode count changed; re-verify lift decode table");
static_assert(GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE == GDScriptFunction::OPCODE_ITERATE_BEGIN_OBJECT + 1, "iterate-begin layout changed");
static_assert(GDScriptFunction::OPCODE_ITERATE_RANGE == GDScriptFunction::OPCODE_ITERATE_OBJECT + 1, "iterate layout changed");
static_assert(GDScriptFunction::OPCODE_RETURN_TYPED_SCRIPT == GDScriptFunction::OPCODE_RETURN + 5, "return opcode range changed");

struct LiftInsn {
	int ip = 0;
	int opcode = 0;
	int incr = 0;
};

bool is_in_range(int p_op, int p_lo, int p_hi) {
	return p_op >= p_lo && p_hi >= p_op;
}

bool is_iterate_begin(int p_op) {
	return is_in_range(p_op, GDScriptFunction::OPCODE_ITERATE_BEGIN, GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE);
}

bool is_iterate(int p_op) {
	return is_in_range(p_op, GDScriptFunction::OPCODE_ITERATE, GDScriptFunction::OPCODE_ITERATE_RANGE);
}

bool is_return_op(int p_op) {
	return is_in_range(p_op, GDScriptFunction::OPCODE_RETURN, GDScriptFunction::OPCODE_RETURN_TYPED_SCRIPT);
}

bool is_jump_if_op(int p_op) {
	return p_op == GDScriptFunction::OPCODE_JUMP_IF || p_op == GDScriptFunction::OPCODE_JUMP_IF_NOT || p_op == GDScriptFunction::OPCODE_JUMP_IF_SHARED;
}

// Offset (from ip) of a jump-target word, or -1 when the opcode has none.
int jump_target_offset(int p_op) {
	if (p_op == GDScriptFunction::OPCODE_JUMP) {
		return 1;
	}
	if (is_jump_if_op(p_op)) {
		return 2;
	}
	if (p_op == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE) {
		return 6;
	}
	if (is_iterate_begin(p_op)) {
		return 4;
	}
	if (p_op == GDScriptFunction::OPCODE_ITERATE_RANGE) {
		return 5;
	}
	if (is_iterate(p_op)) {
		return 4;
	}
	return -1;
}

// Opcodes after which execution never falls through: the next
// instruction (if any) is a leader.
bool is_terminator(int p_op) {
	return p_op == GDScriptFunction::OPCODE_JUMP || is_jump_if_op(p_op) || p_op == GDScriptFunction::OPCODE_JUMP_TO_DEF_ARGUMENT || is_return_op(p_op) || p_op == GDScriptFunction::OPCODE_END;
}

// Instruction length for one opcode at ip, or -1 when unknown/invalid.
// Fixed lengths and the final increments of the variable-length family
// were verified against gdscript_vm.cpp handlers (CHECK_SPACE and the
// ip increment in each handler) and cross-checked with the
// disassembler. Variable-length handlers use LOAD_INSTRUCTION_ARGS:
// total advance equals 1 plus the arg-count word at ip+1 plus K, where
// K is the handler final ip increment (passed to var_incr here).
int decode_incr(int p_opcode, const int *p_code, int p_ip, int p_size) {
	if (is_in_range(p_opcode, GDScriptFunction::OPCODE_ITERATE_BEGIN, GDScriptFunction::OPCODE_ITERATE_BEGIN_OBJECT)) {
		return 5;
	}
	if (is_in_range(p_opcode, GDScriptFunction::OPCODE_ITERATE, GDScriptFunction::OPCODE_ITERATE_OBJECT)) {
		return 5;
	}
	if (is_in_range(p_opcode, GDScriptFunction::OPCODE_TYPE_ADJUST_BOOL, GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_VECTOR4_ARRAY)) {
		return 2;
	}
	const auto var_incr = [p_code, p_ip, p_size](int p_k) {
		if (p_ip + 1 >= p_size) {
			return -1;
		}
		const int count = p_code[p_ip + 1];
		if (0 > count) {
			return -1;
		}
		return 1 + count + p_k;
	};
	switch (Op(p_opcode)) {
		case Op::OPCODE_OPERATOR: {
			constexpr int pointer_words = int(sizeof(Variant::ValidatedOperatorEvaluator) / sizeof(int));
			return 7 + pointer_words;
		}
		case Op::OPCODE_OPERATOR_VALIDATED:
			return 5;
		case Op::OPCODE_TYPE_TEST_BUILTIN:
			return 4;
		case Op::OPCODE_TYPE_TEST_ARRAY:
			return 6;
		case Op::OPCODE_TYPE_TEST_DICTIONARY:
			return 9;
		case Op::OPCODE_TYPE_TEST_NATIVE:
			return 4;
		case Op::OPCODE_TYPE_TEST_SCRIPT:
			return 4;
		case Op::OPCODE_SET_KEYED:
			return 4;
		case Op::OPCODE_SET_KEYED_VALIDATED:
			return 5;
		case Op::OPCODE_SET_INDEXED_VALIDATED:
			return 5;
		case Op::OPCODE_GET_KEYED:
			return 4;
		case Op::OPCODE_GET_KEYED_VALIDATED:
			return 5;
		case Op::OPCODE_GET_INDEXED_VALIDATED:
			return 5;
		case Op::OPCODE_SET_NAMED:
			return 4;
		case Op::OPCODE_SET_NAMED_VALIDATED:
			return 4;
		case Op::OPCODE_GET_NAMED:
			return 4;
		case Op::OPCODE_GET_NAMED_VALIDATED:
			return 4;
		case Op::OPCODE_SET_MEMBER:
			return 3;
		case Op::OPCODE_GET_MEMBER:
			return 3;
		case Op::OPCODE_SET_STATIC_VARIABLE:
			return 4;
		case Op::OPCODE_GET_STATIC_VARIABLE:
			return 4;
		case Op::OPCODE_ASSIGN:
			return 3;
		case Op::OPCODE_ASSIGN_NULL:
			return 2;
		case Op::OPCODE_ASSIGN_TRUE:
			return 2;
		case Op::OPCODE_ASSIGN_FALSE:
			return 2;
		case Op::OPCODE_ASSIGN_TYPED_BUILTIN:
			return 4;
		case Op::OPCODE_ASSIGN_TYPED_ARRAY:
			return 6;
		case Op::OPCODE_ASSIGN_TYPED_DICTIONARY:
			return 9;
		case Op::OPCODE_ASSIGN_TYPED_NATIVE:
			return 4;
		case Op::OPCODE_ASSIGN_TYPED_SCRIPT:
			return 4;
		case Op::OPCODE_CAST_TO_BUILTIN:
			return 4;
		case Op::OPCODE_CAST_TO_NATIVE:
			return 4;
		case Op::OPCODE_CAST_TO_SCRIPT:
			return 4;
		case Op::OPCODE_CONSTRUCT:
			return var_incr(3);
		case Op::OPCODE_CONSTRUCT_VALIDATED:
			return var_incr(3);
		case Op::OPCODE_CONSTRUCT_ARRAY:
			return var_incr(2);
		case Op::OPCODE_CONSTRUCT_TYPED_ARRAY:
			return var_incr(4);
		case Op::OPCODE_CONSTRUCT_DICTIONARY:
			return var_incr(2);
		case Op::OPCODE_CONSTRUCT_TYPED_DICTIONARY:
			return var_incr(6);
		case Op::OPCODE_CALL:
			return var_incr(3);
		case Op::OPCODE_CALL_RETURN:
			return var_incr(3);
		case Op::OPCODE_CALL_ASYNC:
			return var_incr(3);
		case Op::OPCODE_CALL_UTILITY:
			return var_incr(3);
		case Op::OPCODE_CALL_UTILITY_VALIDATED:
			return var_incr(3);
		case Op::OPCODE_CALL_GDSCRIPT_UTILITY:
			return var_incr(3);
		case Op::OPCODE_CALL_BUILTIN_TYPE_VALIDATED:
			return var_incr(3);
		case Op::OPCODE_CALL_SELF_BASE:
			return var_incr(3);
		case Op::OPCODE_CALL_METHOD_BIND:
			return var_incr(3);
		case Op::OPCODE_CALL_METHOD_BIND_RET:
			return var_incr(3);
		case Op::OPCODE_CALL_BUILTIN_STATIC:
			return var_incr(4);
		case Op::OPCODE_CALL_NATIVE_STATIC:
			return var_incr(3);
		case Op::OPCODE_CALL_NATIVE_STATIC_VALIDATED_RETURN:
			return var_incr(3);
		case Op::OPCODE_CALL_NATIVE_STATIC_VALIDATED_NO_RETURN:
			return var_incr(3);
		case Op::OPCODE_CALL_METHOD_BIND_VALIDATED_RETURN:
			return var_incr(3);
		case Op::OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN:
			return var_incr(3);
		case Op::OPCODE_AWAIT:
			return 2;
		case Op::OPCODE_AWAIT_RESUME:
			return 2;
		case Op::OPCODE_CREATE_LAMBDA:
			return var_incr(3);
		case Op::OPCODE_CREATE_SELF_LAMBDA:
			return var_incr(3);
		case Op::OPCODE_JUMP:
			return 2;
		case Op::OPCODE_JUMP_IF:
			return 3;
		case Op::OPCODE_JUMP_IF_NOT:
			return 3;
		case Op::OPCODE_JUMP_TO_DEF_ARGUMENT:
			return 1;
		case Op::OPCODE_JUMP_IF_SHARED:
			return 3;
		case Op::OPCODE_RETURN:
			return 2;
		case Op::OPCODE_RETURN_TYPED_BUILTIN:
			return 3;
		case Op::OPCODE_RETURN_TYPED_ARRAY:
			return 5;
		case Op::OPCODE_RETURN_TYPED_DICTIONARY:
			return 8;
		case Op::OPCODE_RETURN_TYPED_NATIVE:
			return 3;
		case Op::OPCODE_RETURN_TYPED_SCRIPT:
			return 3;
		case Op::OPCODE_ITERATE_BEGIN_RANGE:
			return 7;
		case Op::OPCODE_ITERATE_RANGE:
			return 6;
		case Op::OPCODE_STORE_GLOBAL:
			return 3;
		case Op::OPCODE_STORE_NAMED_GLOBAL:
			return 3;
		case Op::OPCODE_ASSERT:
			return 3;
		case Op::OPCODE_BREAKPOINT:
			return 1;
		case Op::OPCODE_LINE:
			return 2;
		case Op::OPCODE_END:
			return 1;
		default: {
			// Remaining enumerators are the contiguous iterate and
			// type-adjust ranges handled above; anything else here is
			// an opcode this lifter does not know.
			if (is_iterate_begin(p_opcode) || is_iterate(p_opcode)) {
				return p_opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE ? 7 : p_opcode == GDScriptFunction::OPCODE_ITERATE_RANGE ? 6
																																		 : 5;
			}
			if (is_in_range(p_opcode, GDScriptFunction::OPCODE_TYPE_ADJUST_BOOL, GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_VECTOR4_ARRAY)) {
				return 2;
			}
			return -1;
		}
	}
}

// Index of the instruction starting at p_ip in ip order, or -1.
int find_insn(const LiftInsn *p_insns, int p_count, int p_ip) {
	int lo = 0;
	int hi = p_count - 1;
	while (hi >= lo) {
		const int mid = lo + (hi - lo) / 2;
		if (p_insns[mid].ip == p_ip) {
			return mid;
		}
		if (p_ip > p_insns[mid].ip) {
			lo = mid + 1;
		} else {
			hi = mid - 1;
		}
	}
	return -1;
}

int addr_type_of(int p_word) {
	return (p_word & GDScriptFunction::ADDR_TYPE_MASK) >> GDScriptFunction::ADDR_BITS;
}

enum UtilityInputSig {
	US_NONE,
	US_D,
	US_DD,
	US_DDD,
	US_D5,
	US_I,
	US_II,
	US_III,
	US_DI,
	US_POLY,
};

enum UtilityRetKind {
	UR_INT,
	UR_FLOAT,
	UR_BOOL,
	UR_POLY,
};

enum UtilityInlineOp {
	UI_NONE,
	UI_ABS,
	UI_SIGN,
	UI_MINI,
	UI_MAXI,
	UI_CLAMPI,
};

struct UtilityFastSpec {
	const char *name;
	int argc;
	UtilityInputSig input;
	UtilityRetKind ret;
	UtilityInlineOp inline_op;
};

static const UtilityFastSpec utility_fast_specs[] = {
	{ "abs", 1, US_POLY, UR_POLY, UI_ABS },
	{ "absi", 1, US_I, UR_INT, UI_ABS },
	{ "absf", 1, US_D, UR_FLOAT, UI_NONE },
	{ "sign", 1, US_POLY, UR_POLY, UI_SIGN },
	{ "signi", 1, US_I, UR_INT, UI_SIGN },
	{ "signf", 1, US_D, UR_FLOAT, UI_NONE },
	{ "mini", 2, US_II, UR_INT, UI_MINI },
	{ "maxi", 2, US_II, UR_INT, UI_MAXI },
	{ "minf", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "maxf", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "clampi", 3, US_III, UR_INT, UI_CLAMPI },
	{ "clampf", 3, US_DDD, UR_FLOAT, UI_NONE },
	{ "clamp", 3, US_POLY, UR_POLY, UI_NONE },
	{ "floor", 1, US_POLY, UR_POLY, UI_NONE },
	{ "ceil", 1, US_POLY, UR_POLY, UI_NONE },
	{ "round", 1, US_POLY, UR_POLY, UI_NONE },
	{ "floorf", 1, US_D, UR_FLOAT, UI_NONE },
	{ "ceilf", 1, US_D, UR_FLOAT, UI_NONE },
	{ "roundf", 1, US_D, UR_FLOAT, UI_NONE },
	{ "floori", 1, US_D, UR_INT, UI_NONE },
	{ "ceili", 1, US_D, UR_INT, UI_NONE },
	{ "roundi", 1, US_D, UR_INT, UI_NONE },
	{ "sqrt", 1, US_D, UR_FLOAT, UI_NONE },
	{ "pow", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "log", 1, US_D, UR_FLOAT, UI_NONE },
	{ "exp", 1, US_D, UR_FLOAT, UI_NONE },
	{ "sin", 1, US_D, UR_FLOAT, UI_NONE },
	{ "cos", 1, US_D, UR_FLOAT, UI_NONE },
	{ "tan", 1, US_D, UR_FLOAT, UI_NONE },
	{ "asin", 1, US_D, UR_FLOAT, UI_NONE },
	{ "acos", 1, US_D, UR_FLOAT, UI_NONE },
	{ "atan", 1, US_D, UR_FLOAT, UI_NONE },
	{ "sinh", 1, US_D, UR_FLOAT, UI_NONE },
	{ "cosh", 1, US_D, UR_FLOAT, UI_NONE },
	{ "tanh", 1, US_D, UR_FLOAT, UI_NONE },
	{ "asinh", 1, US_D, UR_FLOAT, UI_NONE },
	{ "acosh", 1, US_D, UR_FLOAT, UI_NONE },
	{ "atanh", 1, US_D, UR_FLOAT, UI_NONE },
	{ "deg_to_rad", 1, US_D, UR_FLOAT, UI_NONE },
	{ "rad_to_deg", 1, US_D, UR_FLOAT, UI_NONE },
	{ "linear_to_db", 1, US_D, UR_FLOAT, UI_NONE },
	{ "db_to_linear", 1, US_D, UR_FLOAT, UI_NONE },
	{ "is_nan", 1, US_D, UR_BOOL, UI_NONE },
	{ "is_inf", 1, US_D, UR_BOOL, UI_NONE },
	{ "is_finite", 1, US_D, UR_BOOL, UI_NONE },
	{ "is_zero_approx", 1, US_D, UR_BOOL, UI_NONE },
	{ "fmod", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "fposmod", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "atan2", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "snappedf", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "pingpong", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "angle_difference", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "randf", 0, US_NONE, UR_FLOAT, UI_NONE },
	{ "randi", 0, US_NONE, UR_INT, UI_NONE },
	{ "randf_range", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "randi_range", 2, US_II, UR_INT, UI_NONE },
	{ "randfn", 2, US_DD, UR_FLOAT, UI_NONE },
	{ "is_equal_approx", 2, US_DD, UR_BOOL, UI_NONE },
	{ "posmod", 2, US_II, UR_INT, UI_NONE },
	{ "snappedi", 2, US_DI, UR_INT, UI_NONE },
	{ "wrapi", 3, US_III, UR_INT, UI_NONE },
	{ "nearest_po2", 1, US_I, UR_INT, UI_NONE },
	{ "lerpf", 3, US_DDD, UR_FLOAT, UI_NONE },
	{ "inverse_lerp", 3, US_DDD, UR_FLOAT, UI_NONE },
	{ "smoothstep", 3, US_DDD, UR_FLOAT, UI_NONE },
	{ "move_toward", 3, US_DDD, UR_FLOAT, UI_NONE },
	{ "lerp_angle", 3, US_DDD, UR_FLOAT, UI_NONE },
	{ "rotate_toward", 3, US_DDD, UR_FLOAT, UI_NONE },
	{ "wrapf", 3, US_DDD, UR_FLOAT, UI_NONE },
	{ "remap", 5, US_D5, UR_FLOAT, UI_NONE },
};

static const UtilityFastSpec *find_utility_spec_by_name(const StringName &p_name) {
	for (const UtilityFastSpec &spec : utility_fast_specs) {
		if (p_name == StringName(spec.name)) {
			return &spec;
		}
	}
	return nullptr;
}

static const UtilityFastSpec *find_utility_spec_by_validated(Variant::ValidatedUtilityFunction p_fn) {
	if (!p_fn) {
		return nullptr;
	}
	for (const UtilityFastSpec &spec : utility_fast_specs) {
		if (p_fn == Variant::get_validated_utility_function(StringName(spec.name))) {
			return &spec;
		}
	}
	return nullptr;
}

enum StaticSpecial {
	SS_NONE = 0,
	SS_VEC2_FROM_ANGLE,
	SS_COLOR_FROM_HSV,
	SS_STRING_CHR,
};

enum MethodArgKind {
	MAK_VARIANT_PTR = 0,
	MAK_INT = 1,
	MAK_BOOL = 2,
};

struct BuiltinMethodSpec {
	Variant::Type type;
	const char *name;
	const char *external;
	int min_argc;
	int max_argc;
	bool is_static;
	StaticSpecial static_special;
	bool scalar_string;
	uint8_t arg_kinds;
	int64_t default_args[3];
};

#define BM_V(TYPE, NAME, EXT, MIN, MAX) { Variant::TYPE, NAME, EXT, MIN, MAX, false, SS_NONE, false, 0, { 0, 0, 0 } }
#define BM_S(TYPE, NAME, EXT, MIN, MAX, SP) { Variant::TYPE, NAME, EXT, MIN, MAX, true, SP, false, 0, { 0, 0, 0 } }
#define BM_STR(NAME, EXT, MIN, MAX, KINDS, D0, D1, D2) \
	{ \
		Variant::STRING, NAME, EXT, MIN, MAX, false, SS_NONE, true, KINDS, { \
			D0, D1, D2 \
		} \
	}
#define MK1(K0) (K0)
#define MK2(K0, K1) ((K0) | ((K1) << 2))
#define MK3(K0, K1, K2) ((K0) | ((K1) << 2) | ((K2) << 4))
#define BM_PACKED(TYPE, TAG) \
	BM_V(TYPE, "size", "gdjit_bm_packed_" TAG "_size", 0, 0), \
			BM_V(TYPE, "resize", "gdjit_bm_packed_" TAG "_resize", 1, 1), \
			BM_V(TYPE, "append", "gdjit_bm_packed_" TAG "_append", 1, 1), \
			BM_V(TYPE, "push_back", "gdjit_bm_packed_" TAG "_push_back", 1, 1)

static const BuiltinMethodSpec builtin_method_specs[] = {
	BM_V(VECTOR2, "length", "gdjit_bm_vec2_length", 0, 0),
	BM_V(VECTOR2, "length_squared", "gdjit_bm_vec2_length_squared", 0, 0),
	BM_V(VECTOR2, "normalized", "gdjit_bm_vec2_normalized", 0, 0),
	BM_V(VECTOR2, "dot", "gdjit_bm_vec2_dot", 1, 1),
	BM_V(VECTOR2, "distance_to", "gdjit_bm_vec2_distance_to", 1, 1),
	BM_V(VECTOR2, "distance_squared_to", "gdjit_bm_vec2_distance_squared_to", 1, 1),
	BM_V(VECTOR2, "angle", "gdjit_bm_vec2_angle", 0, 0),
	BM_V(VECTOR2, "angle_to", "gdjit_bm_vec2_angle_to", 1, 1),
	BM_V(VECTOR2, "angle_to_point", "gdjit_bm_vec2_angle_to_point", 1, 1),
	BM_V(VECTOR2, "move_toward", "gdjit_bm_vec2_move_toward", 2, 2),
	BM_V(VECTOR2, "lerp", "gdjit_bm_vec2_lerp", 2, 2),
	BM_V(VECTOR3, "length", "gdjit_bm_vec3_length", 0, 0),
	BM_V(VECTOR3, "length_squared", "gdjit_bm_vec3_length_squared", 0, 0),
	BM_V(VECTOR3, "normalized", "gdjit_bm_vec3_normalized", 0, 0),
	BM_V(VECTOR3, "dot", "gdjit_bm_vec3_dot", 1, 1),
	BM_V(VECTOR3, "cross", "gdjit_bm_vec3_cross", 1, 1),
	BM_V(VECTOR3, "distance_to", "gdjit_bm_vec3_distance_to", 1, 1),
	BM_V(VECTOR3, "distance_squared_to", "gdjit_bm_vec3_distance_squared_to", 1, 1),
	BM_V(VECTOR3, "angle_to", "gdjit_bm_vec3_angle_to", 1, 1),
	BM_V(VECTOR3, "move_toward", "gdjit_bm_vec3_move_toward", 2, 2),
	BM_V(VECTOR3, "lerp", "gdjit_bm_vec3_lerp", 2, 2),
	BM_V(ARRAY, "size", "gdjit_bm_array_size", 0, 0),
	BM_V(ARRAY, "append", "gdjit_bm_array_append", 1, 1),
	BM_V(ARRAY, "push_back", "gdjit_bm_array_push_back", 1, 1),
	BM_V(ARRAY, "pop_back", "gdjit_bm_array_pop_back", 0, 0),
	BM_V(ARRAY, "has", "gdjit_bm_array_has", 1, 1),
	BM_V(ARRAY, "find", "gdjit_bm_array_find", 1, 2),
	BM_V(ARRAY, "clear", "gdjit_bm_array_clear", 0, 0),
	BM_V(ARRAY, "resize", "gdjit_bm_array_resize", 1, 1),
	BM_V(ARRAY, "push_front", "gdjit_bm_array_push_front", 1, 1),
	BM_V(ARRAY, "pop_front", "gdjit_bm_array_pop_front", 0, 0),
	BM_V(DICTIONARY, "size", "gdjit_bm_dict_size", 0, 0),
	BM_V(DICTIONARY, "has", "gdjit_bm_dict_has", 1, 1),
	BM_V(DICTIONARY, "get", "gdjit_bm_dict_get", 1, 2),
	BM_V(DICTIONARY, "erase", "gdjit_bm_dict_erase", 1, 1),
	BM_V(DICTIONARY, "clear", "gdjit_bm_dict_clear", 0, 0),
	BM_V(DICTIONARY, "keys", "gdjit_bm_dict_keys", 0, 0),
	BM_V(DICTIONARY, "values", "gdjit_bm_dict_values", 0, 0),
	BM_STR("length", "gdjit_bm_string_length", 0, 0, 0, 0, 0, 0),
	BM_STR("is_empty", "gdjit_bm_string_is_empty", 0, 0, 0, 0, 0, 0),
	BM_STR("begins_with", "gdjit_bm_string_begins_with", 1, 1, 0, 0, 0, 0),
	BM_STR("ends_with", "gdjit_bm_string_ends_with", 1, 1, 0, 0, 0, 0),
	BM_STR("contains", "gdjit_bm_string_contains", 1, 1, 0, 0, 0, 0),
	BM_STR("find", "gdjit_bm_string_find", 1, 2, (MAK_VARIANT_PTR) | (MAK_INT << 2), 0, 0, 0),
	BM_STR("substr", "gdjit_bm_string_substr", 1, 2, (MAK_INT) | (MAK_INT << 2), 0, -1, 0),
	BM_STR("replace", "gdjit_bm_string_replace", 2, 2, 0, 0, 0, 0),
	BM_STR("to_lower", "gdjit_bm_string_to_lower", 0, 0, 0, 0, 0, 0),
	BM_STR("to_upper", "gdjit_bm_string_to_upper", 0, 0, 0, 0, 0, 0),
	BM_STR("strip_edges", "gdjit_bm_string_strip_edges", 0, 2, MK2(MAK_BOOL, MAK_BOOL), 1, 1, 0),
	BM_STR("format", "gdjit_bm_string_format", 1, 2, 0, 0, 0, 0),
	BM_STR("reverse", "gdjit_bm_string_reverse", 0, 0, 0, 0, 0, 0),
	BM_STR("capitalize", "gdjit_bm_string_capitalize", 0, 0, 0, 0, 0, 0),
	BM_STR("to_camel_case", "gdjit_bm_string_to_camel_case", 0, 0, 0, 0, 0, 0),
	BM_STR("to_pascal_case", "gdjit_bm_string_to_pascal_case", 0, 0, 0, 0, 0, 0),
	BM_STR("to_snake_case", "gdjit_bm_string_to_snake_case", 0, 0, 0, 0, 0, 0),
	BM_STR("to_kebab_case", "gdjit_bm_string_to_kebab_case", 0, 0, 0, 0, 0, 0),
	BM_STR("strip_escapes", "gdjit_bm_string_strip_escapes", 0, 0, 0, 0, 0, 0),
	BM_STR("dedent", "gdjit_bm_string_dedent", 0, 0, 0, 0, 0, 0),
	BM_STR("simplify_path", "gdjit_bm_string_simplify_path", 0, 0, 0, 0, 0, 0),
	BM_STR("get_base_dir", "gdjit_bm_string_get_base_dir", 0, 0, 0, 0, 0, 0),
	BM_STR("get_file", "gdjit_bm_string_get_file", 0, 0, 0, 0, 0, 0),
	BM_STR("get_extension", "gdjit_bm_string_get_extension", 0, 0, 0, 0, 0, 0),
	BM_STR("get_basename", "gdjit_bm_string_get_basename", 0, 0, 0, 0, 0, 0),
	BM_STR("md5_text", "gdjit_bm_string_md5_text", 0, 0, 0, 0, 0, 0),
	BM_STR("sha1_text", "gdjit_bm_string_sha1_text", 0, 0, 0, 0, 0, 0),
	BM_STR("sha256_text", "gdjit_bm_string_sha256_text", 0, 0, 0, 0, 0, 0),
	BM_STR("uri_encode", "gdjit_bm_string_uri_encode", 0, 0, 0, 0, 0, 0),
	BM_STR("uri_decode", "gdjit_bm_string_uri_decode", 0, 0, 0, 0, 0, 0),
	BM_STR("uri_file_decode", "gdjit_bm_string_uri_file_decode", 0, 0, 0, 0, 0, 0),
	BM_STR("c_escape", "gdjit_bm_string_c_escape", 0, 0, 0, 0, 0, 0),
	BM_STR("c_unescape", "gdjit_bm_string_c_unescape", 0, 0, 0, 0, 0, 0),
	BM_STR("json_escape", "gdjit_bm_string_json_escape", 0, 0, 0, 0, 0, 0),
	BM_STR("xml_unescape", "gdjit_bm_string_xml_unescape", 0, 0, 0, 0, 0, 0),
	BM_STR("validate_node_name", "gdjit_bm_string_validate_node_name", 0, 0, 0, 0, 0, 0),
	BM_STR("validate_filename", "gdjit_bm_string_validate_filename", 0, 0, 0, 0, 0, 0),
	BM_STR("is_absolute_path", "gdjit_bm_string_is_absolute_path", 0, 0, 0, 0, 0, 0),
	BM_STR("is_relative_path", "gdjit_bm_string_is_relative_path", 0, 0, 0, 0, 0, 0),
	BM_STR("is_valid_int", "gdjit_bm_string_is_valid_int", 0, 0, 0, 0, 0, 0),
	BM_STR("is_valid_float", "gdjit_bm_string_is_valid_float", 0, 0, 0, 0, 0, 0),
	BM_STR("is_valid_html_color", "gdjit_bm_string_is_valid_html_color", 0, 0, 0, 0, 0, 0),
	BM_STR("is_valid_ip_address", "gdjit_bm_string_is_valid_ip_address", 0, 0, 0, 0, 0, 0),
	BM_STR("is_valid_filename", "gdjit_bm_string_is_valid_filename", 0, 0, 0, 0, 0, 0),
	BM_STR("is_valid_identifier", "gdjit_bm_string_is_valid_identifier", 0, 0, 0, 0, 0, 0),
	BM_STR("is_valid_ascii_identifier", "gdjit_bm_string_is_valid_ascii_identifier", 0, 0, 0, 0, 0, 0),
	BM_STR("is_valid_unicode_identifier", "gdjit_bm_string_is_valid_unicode_identifier", 0, 0, 0, 0, 0, 0),
	BM_STR("to_int", "gdjit_bm_string_to_int", 0, 0, 0, 0, 0, 0),
	BM_STR("to_float", "gdjit_bm_string_to_float", 0, 0, 0, 0, 0, 0),
	BM_STR("hex_to_int", "gdjit_bm_string_hex_to_int", 0, 0, 0, 0, 0, 0),
	BM_STR("bin_to_int", "gdjit_bm_string_bin_to_int", 0, 0, 0, 0, 0, 0),
	BM_STR("hash", "gdjit_bm_string_hash", 0, 0, 0, 0, 0, 0),
	BM_STR("is_subsequence_of", "gdjit_bm_string_is_subsequence_of", 1, 1, 0, 0, 0, 0),
	BM_STR("is_subsequence_ofn", "gdjit_bm_string_is_subsequence_ofn", 1, 1, 0, 0, 0, 0),
	BM_STR("similarity", "gdjit_bm_string_similarity", 1, 1, 0, 0, 0, 0),
	BM_STR("casecmp_to", "gdjit_bm_string_casecmp_to", 1, 1, 0, 0, 0, 0),
	BM_STR("nocasecmp_to", "gdjit_bm_string_nocasecmp_to", 1, 1, 0, 0, 0, 0),
	BM_STR("naturalcasecmp_to", "gdjit_bm_string_naturalcasecmp_to", 1, 1, 0, 0, 0, 0),
	BM_STR("naturalnocasecmp_to", "gdjit_bm_string_naturalnocasecmp_to", 1, 1, 0, 0, 0, 0),
	BM_STR("filecasecmp_to", "gdjit_bm_string_filecasecmp_to", 1, 1, 0, 0, 0, 0),
	BM_STR("filenocasecmp_to", "gdjit_bm_string_filenocasecmp_to", 1, 1, 0, 0, 0, 0),
	BM_STR("match", "gdjit_bm_string_match", 1, 1, 0, 0, 0, 0),
	BM_STR("matchn", "gdjit_bm_string_matchn", 1, 1, 0, 0, 0, 0),
	BM_STR("containsn", "gdjit_bm_string_containsn", 1, 1, 0, 0, 0, 0),
	BM_STR("lstrip", "gdjit_bm_string_lstrip", 1, 1, 0, 0, 0, 0),
	BM_STR("rstrip", "gdjit_bm_string_rstrip", 1, 1, 0, 0, 0, 0),
	BM_STR("trim_prefix", "gdjit_bm_string_trim_prefix", 1, 1, 0, 0, 0, 0),
	BM_STR("trim_suffix", "gdjit_bm_string_trim_suffix", 1, 1, 0, 0, 0, 0),
	BM_STR("path_join", "gdjit_bm_string_path_join", 1, 1, 0, 0, 0, 0),
	BM_STR("indent", "gdjit_bm_string_indent", 1, 1, 0, 0, 0, 0),
	BM_STR("get_slice_count", "gdjit_bm_string_get_slice_count", 1, 1, 0, 0, 0, 0),
	BM_STR("repeat", "gdjit_bm_string_repeat", 1, 1, MK1(MAK_INT), 0, 0, 0),
	BM_STR("left", "gdjit_bm_string_left", 1, 1, MK1(MAK_INT), 0, 0, 0),
	BM_STR("right", "gdjit_bm_string_right", 1, 1, MK1(MAK_INT), 0, 0, 0),
	BM_STR("unicode_at", "gdjit_bm_string_unicode_at", 1, 1, MK1(MAK_INT), 0, 0, 0),
	BM_STR("pad_decimals", "gdjit_bm_string_pad_decimals", 1, 1, MK1(MAK_INT), 0, 0, 0),
	BM_STR("pad_zeros", "gdjit_bm_string_pad_zeros", 1, 1, MK1(MAK_INT), 0, 0, 0),
	BM_STR("get_slicec", "gdjit_bm_string_get_slicec", 2, 2, MK2(MAK_INT, MAK_INT), 0, 0, 0),
	BM_STR("get_slice", "gdjit_bm_string_get_slice", 2, 2, MK2(MAK_VARIANT_PTR, MAK_INT), 0, 0, 0),
	BM_STR("findn", "gdjit_bm_string_findn", 1, 2, MK2(MAK_VARIANT_PTR, MAK_INT), 0, 0, 0),
	BM_STR("rfind", "gdjit_bm_string_rfind", 1, 2, MK2(MAK_VARIANT_PTR, MAK_INT), 0, -1, 0),
	BM_STR("rfindn", "gdjit_bm_string_rfindn", 1, 2, MK2(MAK_VARIANT_PTR, MAK_INT), 0, -1, 0),
	BM_STR("count", "gdjit_bm_string_count", 1, 3, MK3(MAK_VARIANT_PTR, MAK_INT, MAK_INT), 0, 0, 0),
	BM_STR("countn", "gdjit_bm_string_countn", 1, 3, MK3(MAK_VARIANT_PTR, MAK_INT, MAK_INT), 0, 0, 0),
	BM_STR("insert", "gdjit_bm_string_insert", 2, 2, MK2(MAK_INT, MAK_VARIANT_PTR), 0, 0, 0),
	BM_STR("erase", "gdjit_bm_string_erase", 1, 2, MK2(MAK_INT, MAK_INT), 0, 1, 0),
	BM_STR("lpad", "gdjit_bm_string_lpad", 1, 2, MK2(MAK_INT, MAK_VARIANT_PTR), 0, 0, 0),
	BM_STR("rpad", "gdjit_bm_string_rpad", 1, 2, MK2(MAK_INT, MAK_VARIANT_PTR), 0, 0, 0),
	BM_STR("is_valid_hex_number", "gdjit_bm_string_is_valid_hex_number", 0, 1, MK1(MAK_BOOL), 0, 0, 0),
	BM_STR("xml_escape", "gdjit_bm_string_xml_escape", 0, 1, MK1(MAK_BOOL), 0, 0, 0),
	BM_STR("split", "gdjit_bm_string_split", 0, 3, MK3(MAK_VARIANT_PTR, MAK_BOOL, MAK_INT), 0, 1, 0),
	BM_STR("rsplit", "gdjit_bm_string_rsplit", 0, 3, MK3(MAK_VARIANT_PTR, MAK_BOOL, MAK_INT), 0, 1, 0),
	BM_PACKED(PACKED_BYTE_ARRAY, "byte_array"),
	BM_PACKED(PACKED_INT32_ARRAY, "int32_array"),
	BM_PACKED(PACKED_INT64_ARRAY, "int64_array"),
	BM_PACKED(PACKED_FLOAT32_ARRAY, "float32_array"),
	BM_PACKED(PACKED_FLOAT64_ARRAY, "float64_array"),
	BM_PACKED(PACKED_STRING_ARRAY, "string_array"),
	BM_PACKED(PACKED_VECTOR2_ARRAY, "vector2_array"),
	BM_PACKED(PACKED_VECTOR3_ARRAY, "vector3_array"),
	BM_PACKED(PACKED_COLOR_ARRAY, "color_array"),
	BM_PACKED(PACKED_VECTOR4_ARRAY, "vector4_array"),
	BM_S(VECTOR2, "from_angle", "gdjit_bm_static_vec2_from_angle", 1, 1, SS_VEC2_FROM_ANGLE),
	BM_S(COLOR, "from_hsv", "gdjit_bm_static_color_from_hsv", 3, 4, SS_COLOR_FROM_HSV),
	BM_S(STRING, "chr", "gdjit_bm_static_string_chr", 1, 1, SS_STRING_CHR),
	BM_S(STRING, "num_scientific", "gdjit_bm_static_string_num_scientific", 1, 1, SS_NONE),
	BM_S(STRING, "num", "gdjit_bm_static_string_num", 1, 2, SS_NONE),
	BM_S(STRING, "num_int64", "gdjit_bm_static_string_num_int64", 1, 3, SS_NONE),
	BM_S(STRING, "num_uint64", "gdjit_bm_static_string_num_uint64", 1, 3, SS_NONE),
	BM_S(STRING, "humanize_size", "gdjit_bm_static_string_humanize_size", 1, 1, SS_NONE),
	BM_S(VECTOR3, "octahedron_decode", "gdjit_bm_static_vector3_octahedron_decode", 1, 1, SS_NONE),
	BM_S(QUATERNION, "from_euler", "gdjit_bm_static_quaternion_from_euler", 1, 1, SS_NONE),
	BM_S(COLOR, "hex", "gdjit_bm_static_color_hex", 1, 1, SS_NONE),
	BM_S(COLOR, "hex64", "gdjit_bm_static_color_hex64", 1, 1, SS_NONE),
	BM_S(COLOR, "html", "gdjit_bm_static_color_html", 1, 1, SS_NONE),
	BM_S(COLOR, "html_is_valid", "gdjit_bm_static_color_html_is_valid", 1, 1, SS_NONE),
	BM_S(COLOR, "from_string", "gdjit_bm_static_color_from_string", 1, 2, SS_NONE),
	BM_S(COLOR, "from_ok_hsl", "gdjit_bm_static_color_from_ok_hsl", 3, 4, SS_NONE),
	BM_S(COLOR, "from_rgbe9995", "gdjit_bm_static_color_from_rgbe9995", 1, 1, SS_NONE),
	BM_S(COLOR, "from_rgba8", "gdjit_bm_static_color_from_rgba8", 3, 4, SS_NONE),
};

#undef BM_V
#undef BM_S
#undef BM_PACKED
#undef BM_STR
#undef MK1
#undef MK2
#undef MK3

struct DynamicMethodSpec {
	const char *name;
	int min_argc;
	int max_argc;
};

static const DynamicMethodSpec dynamic_method_specs[] = {
	{ "length", 0, 0 },
	{ "has", 1, 1 },
	{ "find", 1, 2 },
	{ "clear", 0, 0 },
	{ "append", 1, 1 },
	{ "push_back", 1, 1 },
	{ "pop_back", 0, 0 },
	{ "push_front", 1, 1 },
	{ "pop_front", 0, 0 },
	{ "resize", 1, 1 },
	{ "get", 1, 2 },
	{ "erase", 1, 1 },
	{ "keys", 0, 0 },
	{ "values", 0, 0 },
	{ "is_empty", 0, 0 },
	{ "begins_with", 1, 1 },
	{ "ends_with", 1, 1 },
	{ "contains", 1, 1 },
	{ "substr", 1, 2 },
	{ "replace", 2, 2 },
	{ "to_lower", 0, 0 },
	{ "to_upper", 0, 0 },
	{ "strip_edges", 0, 2 },
	{ "format", 1, 2 },
	{ "length_squared", 0, 0 },
	{ "normalized", 0, 0 },
	{ "dot", 1, 1 },
	{ "distance_to", 1, 1 },
	{ "distance_squared_to", 1, 1 },
	{ "angle", 0, 0 },
	{ "angle_to", 1, 1 },
	{ "angle_to_point", 1, 1 },
	{ "cross", 1, 1 },
	{ "move_toward", 2, 2 },
	{ "lerp", 2, 2 },
};

struct InlineMemberSpec {
	Variant::Type type;
	const char *name;
	int comp;
};

static const InlineMemberSpec inline_member_specs[] = {
	{ Variant::VECTOR2, "x", 0 },
	{ Variant::VECTOR2, "y", 1 },
	{ Variant::VECTOR3, "x", 0 },
	{ Variant::VECTOR3, "y", 1 },
	{ Variant::VECTOR3, "z", 2 },
	{ Variant::VECTOR4, "x", 0 },
	{ Variant::VECTOR4, "y", 1 },
	{ Variant::VECTOR4, "z", 2 },
	{ Variant::VECTOR4, "w", 3 },
	{ Variant::COLOR, "r", 0 },
	{ Variant::COLOR, "g", 1 },
	{ Variant::COLOR, "b", 2 },
	{ Variant::COLOR, "a", 3 },
	{ Variant::VECTOR2I, "x", 0 },
	{ Variant::VECTOR2I, "y", 1 },
	{ Variant::VECTOR3I, "x", 0 },
	{ Variant::VECTOR3I, "y", 1 },
	{ Variant::VECTOR3I, "z", 2 },
	{ Variant::VECTOR4I, "x", 0 },
	{ Variant::VECTOR4I, "y", 1 },
	{ Variant::VECTOR4I, "z", 2 },
	{ Variant::VECTOR4I, "w", 3 },
	{ Variant::PLANE, "x", 0 },
	{ Variant::PLANE, "y", 1 },
	{ Variant::PLANE, "z", 2 },
	{ Variant::PLANE, "d", 3 },
	{ Variant::QUATERNION, "x", 0 },
	{ Variant::QUATERNION, "y", 1 },
	{ Variant::QUATERNION, "z", 2 },
	{ Variant::QUATERNION, "w", 3 },
};

static const InlineMemberSpec *find_inline_member_getter(Variant::ValidatedGetter p_fn) {
	if (!p_fn) {
		return nullptr;
	}
	for (const InlineMemberSpec &spec : inline_member_specs) {
		if (p_fn == Variant::get_member_validated_getter(spec.type, StringName(spec.name))) {
			return &spec;
		}
	}
	return nullptr;
}

static const InlineMemberSpec *find_inline_member_setter(Variant::ValidatedSetter p_fn) {
	if (!p_fn) {
		return nullptr;
	}
	for (const InlineMemberSpec &spec : inline_member_specs) {
		if (p_fn == Variant::get_member_validated_setter(spec.type, StringName(spec.name))) {
			return &spec;
		}
	}
	return nullptr;
}

static const InlineMemberSpec *find_inline_member_by_name(const StringName &p_name) {
	for (const InlineMemberSpec &spec : inline_member_specs) {
		if (p_name == StringName(spec.name)) {
			return &spec;
		}
	}
	return nullptr;
}

static const InlineMemberSpec *inline_member_spec_for(bool p_get, bool p_validated, const void *p_aux_ptr) {
	if (p_validated) {
		return p_get ? find_inline_member_getter((Variant::ValidatedGetter)p_aux_ptr) : find_inline_member_setter((Variant::ValidatedSetter)p_aux_ptr);
	}
	if (!p_aux_ptr) {
		return nullptr;
	}
	return find_inline_member_by_name(*(const StringName *)p_aux_ptr);
}

static const DynamicMethodSpec *find_dynamic_method_spec(const StringName &p_name) {
	for (const DynamicMethodSpec &spec : dynamic_method_specs) {
		if (p_name == StringName(spec.name)) {
			return &spec;
		}
	}
	return nullptr;
}

static const BuiltinMethodSpec *find_static_method_spec(Variant::Type p_type, const StringName &p_name) {
	for (const BuiltinMethodSpec &spec : builtin_method_specs) {
		if (spec.is_static && spec.type == p_type && p_name == StringName(spec.name)) {
			return &spec;
		}
	}
	return nullptr;
}

static const BuiltinMethodSpec *find_builtin_method_spec(Variant::ValidatedBuiltInMethod p_fn) {
	if (!p_fn) {
		return nullptr;
	}
	for (const BuiltinMethodSpec &spec : builtin_method_specs) {
		if (!spec.is_static && p_fn == Variant::get_validated_builtin_method(spec.type, StringName(spec.name))) {
			return &spec;
		}
	}
	return nullptr;
}

static int utility_fast_ret_type(const UtilityFastSpec *p_spec) {
	if (!p_spec) {
		return 0;
	}
	return p_spec->ret == UR_INT ? 1 : p_spec->ret == UR_FLOAT ? 2
															   : 0;
}

// Decoded instruction boundaries, leaders, and default-argument
// targets for one function body. Produced by prescan_code() and used
// for the top-level function and for every inlined target alike (a
// target whose prescan fails, e.g. because it contains an await, is
// simply ineligible for inlining).
struct LiftPrescan {
	LiftInsn *insns = nullptr;
	int insn_count = 0;
	int *leaders = nullptr;
	int leader_count = 0;
	int *def_targets = nullptr;
	int def_target_count = 0;
};

void free_prescan(LiftPrescan &p_pre) {
	if (p_pre.insns) {
		memfree(p_pre.insns);
		p_pre.insns = nullptr;
	}
	if (p_pre.leaders) {
		memfree(p_pre.leaders);
		p_pre.leaders = nullptr;
	}
	if (p_pre.def_targets) {
		memfree(p_pre.def_targets);
		p_pre.def_targets = nullptr;
	}
	p_pre.insn_count = 0;
	p_pre.leader_count = 0;
	p_pre.def_target_count = 0;
}

// Pre-scan decode of one bytecode body: instruction boundaries, await
// check, leaders, and default-argument targets. Returns false (with
// everything freed) when the body cannot be lifted.
bool prescan_code(const int *p_code, int p_code_size, const int *p_def_ptr, int p_def_count, LiftPrescan &r_out, String &r_reason) {
	r_out = LiftPrescan();
	unsigned char *leader_flags = nullptr;
	const auto cleanup_fail = [&r_out, &leader_flags](const String &p_reason, String &r_err) {
		r_err = p_reason;
		free_prescan(r_out);
		if (leader_flags) {
			memfree(leader_flags);
			leader_flags = nullptr;
		}
		return false;
	};
	if (!p_code || !(p_code_size > 0)) {
		return cleanup_fail("missing bytecode", r_reason);
	}
	const int code_size = p_code_size;
	r_out.insns = (LiftInsn *)memalloc(sizeof(LiftInsn) * size_t(code_size));
	leader_flags = (unsigned char *)memalloc(size_t(code_size));
	if (!r_out.insns || !leader_flags) {
		return cleanup_fail("out of memory in prescan", r_reason);
	}
	for (int i = 0; code_size > i; i++) {
		leader_flags[i] = 0;
	}
	const auto add_leader = [leader_flags](int p_ip) {
		leader_flags[p_ip] = 1;
	};

	// Pre-scan decode: instruction boundaries, await check, and the
	// leaders that do not depend on target validation yet.
	int ip = 0;
	while (code_size > ip) {
		const int opcode = p_code[ip];
		if (0 > opcode || opcode > GDScriptFunction::OPCODE_END) {
			return cleanup_fail("invalid opcode " + itos(opcode) + " at ip " + itos(ip), r_reason);
		}
		if (opcode == GDScriptFunction::OPCODE_AWAIT || opcode == GDScriptFunction::OPCODE_AWAIT_RESUME) {
			return cleanup_fail("await is not supported by the MIR JIT", r_reason);
		}
		const int incr = decode_incr(opcode, p_code, ip, code_size);
		if (!(incr > 0) || ip + incr > code_size) {
			return cleanup_fail("truncated instruction at ip " + itos(ip), r_reason);
		}
		r_out.insns[r_out.insn_count].ip = ip;
		r_out.insns[r_out.insn_count].opcode = opcode;
		r_out.insns[r_out.insn_count].incr = incr;
		r_out.insn_count++;
		if (ip == 0) {
			add_leader(0);
		}
		const int toff = jump_target_offset(opcode);
		if (toff >= 0) {
			const int target = p_code[ip + toff];
			if (0 > target || target >= code_size) {
				return cleanup_fail("jump target out of range at ip " + itos(ip), r_reason);
			}
		}
		if (is_terminator(opcode)) {
			const int next = ip + incr;
			if (code_size > next) {
				add_leader(next);
			}
		}
		ip += incr;
	}

	// Jump, iterate end, and default-argument targets must land on
	// instruction boundaries; they become leaders.
	for (int i = 0; r_out.insn_count > i; i++) {
		const int toff = jump_target_offset(r_out.insns[i].opcode);
		if (toff >= 0) {
			const int target = p_code[r_out.insns[i].ip + toff];
			if (0 > find_insn(r_out.insns, r_out.insn_count, target)) {
				return cleanup_fail("jump target is not an instruction boundary at ip " + itos(r_out.insns[i].ip), r_reason);
			}
			add_leader(target);
		}
	}
	if (p_def_count > 0) {
		if (!p_def_ptr) {
			return cleanup_fail("missing default argument table", r_reason);
		}
		r_out.def_targets = (int *)memalloc(sizeof(int) * size_t(p_def_count));
		if (!r_out.def_targets) {
			return cleanup_fail("out of memory in prescan", r_reason);
		}
		for (int i = 0; p_def_count > i; i++) {
			const int target = p_def_ptr[i];
			if (0 > target || target >= code_size || 0 > find_insn(r_out.insns, r_out.insn_count, target)) {
				return cleanup_fail("default argument target is not an instruction boundary", r_reason);
			}
			add_leader(target);
			bool seen = false;
			for (int j = 0; r_out.def_target_count > j; j++) {
				if (r_out.def_targets[j] == target) {
					seen = true;
					break;
				}
			}
			if (!seen) {
				r_out.def_targets[r_out.def_target_count] = target;
				r_out.def_target_count++;
			}
		}
	}
	r_out.leaders = (int *)memalloc(sizeof(int) * size_t(code_size));
	if (!r_out.leaders) {
		return cleanup_fail("out of memory in prescan", r_reason);
	}
	for (int i = 0; code_size > i; i++) {
		if (leader_flags[i] != 0) {
			r_out.leaders[r_out.leader_count] = i;
			r_out.leader_count++;
		}
	}
	memfree(leader_flags);
	return true;
}

// Unique operator whose validated evaluator for (a_type, b_type) is
// p_evaluator, or false when there is none or more than one.
bool match_validated_evaluator(Variant::ValidatedOperatorEvaluator p_evaluator, Variant::Type p_a_type, Variant::Type p_b_type, int &r_op) {
	int found_op = -1;
	for (int i = 0; Variant::OP_MAX > i; i++) {
		if (Variant::get_validated_operator_evaluator(Variant::Operator(i), p_a_type, p_b_type) == p_evaluator) {
			if (found_op >= 0) {
				return false;
			}
			found_op = i;
		}
	}
	if (0 > found_op) {
		return false;
	}
	r_op = found_op;
	return true;
}

// Inline constant fold for OPCODE_OPERATOR_VALIDATED with both sources
// constant-typed. The validated pool stores only the evaluator pointer,
// so the operator is recovered by matching it against the validated
// evaluator table for the operands actual types; division and modulo
// are never folded (their validated forms lack a zero check). Returns
// false when folding is not provably safe, and the caller then emits
// the normal dispatch.
bool try_fold_operator(const Variant *p_constants, int p_constant_count, const Variant::ValidatedOperatorEvaluator *p_op_funcs, int p_op_count, const int *p_code, int p_ip, Variant &r_result) {
	const int a_word = p_code[p_ip + 1];
	const int b_word = p_code[p_ip + 2];
	const int op_idx = p_code[p_ip + 4];
	if (addr_type_of(a_word) != GDScriptFunction::ADDR_TYPE_CONSTANT || addr_type_of(b_word) != GDScriptFunction::ADDR_TYPE_CONSTANT) {
		return false;
	}
	if (!p_constants || !p_op_funcs) {
		return false;
	}
	const int a_idx = a_word & GDScriptFunction::ADDR_MASK;
	const int b_idx = b_word & GDScriptFunction::ADDR_MASK;
	if (0 > a_idx || a_idx >= p_constant_count || 0 > b_idx || b_idx >= p_constant_count) {
		return false;
	}
	if (0 > op_idx || op_idx >= p_op_count) {
		return false;
	}
	const Variant::ValidatedOperatorEvaluator evaluator = p_op_funcs[op_idx];
	if (!evaluator) {
		return false;
	}
	const Variant::Type a_type = p_constants[a_idx].get_type();
	const Variant::Type b_type = p_constants[b_idx].get_type();
	int found_op = -1;
	if (!match_validated_evaluator(evaluator, a_type, b_type, found_op)) {
		return false;
	}
	if (found_op == Variant::OP_DIVIDE || found_op == Variant::OP_MODULE) {
		return false;
	}
	const Variant::Type ret_type = Variant::get_operator_return_type(Variant::Operator(found_op), a_type, b_type);
	if (ret_type == Variant::NIL || ret_type >= Variant::VARIANT_MAX) {
		return false;
	}
	Variant result;
	VariantInternal::initialize(&result, ret_type);
	evaluator(&p_constants[a_idx], &p_constants[b_idx], &result);
	r_result = result;
	return true;
}

// Recover (operator, return type) for a validated evaluator without
// knowing the runtime operand types, for the numeric fast paths. Every
// (a_type, b_type) pair whose evaluator matches must agree on a single
// ADD/SUBTRACT/MULTIPLY returning INT or FLOAT, else ambiguous.
bool recover_fastpath_operator(Variant::ValidatedOperatorEvaluator p_evaluator, int &r_op, Variant::Type &r_ret) {
	int found_op = -1;
	Variant::Type found_ret = Variant::NIL;
	for (int a = 0; Variant::VARIANT_MAX > a; a++) {
		for (int b = 0; Variant::VARIANT_MAX > b; b++) {
			int op = -1;
			if (!match_validated_evaluator(p_evaluator, Variant::Type(a), Variant::Type(b), op)) {
				continue;
			}
			if (op != Variant::OP_ADD && op != Variant::OP_SUBTRACT && op != Variant::OP_MULTIPLY && op != Variant::OP_DIVIDE && op != Variant::OP_MODULE) {
				return false;
			}
			const Variant::Type ret = Variant::get_operator_return_type(Variant::Operator(op), Variant::Type(a), Variant::Type(b));
			if (ret != Variant::INT && ret != Variant::FLOAT) {
				return false;
			}
			if (op == Variant::OP_MODULE && ret == Variant::FLOAT) {
				return false;
			}
			if (found_op >= 0 && (found_op != op || found_ret != ret)) {
				return false;
			}
			found_op = op;
			found_ret = ret;
		}
	}
	if (0 > found_op) {
		return false;
	}
	r_op = found_op;
	r_ret = found_ret;
	return true;
}

// Recover a single comparison operator (LESS/LESS_EQUAL/GREATER/
// GREATER_EQUAL/EQUAL/NOT_EQUAL returning BOOL) for a validated
// evaluator, mirroring recover_fastpath_operator: every matching
// (a_type, b_type) pair must agree on the same operator and BOOL.
bool recover_compare_operator(Variant::ValidatedOperatorEvaluator p_evaluator, int &r_op, Variant::Type &r_ret) {
	int found_op = -1;
	Variant::Type found_ret = Variant::NIL;
	for (int a = 0; Variant::VARIANT_MAX > a; a++) {
		for (int b = 0; Variant::VARIANT_MAX > b; b++) {
			int op = -1;
			if (!match_validated_evaluator(p_evaluator, Variant::Type(a), Variant::Type(b), op)) {
				continue;
			}
			if (op != Variant::OP_LESS && op != Variant::OP_LESS_EQUAL && op != Variant::OP_GREATER && op != Variant::OP_GREATER_EQUAL && op != Variant::OP_EQUAL && op != Variant::OP_NOT_EQUAL) {
				return false;
			}
			const Variant::Type ret = Variant::get_operator_return_type(Variant::Operator(op), Variant::Type(a), Variant::Type(b));
			if (ret != Variant::BOOL) {
				return false;
			}
			if (found_op >= 0 && (found_op != op || found_ret != ret)) {
				return false;
			}
			found_op = op;
			found_ret = ret;
		}
	}
	if (0 > found_op) {
		return false;
	}
	r_op = found_op;
	r_ret = found_ret;
	return true;
}
// Variant layout probe for the numeric fast paths, computed once per
// thread: payload offsets via VariantInternal accessors and the single
// 4-byte offset where an INT probe reads Variant::INT and a FLOAT
// probe reads Variant::FLOAT (the 0x1122334455667788 payload cannot
// alias those small enums). Any disagreement disables fast paths.
struct FastProbe {
	bool ok = false;
	int type_off = -1;
	int int_data_off = -1;
	int float_data_off = -1;
};

FastProbe compute_fast_probe() {
	FastProbe probe;
	Variant int_probe;
	VariantInternal::initialize(&int_probe, Variant::INT);
	*VariantInternal::get_int(&int_probe) = int64_t(0x1122334455667788LL);
	Variant float_probe;
	VariantInternal::initialize(&float_probe, Variant::FLOAT);
	const uint64_t bits = uint64_t(0x1122334455667788ULL);
	double float_bits = 0.0;
	memcpy(&float_bits, &bits, sizeof(float_bits));
	*VariantInternal::get_float(&float_probe) = float_bits;
	if (int_probe.get_type() != Variant::INT || float_probe.get_type() != Variant::FLOAT) {
		return probe;
	}
	probe.int_data_off = int((const char *)VariantInternal::get_int(&int_probe) - (const char *)&int_probe);
	probe.float_data_off = int((const char *)VariantInternal::get_float(&float_probe) - (const char *)&float_probe);
	const int total = int(sizeof(Variant));
	if (0 > probe.int_data_off || probe.int_data_off >= total || 0 > probe.float_data_off || probe.float_data_off >= total) {
		return probe;
	}
	unsigned char int_bytes[sizeof(Variant)];
	unsigned char float_bytes[sizeof(Variant)];
	memcpy(int_bytes, &int_probe, size_t(total));
	memcpy(float_bytes, &float_probe, size_t(total));
	int candidates = 0;
	int candidate_off = -1;
	for (int off = 0; total - 4 >= off; off += 4) {
		int32_t int_word = 0;
		int32_t float_word = 0;
		memcpy(&int_word, int_bytes + off, sizeof(int_word));
		memcpy(&float_word, float_bytes + off, sizeof(float_word));
		if (int_word == int32_t(Variant::INT) && float_word == int32_t(Variant::FLOAT)) {
			candidates++;
			candidate_off = off;
		}
	}
	if (candidates != 1) {
		return probe;
	}
	// The type word must not overlap either payload word.
	const auto overlaps_data = [candidate_off](int p_data_off) {
		return candidate_off + 4 > p_data_off && p_data_off + 8 > candidate_off;
	};
	if (overlaps_data(probe.int_data_off) || overlaps_data(probe.float_data_off)) {
		return probe;
	}
	probe.type_off = candidate_off;
	probe.ok = true;
	return probe;
}

const FastProbe &fast_probe() {
	static thread_local FastProbe probe = compute_fast_probe();
	return probe;
}

struct StringProbe {
	bool ok = false;
	int ptr_off = -1;
};

StringProbe compute_string_probe() {
	StringProbe probe;
	const FastProbe &fp = fast_probe();
	if (!fp.ok) {
		return probe;
	}
	Variant v;
	VariantInternal::initialize(&v, Variant::STRING);
	*VariantInternal::get_string(&v) = String("MIRJIT_STRING_PROBE_123");
	const String *sv = VariantInternal::get_string(&v);
	const uintptr_t data_ptr = uintptr_t(sv->ptr());
	if (!data_ptr) {
		return probe;
	}
	int found_off = -1;
	int found_count = 0;
	for (int off = 0; off + int(sizeof(void *)) <= int(sizeof(Variant)); off += int(sizeof(void *))) {
		uintptr_t word = 0;
		memcpy(&word, (const char *)&v + off, sizeof(word));
		if (word == data_ptr) {
			found_off = off;
			found_count++;
		}
	}
	if (found_count == 1) {
		probe.ok = true;
		probe.ptr_off = found_off;
	}
	return probe;
}

const StringProbe &string_probe() {
	static thread_local StringProbe probe = compute_string_probe();
	return probe;
}

struct ArrayProbe {
	bool ok = false;
	int p_off = -1;
	int cow_off = -1;
	int size_back = -1;
};

ArrayProbe compute_array_probe() {
	ArrayProbe pr;
	const FastProbe &fp = fast_probe();
	if (!fp.ok) {
		return pr;
	}
	Array arr;
	arr.resize(8);
	for (int i = 0; 8 > i; i++) {
		arr[i] = Variant(int64_t(1000 + i));
	}
	arr.resize(5);
	Variant varr(arr);
	const char *base = (const char *)VariantInternal::get_array(&varr);
	const int arr_total = int(sizeof(Array));
	const int back_options[6] = { 8, 16, 24, 32, 40, 48 };
	int pairs = 0;
	int found_p = -1;
	int found_cow = -1;
	int found_back = -1;
	for (int poff = 0; arr_total - 8 >= poff; poff += 8) {
		uint64_t pv = 0;
		memcpy(&pv, base + poff, sizeof(pv));
		if (0x10000 >= pv) {
			continue;
		}
		const char *P = (const char *)(uintptr_t)pv;
		for (int coff = 0; 56 >= coff; coff += 8) {
			uint64_t dv = 0;
			memcpy(&dv, P + coff, sizeof(dv));
			if (0x10000 >= dv || (dv >> 48) != 0) {
				continue;
			}
			{
				const int64_t diff = int64_t(dv) - int64_t(uintptr_t(P));
				if (diff > (64ll << 20) || diff < -(64ll << 20)) {
					continue;
				}
			}
			const char *buf = (const char *)(uintptr_t)dv;
			int32_t et = 0;
			memcpy(&et, buf + fp.type_off, sizeof(et));
			if (et != int32_t(Variant::INT)) {
				continue;
			}
			int64_t ev = 0;
			memcpy(&ev, buf + fp.int_data_off, sizeof(ev));
			if (ev != 1000) {
				continue;
			}
			int64_t ev1 = 0;
			memcpy(&ev1, buf + fp.int_data_off + int(sizeof(Variant)), sizeof(ev1));
			if (ev1 != 1001) {
				continue;
			}
			for (int bi = 0; 6 > bi; bi++) {
				const int back = back_options[bi];
				uint64_t sz = 0;
				uint64_t cap = 0;
				memcpy(&sz, buf - back, sizeof(sz));
				memcpy(&cap, buf - back - 8, sizeof(cap));
				if (sz == 5 && cap == 8) {
					pairs++;
					found_p = poff;
					found_cow = coff;
					found_back = back;
				}
			}
		}
	}
	if (pairs == 1) {
		pr.ok = true;
		pr.p_off = found_p;
		pr.cow_off = found_cow;
		pr.size_back = found_back;
	}
	return pr;
}

const ArrayProbe &array_probe() {
	static thread_local ArrayProbe probe = compute_array_probe();
	return probe;
}
struct DictProbe {
	bool ok = false;
	int priv_off = -1;
	int map_off = -1;
	int capidx_off = -1;
	int size_off = -1;
	int key_off = 16;
	int val_off = 40;
};

// Runtime offset of CowData::_ptr inside Vector<T> (Vector has an empty
// VectorWriteProxy member before _cowdata on some layouts).
static int vector_data_ptr_offset() {
	static const int cached = []() {
		Vector<Variant> v;
		v.resize(1);
		v.write[0] = Variant(1);
		const void *data = v.ptr();
		if (!data) {
			return -1;
		}
		const char *base = (const char *)&v;
		for (int off = 0; off + int(sizeof(void *)) <= int(sizeof(Vector<Variant>)); off += int(sizeof(void *))) {
			const void *word = nullptr;
			memcpy(&word, base + off, sizeof(word));
			if (word == data) {
				return off;
			}
		}
		return -1;
	}();
	return cached;
}

static constexpr bool jit_tag_is_trivial(int p_tag) {
	switch (Variant::Type(p_tag)) {
		case Variant::NIL:
		case Variant::BOOL:
		case Variant::INT:
		case Variant::FLOAT:
		case Variant::VECTOR2:
		case Variant::VECTOR2I:
		case Variant::RECT2:
		case Variant::RECT2I:
		case Variant::VECTOR3:
		case Variant::VECTOR3I:
		case Variant::VECTOR4:
		case Variant::VECTOR4I:
		case Variant::PLANE:
		case Variant::QUATERNION:
		case Variant::COLOR:
		case Variant::RID:
			return true;
		default:
			return false;
	}
}

static constexpr int jit_tag_payload_words(int p_tag) {
	switch (Variant::Type(p_tag)) {
		case Variant::VECTOR3:
		case Variant::VECTOR3I:
		case Variant::VECTOR4:
		case Variant::VECTOR4I:
		case Variant::COLOR:
		case Variant::PLANE:
		case Variant::QUATERNION:
		case Variant::RECT2:
		case Variant::RECT2I:
			return 2;
		default:
			return 1;
	}
}

static constexpr uint64_t jit_trivial_tag_mask() {
	uint64_t m = 0;
	for (int t = 0; t < Variant::VARIANT_MAX; t++) {
		if (jit_tag_is_trivial(t)) {
			m |= uint64_t(1) << t;
		}
	}
	return m;
}

static bool dict_ptr_plausible(const void *p_p) {
	const uintptr_t v = uintptr_t(p_p);
	return v >= 0x10000 && 0x0000800000000000 > v;
}

static DictProbe compute_dict_probe() {
	DictProbe pr;
	const FastProbe &fp = fast_probe();
	if (!fp.ok) {
		return pr;
	}
	Dictionary dict;
	for (int i = 0; 8 > i; i++) {
		dict[int64_t(1000 + i)] = int64_t(2000 + i);
	}
	void *priv = *(void *const *)(&dict);
	if (!dict_ptr_plausible(priv)) {
		return pr;
	}
	// DictionaryPrivate layout: SafeRefCount (4 bytes + padding), read_only
	// pointer, then HashMap variant_map. Verify the single known offset and
	// its table shape (no candidate-offset dereferencing).
	const int map_off = int(sizeof(void *) == 8 ? 16 : 8);
	const uint32_t capidx = *(const uint32_t *)((const char *)priv + map_off + 32);
	const uint32_t sz = *(const uint32_t *)((const char *)priv + map_off + 36);
	if (sz != 8) {
		return pr;
	}
	const uint64_t packed_cap = gdjit_dict_capacity(capidx);
	const uint64_t cap64 = packed_cap & 0xffffffffULL;
	if (cap64 == 0 || cap64 > 4096 || cap64 < 8 || (packed_cap >> 32) == 0) {
		return pr;
	}
	void *elems = *(void *const *)((const char *)priv + map_off);
	void *hashes = *(void *const *)((const char *)priv + map_off + 8);
	if (!dict_ptr_plausible(elems) || !dict_ptr_plausible(hashes)) {
		return pr;
	}
	const int cap = int(cap64);
	int nonzero_hashes = 0;
	uint32_t seen_mask = 0;
	int matched = 0;
	for (int i = 0; cap > i; i++) {
		// Empty slots in _elements are uninitialized malloc memory; only
		// dereference element pointers for slots with a live hash.
		if (*(const uint32_t *)((const char *)hashes + int64_t(i) * 4) == 0) {
			continue;
		}
		nonzero_hashes++;
		void *elem = *(void *const *)((const char *)elems + int64_t(i) * 8);
		if (!dict_ptr_plausible(elem)) {
			return pr;
		}
		const char *key_v = (const char *)elem + 16;
		if (*(const int32_t *)(key_v + fp.type_off) != int(Variant::INT)) {
			return pr;
		}
		const int64_t kval = *(const int64_t *)(key_v + fp.int_data_off);
		if (1000 > kval || kval > 1007) {
			return pr;
		}
		const char *val_v = (const char *)elem + 16 + int(sizeof(Variant));
		if (*(const int32_t *)(val_v + fp.type_off) != int(Variant::INT)) {
			return pr;
		}
		if (*(const int64_t *)(val_v + fp.int_data_off) != kval + 1000) {
			return pr;
		}
		const uint32_t bit = uint32_t(1) << (kval - 1000);
		if (!(seen_mask & bit)) {
			seen_mask |= bit;
			matched++;
		}
	}
	if (nonzero_hashes == 8 && matched == 8) {
		pr.ok = true;
		pr.map_off = map_off;
		pr.capidx_off = map_off + 32;
		pr.size_off = map_off + 36;
		pr.key_off = 16;
		pr.val_off = 16 + int(sizeof(Variant));
	}
	return pr;
}

const DictProbe &dict_probe() {
	static thread_local DictProbe probe = compute_dict_probe();
	return probe;
}
// Counted-loop register promotion (range/int loops only). A promoted
// loop keeps counter/iterator/accumulator payloads in MIR registers
// for the body and syncs them back to the Variant stack slots at
// every exit edge (loop end, break, helper fallback, deopt). All
// other emission is unchanged.
struct PromotedLoopInfo {
	int loop_id = -1;
	int begin_ip = -1;
	int iterate_ip = -1;
	int end_ip = -1;
	int counter_slot = -1;
	int iter_slot = -1;
	int to_slot = -1;
	int step_slot = -1;
	int cont_slot = -1;
	int from_slot = -1;
	bool is_range = false;
	bool is_while = false;
	bool bound_is_const = false;
	int64_t bound_const = 0;
	int incr_ip = -1;
	// (slot, type) with type 1 = INT, 2 = FLOAT.
	Vector<Pair<int, int>> accumulators;
	HashMap<int, Vector<uint8_t>> insn_types;
	HashMap<int, Vector<uint8_t>> insn_safe;
};

struct ContainerCache {
	MIR_reg_t valid_reg = 0;
	MIR_reg_t kind_reg = 0; // 1 = ARRAY, 2 = DICTIONARY
	MIR_reg_t a_reg = 0; // array: elements data; dict: _elements
	MIR_reg_t b_reg = 0; // array: size; dict: _hashes
	MIR_reg_t c_reg = 0; // dict: capacity
	MIR_reg_t d_reg = 0; // dict: fastmod magic
	MIR_reg_t set_guard_reg = 0; // array: 1 when untyped/writable set can bypass try_set
	bool has_set = false;
	HashMap<int, MIR_reg_t> key_slot_regs; // constant key word -> cached dictionary slot (-1 invalid)
};

struct PromotedState {
	MIR_reg_t flag_reg = 0;
	MIR_reg_t stack_reg = 0;
	MIR_reg_t counter_reg = 0;
	MIR_reg_t iter_reg = 0;
	MIR_reg_t to_reg = 0;
	MIR_reg_t step_reg = 0;
	MIR_reg_t cont_reg = 0;
	HashMap<int, MIR_reg_t> slot_regs;
	HashMap<int, MIR_reg_t> vec_regs[12];
	HashMap<int, uint16_t> vec_dirty;
	bool active = false;
	const PromotedLoopInfo *active_loop = nullptr;
};

static void promo_mark_dirty(PromotedState *p_pr, int p_slot, int p_comp) {
	if (!p_pr || p_comp < 0 || p_comp >= 16) {
		return;
	}
	uint16_t *m = p_pr->vec_dirty.getptr(p_slot);
	const uint16_t bit = uint16_t(1u << p_comp);
	if (m) {
		*m |= bit;
	} else {
		p_pr->vec_dirty.insert(p_slot, bit);
	}
}

static bool promo_component_dirty(PromotedState *p_pr, int p_slot, int p_comp) {
	if (!p_pr || p_comp < 0 || p_comp >= 16) {
		return true;
	}
	const uint16_t *m = p_pr->vec_dirty.getptr(p_slot);
	return m && (*m & uint16_t(1u << p_comp));
}

// Slot type codes: 1 = INT, 2 = FLOAT, 3 = VECTOR2, 4 = VECTOR3,
// 5 = VECTOR4, 6 = COLOR. Struct slots keep their components in
// scalar MIR registers and materialize the Variant on escapes.
static int slot_type_from_variant(Variant::Type p_type) {
	switch (p_type) {
		case Variant::INT:
			return 1;
		case Variant::FLOAT:
			return 2;
		case Variant::VECTOR2:
			return 3;
		case Variant::VECTOR3:
			return 4;
		case Variant::VECTOR4:
			return 5;
		case Variant::COLOR:
			return 6;
		case Variant::VECTOR2I:
			return 7;
		case Variant::VECTOR3I:
			return 8;
		case Variant::VECTOR4I:
			return 9;
		case Variant::RECT2:
			return 10;
		case Variant::RECT2I:
			return 11;
		case Variant::AABB:
			return 12;
		case Variant::PLANE:
			return 13;
		case Variant::QUATERNION:
			return 14;
		case Variant::TRANSFORM2D:
			return 15;
		case Variant::BASIS:
			return 16;
		case Variant::TRANSFORM3D:
			return 17;
		default:
			return 0;
	}
}

static Variant::Type slot_type_to_variant(int p_type) {
	switch (p_type) {
		case 1:
			return Variant::INT;
		case 2:
			return Variant::FLOAT;
		case 3:
			return Variant::VECTOR2;
		case 4:
			return Variant::VECTOR3;
		case 5:
			return Variant::VECTOR4;
		case 6:
			return Variant::COLOR;
		case 7:
			return Variant::VECTOR2I;
		case 8:
			return Variant::VECTOR3I;
		case 9:
			return Variant::VECTOR4I;
		case 10:
			return Variant::RECT2;
		case 11:
			return Variant::RECT2I;
		case 12:
			return Variant::AABB;
		case 13:
			return Variant::PLANE;
		case 14:
			return Variant::QUATERNION;
		case 15:
			return Variant::TRANSFORM2D;
		case 16:
			return Variant::BASIS;
		case 17:
			return Variant::TRANSFORM3D;
		default:
			return Variant::NIL;
	}
}

static bool slot_type_is_struct(int p_type) {
	return p_type >= 3 && p_type <= 17;
}

static bool slot_type_is_pointer_struct(int p_type) {
	return p_type == 12 || p_type == 15 || p_type == 16 || p_type == 17;
}

// Temporary-slot type codes: 1 = INT, 2 = FLOAT, 3..17 = structs,
// 100 = BOOL. Kept separate from slot_type_from_variant so BOOL is not
// mistaken for a promotable local type by the loop dataflow.
static constexpr int TEMP_BOOL_TYPE = 100;
static int temp_type_from_variant(Variant::Type p_type) {
	return p_type == Variant::BOOL ? TEMP_BOOL_TYPE : slot_type_from_variant(p_type);
}

static int slot_type_component_count(int p_type) {
	switch (p_type) {
		case 3:
		case 7:
			return 2;
		case 4:
		case 8:
			return 3;
		case 5:
		case 6:
		case 9:
		case 10:
		case 11:
		case 13:
		case 14:
			return 4;
		case 12:
		case 15:
			return 6;
		case 16:
			return 9;
		case 17:
			return 12;
		default:
			return 0;
	}
}

static bool slot_type_component_f32(int p_type) {
	if (p_type == 6 || p_type == 10 || p_type == 12 || p_type == 13 || p_type == 14 || p_type == 15 || p_type == 16 || p_type == 17) {
		return true;
	}
	return sizeof(real_t) == 4;
}

static bool slot_type_component_int(int p_type) {
	return p_type == 7 || p_type == 8 || p_type == 9 || p_type == 11;
}

static int slot_type_component_size(int p_type) {
	return slot_type_component_int(p_type) || slot_type_component_f32(p_type) ? 4 : 8;
}

static MIR_type_t slot_type_component_reg_type(int p_type) {
	if (slot_type_component_int(p_type)) {
		return MIR_T_I64;
	}
	return slot_type_component_f32(p_type) ? MIR_T_F : MIR_T_D;
}

static void jit_emit_component_load(MIR_context_t ctx, MIR_item_t func, MIR_reg_t p_dst, MIR_reg_t p_base, int64_t p_off, int p_ty, MIR_alias_t p_alias = 0) {
	if (slot_type_component_int(p_ty)) {
		MIR_append_insn(ctx, func, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_alias_mem_op(ctx, MIR_T_I32, p_off, p_base, 0, MIR_scale_t(1), p_alias, 0)));
		MIR_append_insn(ctx, func, MIR_new_insn(ctx, MIR_EXT32, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_dst)));
	} else if (slot_type_component_f32(p_ty)) {
		MIR_append_insn(ctx, func, MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_alias_mem_op(ctx, MIR_T_F, p_off, p_base, 0, MIR_scale_t(1), p_alias, 0)));
	} else {
		MIR_append_insn(ctx, func, MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_alias_mem_op(ctx, MIR_T_D, p_off, p_base, 0, MIR_scale_t(1), p_alias, 0)));
	}
}

static void jit_emit_component_store(MIR_context_t ctx, MIR_item_t func, MIR_reg_t p_base, int64_t p_off, MIR_reg_t p_src, int p_ty, MIR_alias_t p_alias = 0) {
	if (slot_type_component_int(p_ty)) {
		MIR_append_insn(ctx, func, MIR_new_insn(ctx, MIR_MOV, MIR_new_alias_mem_op(ctx, MIR_T_I32, p_off, p_base, 0, MIR_scale_t(1), p_alias, 0), MIR_new_reg_op(ctx, p_src)));
	} else if (slot_type_component_f32(p_ty)) {
		MIR_append_insn(ctx, func, MIR_new_insn(ctx, MIR_FMOV, MIR_new_alias_mem_op(ctx, MIR_T_F, p_off, p_base, 0, MIR_scale_t(1), p_alias, 0), MIR_new_reg_op(ctx, p_src)));
	} else {
		MIR_append_insn(ctx, func, MIR_new_insn(ctx, MIR_DMOV, MIR_new_alias_mem_op(ctx, MIR_T_D, p_off, p_base, 0, MIR_scale_t(1), p_alias, 0), MIR_new_reg_op(ctx, p_src)));
	}
}

static HashMap<int, MIR_reg_t> *promo_vec_reg_map(PromotedState *p_state, int p_comp) {
	if (p_comp < 0) {
		p_comp = 0;
	} else if (p_comp >= 12) {
		p_comp = 11;
	}
	return &p_state->vec_regs[p_comp];
}

bool promo_is_call_op(int p_op) {
	switch (p_op) {
		case GDScriptFunction::OPCODE_CALL:
		case GDScriptFunction::OPCODE_CALL_RETURN:
		case GDScriptFunction::OPCODE_CALL_ASYNC:
		case GDScriptFunction::OPCODE_CALL_SELF_BASE:
		case GDScriptFunction::OPCODE_CALL_METHOD_BIND:
		case GDScriptFunction::OPCODE_CALL_METHOD_BIND_RET:
		case GDScriptFunction::OPCODE_CALL_BUILTIN_STATIC:
		case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC:
		case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC_VALIDATED_RETURN:
		case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC_VALIDATED_NO_RETURN:
		case GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_RETURN:
		case GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN:
		case GDScriptFunction::OPCODE_CALL_UTILITY:
		case GDScriptFunction::OPCODE_CALL_UTILITY_VALIDATED:
		case GDScriptFunction::OPCODE_CALL_GDSCRIPT_UTILITY:
		case GDScriptFunction::OPCODE_CALL_BUILTIN_TYPE_VALIDATED:
			return true;
		default:
			return false;
	}
}

// Slot-type dataflow (0 = unknown, 1 = INT, 2 = FLOAT) plus counted
// loop detection. Runs per body at emission start; results are
// stored in BodyEmit::promo_loops keyed by BEGIN ip. Conservative:
// unknown writes flush every slot's type, loop regions containing
// returns/calls/nesting are rejected, and accumulator slots must be
// referenced only by recoverable fastpath-validated operators with
// the dataflow type at the BEGIN matching the recovered type.
} // namespace

static int feedback_dominant(GDScriptMIRJIT::Entry *p_entry, int p_ip) {
	if (!p_entry || !p_entry->feedback || 0 > p_ip || p_ip >= p_entry->feedback_size) {
		return -1;
	}
	const GDScriptMIRJIT::SiteFeedback &fb = p_entry->feedback[p_ip];
	const uint64_t total = fb.total.load(std::memory_order_relaxed);
	if (1000 > total) {
		return -1;
	}
	const uint64_t top1 = fb.top1_count.load(std::memory_order_relaxed);
	if (total * 9 > top1 * 10) {
		return -1;
	}
	return fb.top1_type.load(std::memory_order_relaxed);
}
static int dominant_return_type(GDScriptMIRJIT::Entry *p_entry, const LiftPrescan &p_pre) {
	if (!p_entry || !p_entry->feedback) {
		return -1;
	}
	int result = -1;
	for (int i = 0; p_pre.insn_count > i; i++) {
		const LiftInsn &insn = p_pre.insns[i];
		if (insn.opcode != GDScriptFunction::OPCODE_RETURN && insn.opcode != GDScriptFunction::OPCODE_RETURN_TYPED_BUILTIN) {
			continue;
		}
		const int dom = feedback_dominant(p_entry, insn.ip);
		if (slot_type_from_variant(Variant::Type(dom)) != 0) {
			if (result == -1) {
				result = dom;
			} else if (result != dom) {
				return -1;
			}
		}
	}
	return result;
}
void GDScriptMIRJIT::analyze_promoted_loops(GDScriptFunction *p_fn, const int *p_code, const void *p_pre_v, void *p_out, HashMap<int, int> *p_typed_out) {
	const LiftPrescan &p_pre = *reinterpret_cast<const LiftPrescan *>(p_pre_v);
	HashMap<int, PromotedLoopInfo> &r_out = *reinterpret_cast<HashMap<int, PromotedLoopInfo> *>(p_out);
	r_out.clear();
	if (!p_fn || !p_code || !fast_probe().ok || !(p_fn->_stack_size > 0) || !(p_pre.insn_count > 0)) {
		return;
	}
	const int n = p_pre.insn_count;
	const int stack_size = p_fn->_stack_size;
	const auto slot_of = [](int p_word) {
		return p_word & GDScriptFunction::ADDR_MASK;
	};
	const auto is_stack_word = [slot_of, stack_size](int p_word) {
		const int s = slot_of(p_word);
		return addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK && s >= 0 && stack_size > s;
	};
	const auto construct_result_type = [p_fn, p_code](int p_ip, int p_op, int p_ccnt) {
		if (p_ccnt < 2) {
			return 0;
		}
		if (p_op == GDScriptFunction::OPCODE_CONSTRUCT) {
			const int tw = p_code[p_ip + 3 + p_ccnt];
			return slot_type_from_variant(Variant::Type(tw));
		}
		if (p_op == GDScriptFunction::OPCODE_CONSTRUCT_VALIDATED && p_fn->_constructors_ptr) {
			const int cidx = p_code[p_ip + 3 + p_ccnt];
			if (cidx >= 0 && p_fn->_constructors_count > cidx) {
				const Variant::Type opts[] = { Variant::INT, Variant::FLOAT, Variant::VECTOR2, Variant::VECTOR3, Variant::VECTOR4, Variant::COLOR,
					Variant::VECTOR2I, Variant::VECTOR3I, Variant::VECTOR4I, Variant::RECT2, Variant::RECT2I, Variant::AABB,
					Variant::PLANE, Variant::QUATERNION, Variant::TRANSFORM2D, Variant::BASIS, Variant::TRANSFORM3D };
				for (int oi = 0; oi < int(sizeof(opts) / sizeof(opts[0])); oi++) {
					for (int ci = Variant::get_constructor_count(opts[oi]); ci > 0; ci--) {
						if (Variant::get_validated_constructor(opts[oi], ci - 1) == p_fn->_constructors_ptr[cidx]) {
							return slot_type_from_variant(opts[oi]);
						}
					}
				}
			}
		}
		return 0;
	};
	// Predecessors: jump/iterate targets, fallthrough (except
	// unconditional exit edges), and default-argument targets.
	Vector<Vector<int>> preds;
	preds.resize(n);
	for (int i = 0; n > i; i++) {
		const LiftInsn &insn = p_pre.insns[i];
		const int op = insn.opcode;
		if (!is_return_op(op) && op != GDScriptFunction::OPCODE_JUMP && op != GDScriptFunction::OPCODE_END && op != GDScriptFunction::OPCODE_JUMP_TO_DEF_ARGUMENT && n > i + 1) {
			preds.write[i + 1].push_back(i);
		}
		const int toff = jump_target_offset(op);
		if (toff >= 0) {
			const int ti = find_insn(p_pre.insns, n, p_code[insn.ip + toff]);
			if (ti >= 0) {
				preds.write[ti].push_back(i);
			}
		}
		if (op == GDScriptFunction::OPCODE_JUMP_TO_DEF_ARGUMENT) {
			for (int d = 0; p_pre.def_target_count > d; d++) {
				const int ti = find_insn(p_pre.insns, n, p_pre.def_targets[d]);
				if (ti >= 0) {
					preds.write[ti].push_back(i);
				}
			}
		}
	}
	Vector<uint8_t> in_states;
	Vector<uint8_t> out_states;
	in_states.resize(size_t(n) * size_t(stack_size));
	out_states.resize(size_t(n) * size_t(stack_size));
	for (int i = 0; in_states.size() > i; i++) {
		in_states.write[i] = 0;
		out_states.write[i] = 0;
	}
	Vector<uint8_t> cur;
	Vector<uint8_t> meet;
	Vector<uint8_t> reachable;
	Vector<uint8_t> safe_in_states;
	Vector<uint8_t> safe_out_states;
	Vector<uint8_t> safe_cur;
	Vector<uint8_t> safe_meet;
	cur.resize(stack_size);
	meet.resize(stack_size);
	reachable.resize(n);
	safe_in_states.resize(size_t(n) * size_t(stack_size));
	safe_out_states.resize(size_t(n) * size_t(stack_size));
	safe_cur.resize(stack_size);
	safe_meet.resize(stack_size);
	for (int s = 0; stack_size > s; s++) {
		cur.write[s] = 0;
		meet.write[s] = 0;
		safe_cur.write[s] = 0;
		safe_meet.write[s] = 0;
	}
	for (int i = 0; n > i; i++) {
		reachable.write[i] = 0;
	}
	for (int s = 0; safe_in_states.size() > s; s++) {
		safe_in_states.write[s] = 0;
		safe_out_states.write[s] = 0;
	}
	for (int round = 0; n + 2 > round; round++) {
		bool changed = false;
		for (int i = 0; n > i; i++) {
			const LiftInsn &insn = p_pre.insns[i];
			const int op = insn.opcode;
			const int ip = insn.ip;
			const bool entry_edge = i == 0 || preds[i].is_empty();
			if (!entry_edge) {
				bool any_reachable = false;
				for (int pi = 0; preds[i].size() > pi; pi++) {
					if (reachable[preds[i][pi]]) {
						any_reachable = true;
						break;
					}
				}
				if (!any_reachable) {
					continue;
				}
			}
			if (!reachable[i]) {
				reachable.write[i] = 1;
				changed = true;
			}
			if (entry_edge) {
				for (int s = 0; stack_size > s; s++) {
					meet.write[s] = 0;
					safe_meet.write[s] = (s >= p_fn->_temp_base && stack_size > s) ? 1 : 0;
				}
			} else {
				bool meet_set = false;
				for (int pi = 0; preds[i].size() > pi; pi++) {
					const int pred = preds[i][pi];
					if (!reachable[pred]) {
						continue;
					}
					if (!meet_set) {
						for (int s = 0; stack_size > s; s++) {
							meet.write[s] = out_states[pred * stack_size + s];
							safe_meet.write[s] = safe_out_states[pred * stack_size + s];
						}
						meet_set = true;
					} else {
						for (int s = 0; stack_size > s; s++) {
							if (out_states[pred * stack_size + s] != meet[s]) {
								meet.write[s] = 0;
							}
							if (safe_out_states[pred * stack_size + s] != safe_meet[s]) {
								safe_meet.write[s] = 0;
							}
						}
					}
				}
				if (!meet_set) {
					continue;
				}
			}
			for (int s = 0; stack_size > s; s++) {
				if (in_states[i * stack_size + s] != meet[s]) {
					changed = true;
					in_states.write[i * stack_size + s] = meet[s];
				}
				if (safe_in_states[i * stack_size + s] != safe_meet[s]) {
					changed = true;
					safe_in_states.write[i * stack_size + s] = safe_meet[s];
				}
				cur.write[s] = meet[s];
				safe_cur.write[s] = safe_meet[s];
			}
			const auto word_type = [&cur, p_fn, stack_size](int p_word) {
				const int at = addr_type_of(p_word);
				if (at == GDScriptFunction::ADDR_TYPE_STACK) {
					const int s = p_word & GDScriptFunction::ADDR_MASK;
					return (s >= 0 && stack_size > s) ? int(cur[s]) : 0;
				}
				if (at == GDScriptFunction::ADDR_TYPE_CONSTANT && p_fn->_constants_ptr) {
					const int ci = p_word & GDScriptFunction::ADDR_MASK;
					if (ci >= 0 && p_fn->_constant_count > ci) {
						return slot_type_from_variant(p_fn->_constants_ptr[ci].get_type());
					}
				}
				return 0;
			};
			const auto set_dst = [&cur, &safe_cur, stack_size](int p_word, int p_type) {
				if (addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK) {
					const int s = p_word & GDScriptFunction::ADDR_MASK;
					if (s >= 0 && stack_size > s) {
						cur.write[s] = uint8_t(p_type);
						safe_cur.write[s] = (p_type == 1 || p_type == 2 || p_type == 3 || p_type == 4) ? 1 : 0;
					}
				}
			};
			const auto set_dst_safe = [&safe_cur, stack_size](int p_word) {
				if (addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK) {
					const int s = p_word & GDScriptFunction::ADDR_MASK;
					if (s >= 0 && stack_size > s) {
						safe_cur.write[s] = 1;
					}
				}
			};
			const auto clear_operand_slots = [&cur, &safe_cur, &p_code, stack_size](int p_ip, int p_count) {
				if (p_count < 0) {
					return;
				}
				for (int k = 2; 1 + p_count >= k; k++) {
					const int w = p_code[p_ip + k];
					if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
						const int s = w & GDScriptFunction::ADDR_MASK;
						if (s >= 0 && stack_size > s) {
							cur.write[s] = 0;
							safe_cur.write[s] = 0;
						}
					}
				}
			};
			if (op == GDScriptFunction::OPCODE_ASSIGN) {
				set_dst(p_code[ip + 1], word_type(p_code[ip + 2]));
			} else if (op == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN) {
				const int wt = p_code[ip + 3];
				set_dst(p_code[ip + 1], slot_type_from_variant(Variant::Type(wt)));
			} else if (op == GDScriptFunction::OPCODE_ASSIGN_NULL || op == GDScriptFunction::OPCODE_ASSIGN_TRUE || op == GDScriptFunction::OPCODE_ASSIGN_FALSE) {
				set_dst(p_code[ip + 1], 0);
				set_dst_safe(p_code[ip + 1]);
			} else if (op == GDScriptFunction::OPCODE_ASSIGN_TYPED_ARRAY || op == GDScriptFunction::OPCODE_ASSIGN_TYPED_DICTIONARY || op == GDScriptFunction::OPCODE_ASSIGN_TYPED_NATIVE || op == GDScriptFunction::OPCODE_ASSIGN_TYPED_SCRIPT) {
				set_dst(p_code[ip + 1], 0);
			} else if (op == GDScriptFunction::OPCODE_OPERATOR_VALIDATED) {
				int dtype = 0;
				const int oi = p_code[ip + 4];
				if (p_fn->_operator_funcs_ptr && oi >= 0 && p_fn->_operator_funcs_count > oi) {
					int rop = -1;
					Variant::Type rret = Variant::NIL;
					if (recover_fastpath_operator(p_fn->_operator_funcs_ptr[oi], rop, rret)) {
						dtype = rret == Variant::INT ? 1 : 2;
					} else {
						const Variant::Operator vops[4] = { Variant::OP_ADD, Variant::OP_SUBTRACT, Variant::OP_MULTIPLY, Variant::OP_DIVIDE };
						const Variant::Type vts[] = { Variant::VECTOR2, Variant::VECTOR3, Variant::VECTOR4, Variant::COLOR,
							Variant::VECTOR2I, Variant::VECTOR3I, Variant::VECTOR4I, Variant::RECT2, Variant::RECT2I, Variant::AABB,
							Variant::PLANE, Variant::QUATERNION, Variant::TRANSFORM2D, Variant::BASIS, Variant::TRANSFORM3D };
						for (int vi = 0; 4 > vi; vi++) {
							for (int ti2 = 0; ti2 < int(sizeof(vts) / sizeof(vts[0])); ti2++) {
								const Variant::Type vt = vts[ti2];
								const Variant::Type pair_a[5] = { vt, vt, Variant::FLOAT, vt, Variant::INT };
								const Variant::Type pair_b[5] = { vt, Variant::FLOAT, vt, Variant::INT, vt };
								for (int pvi = 0; 5 > pvi; pvi++) {
									if (Variant::get_validated_operator_evaluator(vops[vi], pair_a[pvi], pair_b[pvi]) == p_fn->_operator_funcs_ptr[oi]) {
										const Variant::Type rr = Variant::get_operator_return_type(Variant::Operator(vops[vi]), pair_a[pvi], pair_b[pvi]);
										const int sr = slot_type_from_variant(rr);
										if (sr >= 3) {
											dtype = sr;
										}
									}
								}
							}
						}
					}
				}
				set_dst(p_code[ip + 3], dtype);
			} else if (op == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE) {
				set_dst(p_code[ip + 1], 1);
				set_dst(p_code[ip + 5], 1);
			} else if (op == GDScriptFunction::OPCODE_ITERATE_RANGE) {
				set_dst(p_code[ip + 4], 1);
			} else if (op == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT) {
				set_dst(p_code[ip + 1], 1);
				set_dst(p_code[ip + 3], 1);
			} else if (op == GDScriptFunction::OPCODE_ITERATE_INT) {
				set_dst(p_code[ip + 1], 1);
				set_dst(p_code[ip + 3], 1);
			} else if (op == GDScriptFunction::OPCODE_TYPE_ADJUST_INT) {
				set_dst(p_code[ip + 1], 1);
			} else if (op == GDScriptFunction::OPCODE_TYPE_ADJUST_FLOAT) {
				set_dst(p_code[ip + 1], 2);
			} else if (op == GDScriptFunction::OPCODE_OPERATOR) {
				const int opw = p_code[ip + 4];
				if (opw == Variant::OP_NEGATE) {
					set_dst(p_code[ip + 3], word_type(p_code[ip + 1]) == 1 ? 1 : 0);
				} else if (opw == Variant::OP_EQUAL || opw == Variant::OP_NOT_EQUAL || opw == Variant::OP_LESS || opw == Variant::OP_LESS_EQUAL || opw == Variant::OP_GREATER || opw == Variant::OP_GREATER_EQUAL) {
					set_dst(p_code[ip + 3], 0);
					set_dst_safe(p_code[ip + 3]);
				} else if (opw == Variant::OP_ADD || opw == Variant::OP_SUBTRACT || opw == Variant::OP_MULTIPLY || opw == Variant::OP_DIVIDE) {
					const int ta = word_type(p_code[ip + 1]);
					const int tb = word_type(p_code[ip + 2]);
					int dt = 0;
					if (ta == 1 && tb == 1) {
						dt = 1;
					} else if (ta == 2 && tb == 2) {
						dt = 2;
					} else if ((ta == 1 || ta == 2) && (tb == 1 || tb == 2)) {
						dt = 2;
					} else if (ta == tb && ta >= 3 && ta <= 5) {
						dt = ta;
					} else if (opw == Variant::OP_MULTIPLY || opw == Variant::OP_DIVIDE) {
						if (ta >= 3 && ta <= 5 && (tb == 1 || tb == 2)) {
							dt = ta;
						} else if (tb >= 3 && tb <= 5 && (ta == 1 || ta == 2)) {
							dt = opw == Variant::OP_MULTIPLY ? tb : 0;
						}
					}
					set_dst(p_code[ip + 3], dt);
				} else if (opw == Variant::OP_MODULE) {
					const int ta = word_type(p_code[ip + 1]);
					const int tb = word_type(p_code[ip + 2]);
					set_dst(p_code[ip + 3], ta == 1 && tb == 1 ? 1 : 0);
				} else if (opw == Variant::OP_BIT_AND || opw == Variant::OP_BIT_OR || opw == Variant::OP_BIT_XOR || opw == Variant::OP_SHIFT_LEFT || opw == Variant::OP_SHIFT_RIGHT) {
					const int ta = word_type(p_code[ip + 1]);
					const int tb = word_type(p_code[ip + 2]);
					set_dst(p_code[ip + 3], ta == 1 && tb == 1 ? 1 : 0);
				} else {
					clear_operand_slots(ip, 3);
				}
			} else if (op == GDScriptFunction::OPCODE_GET_NAMED || op == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED) {
				const int base_w = p_code[ip + 1];
				const int dst_w = p_code[ip + 2];
				const int aux = p_code[ip + 3];
				int base_type = 0;
				if (addr_type_of(base_w) == GDScriptFunction::ADDR_TYPE_STACK) {
					const int bs = slot_of(base_w);
					if (bs >= 0 && stack_size > bs) {
						base_type = int(cur[bs]);
					}
				} else if (addr_type_of(base_w) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
					base_type = word_type(base_w);
				}
				const bool validated = op == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED;
				const void *aux_ptr = nullptr;
				if (validated) {
					if (p_fn->_getters_ptr && aux >= 0 && p_fn->_getters_count > aux) {
						aux_ptr = (const void *)p_fn->_getters_ptr[aux];
					}
				} else if (p_fn->_global_names_ptr && aux >= 0 && p_fn->_global_names_count > aux) {
					aux_ptr = (const void *)&p_fn->_global_names_ptr[aux];
				}
				const InlineMemberSpec *im = inline_member_spec_for(true, validated, aux_ptr);
				const int dst_type = (im && base_type == slot_type_from_variant(im->type)) ? (slot_type_component_int(base_type) ? 1 : 2) : 0;
				set_dst(dst_w, dst_type);
			} else if (op == GDScriptFunction::OPCODE_SET_NAMED || op == GDScriptFunction::OPCODE_SET_NAMED_VALIDATED) {
				// Field stores mutate the struct in place; slot type flow is unchanged.
			} else if (op == GDScriptFunction::OPCODE_CONSTRUCT || op == GDScriptFunction::OPCODE_CONSTRUCT_VALIDATED) {
				const int ccnt = p_code[ip + 1];
				const int ctype = (ccnt >= 2 && insn.incr > 3 + ccnt) ? construct_result_type(ip, op, ccnt) : 0;
				if (ctype > 0) {
					set_dst(p_code[ip + 1 + ccnt], ctype);
				} else {
					for (int s = 0; stack_size > s; s++) {
						cur.write[s] = 0;
						safe_cur.write[s] = 0;
					}
				}
			} else if (promo_is_call_op(op)) {
				const int call_count = p_code[ip + 1];
				clear_operand_slots(ip, call_count);
				if ((op == GDScriptFunction::OPCODE_CALL_UTILITY_VALIDATED || op == GDScriptFunction::OPCODE_CALL_UTILITY) && call_count >= 1) {
					int ret_type = 0;
					const int u_argc = call_count - 1;
					if (u_argc >= 0 && 5 >= u_argc) {
						const UtilityFastSpec *uspec = nullptr;
						if (op == GDScriptFunction::OPCODE_CALL_UTILITY_VALIDATED && p_fn->_utilities_ptr) {
							const int u_id = p_code[ip + 3 + call_count];
							if (u_id >= 0 && p_fn->_utilities_count > u_id && p_fn->_utilities_ptr[u_id]) {
								uspec = find_utility_spec_by_validated(p_fn->_utilities_ptr[u_id]);
							}
						} else if (op == GDScriptFunction::OPCODE_CALL_UTILITY && p_fn->_global_names_ptr) {
							const int u_id = p_code[ip + 3 + call_count];
							if (u_id >= 0 && u_id < p_fn->_global_names_count) {
								uspec = find_utility_spec_by_name(p_fn->_global_names_ptr[u_id]);
							}
						}
						if (uspec && uspec->argc == u_argc) {
							ret_type = utility_fast_ret_type(uspec);
						}
					}
					if (ret_type > 0) {
						set_dst(p_code[ip + 1 + call_count], ret_type);
					}
				}
			} else if (op == GDScriptFunction::OPCODE_LINE || op == GDScriptFunction::OPCODE_JUMP || op == GDScriptFunction::OPCODE_JUMP_IF || op == GDScriptFunction::OPCODE_JUMP_IF_NOT || op == GDScriptFunction::OPCODE_JUMP_IF_SHARED || op == GDScriptFunction::OPCODE_END) {
				// No writes; types flow through unchanged.
			} else {
				for (int s = 0; stack_size > s; s++) {
					cur.write[s] = 0;
					safe_cur.write[s] = 0;
				}
			}
			for (int s = 0; stack_size > s; s++) {
				if (out_states[i * stack_size + s] != cur[s]) {
					changed = true;
					out_states.write[i * stack_size + s] = cur[s];
				}
				if (safe_out_states[i * stack_size + s] != safe_cur[s]) {
					changed = true;
					safe_out_states.write[i * stack_size + s] = safe_cur[s];
				}
			}
		}
		if (!changed) {
			break;
		}
	}
	const auto insn_refs_slot = [&p_pre, p_code](int p_idx, int p_slot) {
		const LiftInsn &insn = p_pre.insns[p_idx];
		const int op = insn.opcode;
		const int ip = insn.ip;
		const auto hit = [&](int p_off) {
			if (p_off <= 0 || p_off >= insn.incr) {
				return false;
			}
			const int w = p_code[ip + p_off];
			return addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK && (w & GDScriptFunction::ADDR_MASK) == p_slot;
		};
		if (is_jump_if_op(op)) {
			return hit(1);
		}
		const int toff = jump_target_offset(op);
		if (toff > 0 && (is_iterate(op) || is_iterate_begin(op))) {
			for (int k = 1; toff > k; k++) {
				if (hit(k)) {
					return true;
				}
			}
			return false;
		}
		switch (GDScriptFunction::Opcode(op)) {
			case GDScriptFunction::OPCODE_JUMP:
			case GDScriptFunction::OPCODE_LINE:
			case GDScriptFunction::OPCODE_JUMP_TO_DEF_ARGUMENT:
			case GDScriptFunction::OPCODE_END:
			case GDScriptFunction::OPCODE_BREAKPOINT:
				return false;
			case GDScriptFunction::OPCODE_OPERATOR:
			case GDScriptFunction::OPCODE_OPERATOR_VALIDATED:
				return hit(1) || hit(2) || hit(3);
			case GDScriptFunction::OPCODE_TYPE_TEST_BUILTIN:
			case GDScriptFunction::OPCODE_TYPE_TEST_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_TEST_DICTIONARY:
			case GDScriptFunction::OPCODE_TYPE_TEST_NATIVE:
			case GDScriptFunction::OPCODE_TYPE_TEST_SCRIPT:
				return hit(1) || hit(2);
			case GDScriptFunction::OPCODE_SET_KEYED:
			case GDScriptFunction::OPCODE_SET_KEYED_VALIDATED:
			case GDScriptFunction::OPCODE_SET_INDEXED_VALIDATED:
			case GDScriptFunction::OPCODE_GET_KEYED:
			case GDScriptFunction::OPCODE_GET_KEYED_VALIDATED:
			case GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED:
				return hit(1) || hit(2) || hit(3);
			case GDScriptFunction::OPCODE_SET_NAMED:
			case GDScriptFunction::OPCODE_SET_NAMED_VALIDATED:
			case GDScriptFunction::OPCODE_GET_NAMED:
			case GDScriptFunction::OPCODE_GET_NAMED_VALIDATED:
				return hit(1) || hit(2);
			case GDScriptFunction::OPCODE_SET_MEMBER:
			case GDScriptFunction::OPCODE_GET_MEMBER:
				return hit(1);
			case GDScriptFunction::OPCODE_SET_STATIC_VARIABLE:
			case GDScriptFunction::OPCODE_GET_STATIC_VARIABLE:
				return hit(1) || hit(2);
			case GDScriptFunction::OPCODE_ASSIGN:
				return hit(1) || hit(2);
			case GDScriptFunction::OPCODE_ASSIGN_NULL:
			case GDScriptFunction::OPCODE_ASSIGN_TRUE:
			case GDScriptFunction::OPCODE_ASSIGN_FALSE:
				return hit(1);
			case GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN:
			case GDScriptFunction::OPCODE_ASSIGN_TYPED_ARRAY:
			case GDScriptFunction::OPCODE_ASSIGN_TYPED_DICTIONARY:
			case GDScriptFunction::OPCODE_ASSIGN_TYPED_NATIVE:
			case GDScriptFunction::OPCODE_ASSIGN_TYPED_SCRIPT:
				return hit(1) || hit(2);
			case GDScriptFunction::OPCODE_CAST_TO_BUILTIN:
			case GDScriptFunction::OPCODE_CAST_TO_NATIVE:
			case GDScriptFunction::OPCODE_CAST_TO_SCRIPT:
				return hit(1) || hit(2);
			case GDScriptFunction::OPCODE_CONSTRUCT:
			case GDScriptFunction::OPCODE_CONSTRUCT_VALIDATED: {
				if (insn.incr <= 2) {
					return false;
				}
				const int ccnt = p_code[ip + 1];
				if (ccnt < 1 || 1 + ccnt >= insn.incr) {
					return false;
				}
				if (hit(1 + ccnt)) {
					return true;
				}
				for (int k = 2; ccnt >= k; k++) {
					if (hit(k)) {
						return true;
					}
				}
				return false;
			}
			case GDScriptFunction::OPCODE_CONSTRUCT_ARRAY:
			case GDScriptFunction::OPCODE_CONSTRUCT_TYPED_ARRAY:
			case GDScriptFunction::OPCODE_CONSTRUCT_DICTIONARY:
			case GDScriptFunction::OPCODE_CONSTRUCT_TYPED_DICTIONARY:
			case GDScriptFunction::OPCODE_CALL:
			case GDScriptFunction::OPCODE_CALL_RETURN:
			case GDScriptFunction::OPCODE_CALL_ASYNC:
			case GDScriptFunction::OPCODE_CALL_UTILITY:
			case GDScriptFunction::OPCODE_CALL_UTILITY_VALIDATED:
			case GDScriptFunction::OPCODE_CALL_GDSCRIPT_UTILITY:
			case GDScriptFunction::OPCODE_CALL_BUILTIN_TYPE_VALIDATED:
			case GDScriptFunction::OPCODE_CALL_SELF_BASE:
			case GDScriptFunction::OPCODE_CALL_METHOD_BIND:
			case GDScriptFunction::OPCODE_CALL_METHOD_BIND_RET:
			case GDScriptFunction::OPCODE_CALL_BUILTIN_STATIC:
			case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC:
			case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC_VALIDATED_RETURN:
			case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC_VALIDATED_NO_RETURN:
			case GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_RETURN:
			case GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN:
			case GDScriptFunction::OPCODE_CREATE_LAMBDA:
			case GDScriptFunction::OPCODE_CREATE_SELF_LAMBDA: {
				if (insn.incr <= 2) {
					return false;
				}
				const int ccnt = p_code[ip + 1];
				const int last = ccnt + 1;
				for (int k = 2; last >= k; k++) {
					if (hit(k)) {
						return true;
					}
				}
				return false;
			}
			case GDScriptFunction::OPCODE_RETURN:
			case GDScriptFunction::OPCODE_RETURN_TYPED_BUILTIN:
			case GDScriptFunction::OPCODE_RETURN_TYPED_ARRAY:
			case GDScriptFunction::OPCODE_RETURN_TYPED_DICTIONARY:
			case GDScriptFunction::OPCODE_RETURN_TYPED_NATIVE:
			case GDScriptFunction::OPCODE_RETURN_TYPED_SCRIPT:
			case GDScriptFunction::OPCODE_STORE_GLOBAL:
			case GDScriptFunction::OPCODE_STORE_NAMED_GLOBAL:
			case GDScriptFunction::OPCODE_AWAIT:
			case GDScriptFunction::OPCODE_AWAIT_RESUME:
			case GDScriptFunction::OPCODE_ASSERT:
				return hit(1);
			case GDScriptFunction::OPCODE_TYPE_ADJUST_BOOL:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_INT:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_FLOAT:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_STRING:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR2:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR2I:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_RECT2:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_RECT2I:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR3:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR3I:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_TRANSFORM2D:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR4:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_VECTOR4I:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PLANE:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_QUATERNION:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_AABB:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_BASIS:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_TRANSFORM3D:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PROJECTION:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_COLOR:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_STRING_NAME:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_NODE_PATH:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_RID:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_OBJECT:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_CALLABLE:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_SIGNAL:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_DICTIONARY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_BYTE_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_INT32_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_INT64_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_FLOAT32_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_FLOAT64_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_STRING_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_VECTOR2_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_VECTOR3_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_COLOR_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_VECTOR4_ARRAY:
				return hit(1);
			default:
				break;
		}
		for (int k = 1; insn.incr > k; k++) {
			if (hit(k)) {
				return true;
			}
		}
		return false;
	};
	struct EligRec {
		int a = -1;
		int b = -1;
		int dst = -1;
		int ret = 0;
	};
	struct AssignRec {
		int dst = -1;
		int src = -1;
		int ip = 0;
	};
	struct CallRec {
		int ip = 0;
		int opcode = 0;
		int argc = 0;
		int count = 0;
	};
	for (int bi = 0; n > bi; bi++) {
		const int bop = p_pre.insns[bi].opcode;
		const bool is_range = bop == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE;
		if (!is_range && bop != GDScriptFunction::OPCODE_ITERATE_BEGIN_INT) {
			continue;
		}
		const int bip = p_pre.insns[bi].ip;
		PromotedLoopInfo info;
		info.begin_ip = bip;
		info.is_range = is_range;
		bool ok = true;
		if (is_range) {
			ok = ok && is_stack_word(p_code[bip + 1]) && is_stack_word(p_code[bip + 2]) && is_stack_word(p_code[bip + 3]) && is_stack_word(p_code[bip + 4]) && is_stack_word(p_code[bip + 5]);
			info.counter_slot = slot_of(p_code[bip + 1]);
			info.from_slot = slot_of(p_code[bip + 2]);
			info.to_slot = slot_of(p_code[bip + 3]);
			info.step_slot = slot_of(p_code[bip + 4]);
			info.iter_slot = slot_of(p_code[bip + 5]);
		} else {
			ok = ok && is_stack_word(p_code[bip + 1]) && is_stack_word(p_code[bip + 2]) && is_stack_word(p_code[bip + 3]);
			info.counter_slot = slot_of(p_code[bip + 1]);
			info.cont_slot = slot_of(p_code[bip + 2]);
			info.iter_slot = slot_of(p_code[bip + 3]);
		}
		if (!ok) {
			continue;
		}
		// Depth-counted match (any begin/iterate pair nests); the
		// matching iterate opcode must pair with this begin.
		int depth = 1;
		int ii = -1;
		for (int j = bi + 1; n > j; j++) {
			const int oj = p_pre.insns[j].opcode;
			if (is_iterate_begin(oj)) {
				depth++;
			} else if (is_iterate(oj)) {
				depth--;
				if (depth == 0) {
					ii = j;
					break;
				}
			}
		}
		if (0 > ii || p_pre.insns[ii].opcode != (is_range ? GDScriptFunction::OPCODE_ITERATE_RANGE : GDScriptFunction::OPCODE_ITERATE_INT)) {
			continue;
		}
		const int iip = p_pre.insns[ii].ip;
		info.iterate_ip = iip;
		const int itoff = jump_target_offset(p_pre.insns[ii].opcode);
		info.end_ip = p_code[iip + itoff];
		const int end_idx = find_insn(p_pre.insns, n, info.end_ip);
		if (0 > end_idx) {
			continue;
		}
		if (is_range) {
			ok = ok && is_stack_word(p_code[iip + 1]) && is_stack_word(p_code[iip + 2]) && is_stack_word(p_code[iip + 3]) && is_stack_word(p_code[iip + 4]);
			ok = ok && slot_of(p_code[iip + 1]) == info.counter_slot && slot_of(p_code[iip + 2]) == info.to_slot && slot_of(p_code[iip + 3]) == info.step_slot && slot_of(p_code[iip + 4]) == info.iter_slot;
		} else {
			ok = ok && is_stack_word(p_code[iip + 1]) && is_stack_word(p_code[iip + 2]) && is_stack_word(p_code[iip + 3]);
			ok = ok && slot_of(p_code[iip + 1]) == info.counter_slot && slot_of(p_code[iip + 2]) == info.cont_slot && slot_of(p_code[iip + 3]) == info.iter_slot;
		}
		{
			// Loop slots must be distinct stack slots.
			int slots[5] = { info.counter_slot, info.iter_slot, info.to_slot, info.step_slot, info.cont_slot };
			if (!is_range) {
				slots[2] = info.cont_slot;
			}
			const int scount = is_range ? 4 : 3;
			for (int si = 0; scount > si && ok; si++) {
				if (0 > slots[si]) {
					ok = false;
					break;
				}
				for (int sj = si + 1; scount > sj; sj++) {
					if (slots[si] == slots[sj]) {
						ok = false;
						break;
					}
				}
			}
		}
		if (!ok) {
			continue;
		}
		// Region scan: [begin, end). Returns/self-calls/nesting reject;
		// other calls are handled below via recorded CallRecs;
		// counter/iterator/read-only slot references outside
		// recoverable fastpath-validated operators reject (their
		// values would otherwise be read stale from memory).
		bool reject = false;
		Vector<int> handled_dsts;
		Vector<CallRec> calls;
		Vector<AssignRec> assigns;
		Vector<EligRec> elig;
		Vector<int> other_insns;
		for (int j = bi; end_idx > j && !reject; j++) {
			if (j == bi || j == ii) {
				continue;
			}
			const LiftInsn &insn = p_pre.insns[j];
			const int op = insn.opcode;
			if (is_return_op(op) || op == GDScriptFunction::OPCODE_CALL_SELF_BASE || is_iterate_begin(op) || is_iterate(op)) {
				reject = true;
				break;
			}
			if (op == GDScriptFunction::OPCODE_ASSIGN) {
				AssignRec arec;
				arec.ip = insn.ip;
				arec.dst = is_stack_word(p_code[insn.ip + 1]) ? slot_of(p_code[insn.ip + 1]) : -1;
				arec.src = is_stack_word(p_code[insn.ip + 2]) ? slot_of(p_code[insn.ip + 2]) : -1;
				assigns.push_back(arec);
				if ((arec.dst >= 0 && (arec.dst == info.counter_slot || arec.dst == info.iter_slot || arec.dst == info.to_slot || arec.dst == info.step_slot || arec.dst == info.cont_slot || arec.dst == info.from_slot)) || (arec.src >= 0 && (arec.src == info.counter_slot || arec.src == info.iter_slot))) {
					reject = true;
					break;
				}
				continue;
			}
			if (promo_is_call_op(op)) {
				const int icount = p_code[insn.ip + 1];
				const int argc = icount >= 0 ? p_code[insn.ip + 2 + icount] : -1;
				if (0 > icount || 0 > argc || argc > icount) {
					reject = true;
					break;
				}
				CallRec crec;
				crec.ip = insn.ip;
				crec.opcode = op;
				crec.argc = argc;
				crec.count = icount;
				calls.push_back(crec);
				const bool plain_call = op == GDScriptFunction::OPCODE_CALL || op == GDScriptFunction::OPCODE_CALL_RETURN || op == GDScriptFunction::OPCODE_CALL_ASYNC;
				const int danger_lo = plain_call ? argc : 0;
				for (int k = danger_lo; icount > k && !reject; k++) {
					const int w = p_code[insn.ip + 2 + k];
					if (is_stack_word(w)) {
						const int s = slot_of(w);
						if (s == info.counter_slot || s == info.iter_slot || s == info.to_slot || s == info.step_slot || s == info.cont_slot || s == info.from_slot) {
							reject = true;
						}
					}
				}
				if (reject) {
					break;
				}
				continue;
			}
			if (op == GDScriptFunction::OPCODE_CONSTRUCT || op == GDScriptFunction::OPCODE_CONSTRUCT_VALIDATED) {
				const int ccnt = p_code[insn.ip + 1];
				if (ccnt >= 2 && insn.incr > 3 + ccnt) {
					const int ctype = construct_result_type(insn.ip, op, ccnt);
					if (ctype == 1 || ctype == 2) {
						const int cword = p_code[insn.ip + 1 + ccnt];
						const int cslot = is_stack_word(cword) ? slot_of(cword) : -1;
						const bool cslot_loop = cslot == info.counter_slot || cslot == info.iter_slot || cslot == info.to_slot || cslot == info.step_slot || cslot == info.cont_slot || cslot == info.from_slot;
						if (cslot >= 0 && !cslot_loop) {
							handled_dsts.push_back(cslot);
							continue;
						}
					}
				}
			}
			if (op == GDScriptFunction::OPCODE_OPERATOR) {
				const int opw = p_code[insn.ip + 4];
				const bool is_bit = opw == Variant::OP_BIT_AND || opw == Variant::OP_BIT_OR || opw == Variant::OP_BIT_XOR || opw == Variant::OP_SHIFT_LEFT || opw == Variant::OP_SHIFT_RIGHT;
				if (is_bit) {
					const int dslot = is_stack_word(p_code[insn.ip + 3]) ? slot_of(p_code[insn.ip + 3]) : -1;
					bool bit_ok = dslot >= 0 && dslot != info.counter_slot && dslot != info.iter_slot && dslot != info.to_slot && dslot != info.step_slot && dslot != info.cont_slot && dslot != info.from_slot;
					for (int bi2 = 1; bi2 <= 2 && bit_ok; bi2++) {
						const int bw = p_code[insn.ip + bi2];
						if (is_stack_word(bw)) {
							const int bs = slot_of(bw);
							if (bs == info.to_slot || bs == info.step_slot || bs == info.cont_slot || (info.from_slot >= 0 && bs == info.from_slot)) {
								bit_ok = false;
							}
						}
					}
					if (bit_ok) {
						handled_dsts.push_back(dslot);
						continue;
					}
				}
				const bool is_neg = opw == Variant::OP_NEGATE;
				const bool is_cmp = opw == Variant::OP_EQUAL || opw == Variant::OP_NOT_EQUAL || opw == Variant::OP_LESS || opw == Variant::OP_LESS_EQUAL || opw == Variant::OP_GREATER || opw == Variant::OP_GREATER_EQUAL;
				const bool is_arith = opw == Variant::OP_ADD || opw == Variant::OP_SUBTRACT || opw == Variant::OP_MULTIPLY || opw == Variant::OP_DIVIDE || opw == Variant::OP_MODULE;
				if (is_neg || is_cmp || is_arith) {
					const int dslot = is_stack_word(p_code[insn.ip + 3]) ? slot_of(p_code[insn.ip + 3]) : -1;
					if (dslot >= 0 && (dslot == info.counter_slot || dslot == info.iter_slot || dslot == info.to_slot || dslot == info.step_slot || dslot == info.cont_slot || dslot == info.from_slot)) {
						reject = true;
						break;
					}
					if (dslot >= 0) {
						bool gen_elig = false;
						EligRec grec;
						if (is_arith) {
							const auto src_type_at = [&](int p_word) {
								if (is_stack_word(p_word)) {
									const int t = int(in_states[j * stack_size + slot_of(p_word)]);
									return (t == 1 || t == 2) ? t : 0;
								}
								if (addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_CONSTANT && p_fn->_constants_ptr) {
									const int cidx = p_word & GDScriptFunction::ADDR_MASK;
									if (cidx >= 0 && p_fn->_constant_count > cidx) {
										const Variant::Type ct = p_fn->_constants_ptr[cidx].get_type();
										return ct == Variant::INT ? 1 : ct == Variant::FLOAT ? 2
																							 : 0;
									}
								}
								return 0;
							};
							const int ta = src_type_at(p_code[insn.ip + 1]);
							const int tb = src_type_at(p_code[insn.ip + 2]);
							const bool mixed_num = ta > 0 && tb > 0 && (ta == 1 || ta == 2) && (tb == 1 || tb == 2) && ta != tb && opw != Variant::OP_MODULE;
							if (ta > 0 && ((ta == tb && !(opw == Variant::OP_MODULE && ta == 2)) || mixed_num)) {
								gen_elig = true;
								grec.a = is_stack_word(p_code[insn.ip + 1]) ? slot_of(p_code[insn.ip + 1]) : -1;
								grec.b = is_stack_word(p_code[insn.ip + 2]) ? slot_of(p_code[insn.ip + 2]) : -1;
								grec.dst = dslot;
								grec.ret = ta == tb ? ta : 2;
							}
						}
						if (gen_elig) {
							elig.push_back(grec);
						} else {
							handled_dsts.push_back(dslot);
						}
					}
					continue;
				}
			}
			bool elig_op = false;
			EligRec rec;
			if (op == GDScriptFunction::OPCODE_OPERATOR_VALIDATED) {
				Variant dummy;
				const bool folded = try_fold_operator(p_fn->_constants_ptr, p_fn->_constant_count, p_fn->_operator_funcs_ptr, p_fn->_operator_funcs_count, p_code, insn.ip, dummy);
				const int oi = p_code[insn.ip + 4];
				if (!folded && p_fn->_operator_funcs_ptr && oi >= 0 && p_fn->_operator_funcs_count > oi) {
					int rop = -1;
					Variant::Type rret = Variant::NIL;
					const auto src_ok_elig = [&](int p_word) {
						if (is_stack_word(p_word)) {
							return true;
						}
						if (addr_type_of(p_word) != GDScriptFunction::ADDR_TYPE_CONSTANT || !p_fn->_constants_ptr) {
							return false;
						}
						const int ci = p_word & GDScriptFunction::ADDR_MASK;
						return ci >= 0 && p_fn->_constant_count > ci && p_fn->_constants_ptr[ci].get_type() == rret;
					};
					if (recover_fastpath_operator(p_fn->_operator_funcs_ptr[oi], rop, rret) && is_stack_word(p_code[insn.ip + 3]) && src_ok_elig(p_code[insn.ip + 1]) && src_ok_elig(p_code[insn.ip + 2])) {
						elig_op = true;
						rec.a = is_stack_word(p_code[insn.ip + 1]) ? slot_of(p_code[insn.ip + 1]) : -1;
						rec.b = is_stack_word(p_code[insn.ip + 2]) ? slot_of(p_code[insn.ip + 2]) : -1;
						rec.dst = slot_of(p_code[insn.ip + 3]);
						rec.ret = rret == Variant::INT ? 1 : 2;
					}
				}
			}
			if (!elig_op && op == GDScriptFunction::OPCODE_OPERATOR_VALIDATED && p_fn->_operator_funcs_ptr) {
				const int oi = p_code[insn.ip + 4];
				if (oi >= 0 && oi < p_fn->_operator_funcs_count) {
					const Variant::Operator bit_ops[5] = { Variant::OP_BIT_AND, Variant::OP_BIT_OR, Variant::OP_BIT_XOR, Variant::OP_SHIFT_LEFT, Variant::OP_SHIFT_RIGHT };
					bool is_bit_validated = false;
					for (int bi3 = 0; bi3 < 5; bi3++) {
						if (Variant::get_validated_operator_evaluator(bit_ops[bi3], Variant::INT, Variant::INT) == p_fn->_operator_funcs_ptr[oi]) {
							is_bit_validated = true;
							break;
						}
					}
					if (is_bit_validated) {
						const int dslot = is_stack_word(p_code[insn.ip + 3]) ? slot_of(p_code[insn.ip + 3]) : -1;
						bool bit_ok = dslot >= 0 && dslot != info.counter_slot && dslot != info.iter_slot && dslot != info.to_slot && dslot != info.step_slot && dslot != info.cont_slot && dslot != info.from_slot;
						for (int bi2 = 1; bi2 <= 2 && bit_ok; bi2++) {
							const int bw = p_code[insn.ip + bi2];
							if (is_stack_word(bw)) {
								const int bs = slot_of(bw);
								if (bs == info.to_slot || bs == info.step_slot || bs == info.cont_slot || (info.from_slot >= 0 && bs == info.from_slot)) {
									bit_ok = false;
								}
							}
						}
						if (bit_ok) {
							handled_dsts.push_back(dslot);
							continue;
						}
					}
				}
			}
			if (elig_op) {
				if (rec.dst == info.to_slot || rec.dst == info.step_slot || rec.dst == info.cont_slot || rec.dst == info.from_slot) {
					reject = true;
					break;
				}
				elig.push_back(rec);
			} else {
				other_insns.push_back(j);
				if (insn_refs_slot(j, info.counter_slot) || insn_refs_slot(j, info.iter_slot) || insn_refs_slot(j, info.to_slot) || insn_refs_slot(j, info.step_slot) || insn_refs_slot(j, info.cont_slot) || (info.from_slot >= 0 && insn_refs_slot(j, info.from_slot))) {
					reject = true;
					break;
				}
			}
		}
		if (reject) {
			continue;
		}
		// Accumulator candidates: referenced only by eligible
		// operators, one consistent recovered type, dataflow type
		// at BEGIN equal to that type, never a fixed/loop slot.
		HashMap<int, int> cand_ret;
		HashSet<int> cand_bad;
		for (int ei = 0; elig.size() > ei; ei++) {
			const int refs[3] = { elig[ei].a, elig[ei].b, elig[ei].dst };
			for (int ri = 0; 3 > ri; ri++) {
				const int s = refs[ri];
				if (s == info.counter_slot || s == info.iter_slot || s == info.to_slot || s == info.step_slot || s == info.cont_slot || s == info.from_slot) {
					continue;
				}
				if (s < GDScriptFunction::FIXED_ADDRESSES_MAX) {
					cand_bad.insert(s);
					continue;
				}
				auto cit = cand_ret.find(s);
				if (!cit) {
					cand_ret.insert(s, elig[ei].ret);
				} else if (cit->value != elig[ei].ret) {
					cand_bad.insert(s);
				}
			}
		}
		// Assign-temp transfers (s = temp, where temp is produced
		// solely by eligible operators): s inherits temp's type as
		// a candidate ref. Emission intercepts promoted ASSIGNs.
		const auto is_elig_temp = [&elig, &assigns, &other_insns, &cand_ret, &cand_bad, &insn_refs_slot](int p_t) {
			if (0 > p_t || cand_bad.has(p_t) || !cand_ret.find(p_t)) {
				return false;
			}
			bool is_dst = false;
			for (int ei2 = 0; elig.size() > ei2; ei2++) {
				if (elig[ei2].dst == p_t) {
					is_dst = true;
					break;
				}
			}
			if (!is_dst) {
				return false;
			}
			for (int ai2 = 0; assigns.size() > ai2; ai2++) {
				if (assigns[ai2].dst == p_t) {
					return false;
				}
			}
			for (int oi3 = 0; other_insns.size() > oi3; oi3++) {
				if (insn_refs_slot(other_insns[oi3], p_t)) {
					return false;
				}
			}
			return true;
		};
		for (int ai2 = 0; assigns.size() > ai2; ai2++) {
			const int s = assigns[ai2].dst;
			const int t = assigns[ai2].src;
			if (0 > s) {
				continue;
			}
			if (s == info.counter_slot || s == info.iter_slot || s == info.to_slot || s == info.step_slot || s == info.cont_slot || s == info.from_slot) {
				continue;
			}
			if (GDScriptFunction::FIXED_ADDRESSES_MAX > s) {
				cand_bad.insert(s);
				continue;
			}
			if (is_elig_temp(t)) {
				auto tit = cand_ret.find(t);
				const int tret = tit->value;
				auto cit2 = cand_ret.find(s);
				if (!cit2) {
					cand_ret.insert(s, tret);
				} else if (cit2->value != tret) {
					cand_bad.insert(s);
				}
			} else {
				cand_bad.insert(s);
			}
		}
		for (int ai2 = 0; assigns.size() > ai2; ai2++) {
			const int s = assigns[ai2].src;
			if (0 > s || !cand_ret.find(s)) {
				continue;
			}
			// Reads of a candidate via ASSIGN in the pre-iterate
			// segment are bad; later reads go through the syncing
			// ASSIGN intercept in emission.
			if (info.iterate_ip >= assigns[ai2].ip) {
				cand_bad.insert(s);
			}
		}
		// Call references: plain CALL/CALL_RETURN/CALL_ASYNC allow
		// src reads at argument indices below argc (emission syncs
		// before dispatch); base/dst indices at or after argc
		// disqualify the slot. Other call layouts disqualify on any
		// instruction-arg reference.
		for (int ci2 = 0; calls.size() > ci2; ci2++) {
			const bool plain_call = calls[ci2].opcode == GDScriptFunction::OPCODE_CALL || calls[ci2].opcode == GDScriptFunction::OPCODE_CALL_RETURN || calls[ci2].opcode == GDScriptFunction::OPCODE_CALL_ASYNC;
			const int danger_lo = plain_call ? calls[ci2].argc : 0;
			for (int k = danger_lo; calls[ci2].count > k; k++) {
				const int w = p_code[calls[ci2].ip + 2 + k];
				if (is_stack_word(w)) {
					cand_bad.insert(slot_of(w));
				}
			}
		}
		for (const KeyValue<int, int> &E : cand_ret) {
			const int s = E.key;
			bool handled_dst = false;
			for (int hd = 0; handled_dsts.size() > hd; hd++) {
				if (handled_dsts[hd] == s) {
					handled_dst = true;
					break;
				}
			}
			if (handled_dst) {
				continue;
			}
			if (cand_bad.has(s)) {
				continue;
			}
			bool bad = false;
			for (int oi2 = 0; other_insns.size() > oi2 && !bad; oi2++) {
				if (insn_refs_slot(other_insns[oi2], s)) {
					// Post-loop segment (layout order after ITERATE insn):
					// executes only via loop-exit edges, which sync first.
					// Read-only ASSIGN references there are safe.
					const LiftInsn &oinsn = p_pre.insns[other_insns[oi2]];
					if (oinsn.opcode == GDScriptFunction::OPCODE_ASSIGN && oinsn.ip > info.iterate_ip && slot_of(p_code[oinsn.ip + 1]) != s) {
						continue;
					}
					bad = true;
				}
			}
			if (bad || int(in_states[bi * stack_size + s]) != E.value) {
				continue;
			}
			info.accumulators.push_back(Pair<int, int>(s, E.value));
		}
		// Stable slot order for deterministic emission.
		for (int ai = 0; info.accumulators.size() > ai; ai++) {
			for (int aj = ai + 1; info.accumulators.size() > aj; aj++) {
				if (info.accumulators[ai].first > info.accumulators[aj].first) {
					const Pair<int, int> tmp = info.accumulators[ai];
					info.accumulators.write[ai] = info.accumulators[aj];
					info.accumulators.write[aj] = tmp;
				}
			}
		}
		bool overlaps = false;
		for (const KeyValue<int, PromotedLoopInfo> &E : r_out) {
			if (bip < E.value.end_ip && E.value.begin_ip < info.end_ip) {
				overlaps = true;
				break;
			}
		}
		if (overlaps) {
			continue;
		}
		for (int j = bi; j < end_idx && n > j; j++) {
			Vector<uint8_t> ts;
			ts.resize(stack_size);
			memcpy(ts.ptrw(), &in_states[j * stack_size], size_t(stack_size));
			info.insn_types.insert(p_pre.insns[j].ip, ts);
			Vector<uint8_t> sf;
			sf.resize(stack_size);
			memcpy(sf.ptrw(), &safe_in_states[j * stack_size], size_t(stack_size));
			info.insn_safe.insert(p_pre.insns[j].ip, sf);
		}
		info.loop_id = r_out.size();
		r_out.insert(bip, info);
	}
	// While loops: header compare (counter less-than bound) feeding
	// JUMP_IF_NOT to the exit, body, counter increment by constant 1,
	// jump back to the header. Info reuses counted-loop fields:
	// counter_slot, to_slot bound (or -1 with bound_is_const),
	// iterate_ip and begin_ip are the header compare ip.
	for (int hi = 1; n > hi; hi++) {
		if (p_pre.insns[hi].opcode != GDScriptFunction::OPCODE_JUMP_IF_NOT) {
			continue;
		}
		const int ci = hi - 1;
		const int cip = p_pre.insns[ci].ip;
		const int hip = p_pre.insns[hi].ip;
		const int cond_word = p_code[hip + 1];
		if (!is_stack_word(cond_word)) {
			continue;
		}
		const int cond_slot = slot_of(cond_word);
		int counter_slot = -1;
		int bound_slot = -1;
		bool bound_is_const_w = false;
		int64_t bound_const_w = 0;
		bool shaped = false;
		const LiftInsn &cmp_insn = p_pre.insns[ci];
		if (cmp_insn.opcode == GDScriptFunction::OPCODE_OPERATOR_VALIDATED) {
			const int oi = p_code[cip + 4];
			if (is_stack_word(p_code[cip + 3]) && slot_of(p_code[cip + 3]) == cond_slot && p_fn->_operator_funcs_ptr && oi >= 0 && p_fn->_operator_funcs_count > oi && is_stack_word(p_code[cip + 1])) {
				int cop = -1;
				Variant::Type cret = Variant::NIL;
				if (recover_compare_operator(p_fn->_operator_funcs_ptr[oi], cop, cret) && cop == Variant::OP_LESS) {
					counter_slot = slot_of(p_code[cip + 1]);
					const int bw = p_code[cip + 2];
					if (is_stack_word(bw)) {
						bound_slot = slot_of(bw);
						shaped = true;
					} else if (addr_type_of(bw) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
						const int bidx = bw & GDScriptFunction::ADDR_MASK;
						if (p_fn->_constants_ptr && bidx >= 0 && p_fn->_constant_count > bidx && p_fn->_constants_ptr[bidx].get_type() == Variant::INT) {
							bound_is_const_w = true;
							bound_const_w = int64_t(p_fn->_constants_ptr[bidx]);
							shaped = true;
						}
					}
				}
			}
		} else if (cmp_insn.opcode == GDScriptFunction::OPCODE_OPERATOR) {
			if (p_code[cip + 4] == Variant::OP_LESS && is_stack_word(p_code[cip + 3]) && slot_of(p_code[cip + 3]) == cond_slot && is_stack_word(p_code[cip + 1])) {
				counter_slot = slot_of(p_code[cip + 1]);
				const int bw = p_code[cip + 2];
				if (is_stack_word(bw)) {
					bound_slot = slot_of(bw);
					shaped = true;
				} else if (addr_type_of(bw) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
					const int bidx = bw & GDScriptFunction::ADDR_MASK;
					if (p_fn->_constants_ptr && bidx >= 0 && p_fn->_constant_count > bidx && p_fn->_constants_ptr[bidx].get_type() == Variant::INT) {
						bound_is_const_w = true;
						bound_const_w = int64_t(p_fn->_constants_ptr[bidx]);
						shaped = true;
					}
				}
			}
		}
		if (!shaped) {
			continue;
		}
		if (counter_slot == cond_slot || (!bound_is_const_w && (bound_slot == cond_slot || bound_slot == counter_slot))) {
			continue;
		}
		if (int(in_states[ci * stack_size + counter_slot]) != 1) {
			continue;
		}
		if (!bound_is_const_w && int(in_states[ci * stack_size + bound_slot]) != 1) {
			continue;
		}
		PromotedLoopInfo info;
		info.is_while = true;
		info.begin_ip = cip;
		info.iterate_ip = cip;
		info.counter_slot = counter_slot;
		info.to_slot = bound_is_const_w ? -1 : bound_slot;
		info.bound_is_const = bound_is_const_w;
		info.bound_const = bound_const_w;
		info.end_ip = p_code[hip + 2];
		const int end_idx = find_insn(p_pre.insns, n, info.end_ip);
		if (0 > end_idx) {
			continue;
		}
		int back_idx = -1;
		int back_count = 0;
		for (int j = ci; end_idx > j; j++) {
			if (p_pre.insns[j].opcode == GDScriptFunction::OPCODE_JUMP && p_code[p_pre.insns[j].ip + 1] == cip) {
				back_count++;
				back_idx = j;
			}
		}
		if (back_count != 1) {
			continue;
		}
		const int incr_idx = back_idx - 1;
		if (hi >= incr_idx) {
			continue;
		}
		int incr_add_idx = incr_idx;
		int temp_slot = -1;
		{
			const LiftInsn &iinsn = p_pre.insns[incr_idx];
			bool incr_ok = false;
			const auto is_const_one = [&](int p_word) {
				if (addr_type_of(p_word) != GDScriptFunction::ADDR_TYPE_CONSTANT || !p_fn->_constants_ptr) {
					return false;
				}
				const int cidx = p_word & GDScriptFunction::ADDR_MASK;
				return cidx >= 0 && p_fn->_constant_count > cidx && p_fn->_constants_ptr[cidx].get_type() == Variant::INT && int64_t(p_fn->_constants_ptr[cidx]) == 1;
			};
			const auto add_shape_ok = [&](int p_idx, int p_dst_slot) {
				const LiftInsn &ai = p_pre.insns[p_idx];
				if (ai.opcode == GDScriptFunction::OPCODE_OPERATOR_VALIDATED) {
					const int oi = p_code[ai.ip + 4];
					if (p_fn->_operator_funcs_ptr && oi >= 0 && p_fn->_operator_funcs_count > oi && is_stack_word(p_code[ai.ip + 1]) && slot_of(p_code[ai.ip + 1]) == counter_slot && is_const_one(p_code[ai.ip + 2]) && is_stack_word(p_code[ai.ip + 3]) && slot_of(p_code[ai.ip + 3]) == p_dst_slot) {
						int rop = -1;
						Variant::Type rret = Variant::NIL;
						return recover_fastpath_operator(p_fn->_operator_funcs_ptr[oi], rop, rret) && rop == Variant::OP_ADD && rret == Variant::INT;
					}
					return false;
				}
				if (ai.opcode == GDScriptFunction::OPCODE_OPERATOR) {
					return p_code[ai.ip + 4] == Variant::OP_ADD && is_stack_word(p_code[ai.ip + 1]) && slot_of(p_code[ai.ip + 1]) == counter_slot && is_const_one(p_code[ai.ip + 2]) && is_stack_word(p_code[ai.ip + 3]) && slot_of(p_code[ai.ip + 3]) == p_dst_slot;
				}
				return false;
			};
			if (add_shape_ok(incr_idx, counter_slot)) {
				incr_ok = true;
			} else if ((iinsn.opcode == GDScriptFunction::OPCODE_ASSIGN || (iinsn.opcode == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN && p_code[iinsn.ip + 3] == int(Variant::INT))) && is_stack_word(p_code[iinsn.ip + 1]) && slot_of(p_code[iinsn.ip + 1]) == counter_slot && is_stack_word(p_code[iinsn.ip + 2]) && slot_of(p_code[iinsn.ip + 2]) != counter_slot && slot_of(p_code[iinsn.ip + 2]) != bound_slot && slot_of(p_code[iinsn.ip + 2]) != cond_slot && incr_idx - 1 > hi && add_shape_ok(incr_idx - 1, slot_of(p_code[iinsn.ip + 2]))) {
				incr_ok = true;
				temp_slot = slot_of(p_code[iinsn.ip + 2]);
				incr_add_idx = incr_idx - 1;
			}
			if (!incr_ok) {
				continue;
			}
			info.incr_ip = p_pre.insns[incr_idx].ip;
		}
		bool multi_entry = false;
		for (int k = 0; n > k && !multi_entry; k++) {
			if (k >= ci && end_idx > k) {
				continue;
			}
			const int toff = jump_target_offset(p_pre.insns[k].opcode);
			if (toff >= 0 && p_code[p_pre.insns[k].ip + toff] == cip) {
				multi_entry = true;
			}
		}
		if (multi_entry) {
			continue;
		}
		bool overlaps_w = false;
		for (const KeyValue<int, PromotedLoopInfo> &E : r_out) {
			if (cip < E.value.end_ip && E.value.begin_ip < info.end_ip) {
				overlaps_w = true;
				break;
			}
		}
		if (overlaps_w) {
			continue;
		}
		bool reject = false;
		Vector<AssignRec> assigns;
		Vector<EligRec> elig;
		Vector<CallRec> calls;
		Vector<int> handled_dsts;
		Vector<int> other_insns;
		for (int j = ci; end_idx > j && !reject; j++) {
			if (j == ci || j == hi || j == incr_idx || j == incr_add_idx || j == back_idx) {
				continue;
			}
			const LiftInsn &insn = p_pre.insns[j];
			const int op = insn.opcode;
			if (is_return_op(op) || op == GDScriptFunction::OPCODE_CALL_SELF_BASE || is_iterate_begin(op) || is_iterate(op)) {
				reject = true;
				break;
			}
			if (op == GDScriptFunction::OPCODE_ASSIGN) {
				AssignRec arec;
				arec.ip = insn.ip;
				arec.dst = is_stack_word(p_code[insn.ip + 1]) ? slot_of(p_code[insn.ip + 1]) : -1;
				arec.src = is_stack_word(p_code[insn.ip + 2]) ? slot_of(p_code[insn.ip + 2]) : -1;
				assigns.push_back(arec);
				if ((arec.dst >= 0 && (arec.dst == info.counter_slot || arec.dst == info.to_slot)) || (arec.src >= 0 && arec.src == info.counter_slot)) {
					reject = true;
					break;
				}
				continue;
			}
			if (promo_is_call_op(op)) {
				const int icount = p_code[insn.ip + 1];
				const int argc = icount >= 0 ? p_code[insn.ip + 2 + icount] : -1;
				if (0 > icount || 0 > argc || argc > icount) {
					reject = true;
					break;
				}
				CallRec crec;
				crec.ip = insn.ip;
				crec.opcode = op;
				crec.argc = argc;
				crec.count = icount;
				calls.push_back(crec);
				const bool plain_call = op == GDScriptFunction::OPCODE_CALL || op == GDScriptFunction::OPCODE_CALL_RETURN || op == GDScriptFunction::OPCODE_CALL_ASYNC;
				const int danger_lo = plain_call ? argc : 0;
				for (int k = danger_lo; icount > k && !reject; k++) {
					const int w = p_code[insn.ip + 2 + k];
					if (is_stack_word(w)) {
						const int s = slot_of(w);
						if (s == info.counter_slot || s == info.to_slot) {
							reject = true;
						}
					}
				}
				if (reject) {
					break;
				}
				continue;
			}
			if (op == GDScriptFunction::OPCODE_CONSTRUCT || op == GDScriptFunction::OPCODE_CONSTRUCT_VALIDATED) {
				const int ccnt = p_code[insn.ip + 1];
				if (ccnt >= 2 && insn.incr > 3 + ccnt) {
					const int ctype = construct_result_type(insn.ip, op, ccnt);
					if (ctype == 1 || ctype == 2) {
						const int cword = p_code[insn.ip + 1 + ccnt];
						const int cslot = is_stack_word(cword) ? slot_of(cword) : -1;
						const bool cslot_loop = cslot == info.counter_slot || cslot == info.iter_slot || cslot == info.to_slot || cslot == info.step_slot || cslot == info.cont_slot || cslot == info.from_slot;
						if (cslot >= 0 && !cslot_loop) {
							handled_dsts.push_back(cslot);
							continue;
						}
					}
				}
			}
			if (op == GDScriptFunction::OPCODE_OPERATOR) {
				const int opw = p_code[insn.ip + 4];
				const bool is_bit = opw == Variant::OP_BIT_AND || opw == Variant::OP_BIT_OR || opw == Variant::OP_BIT_XOR || opw == Variant::OP_SHIFT_LEFT || opw == Variant::OP_SHIFT_RIGHT;
				if (is_bit) {
					const int dslot = is_stack_word(p_code[insn.ip + 3]) ? slot_of(p_code[insn.ip + 3]) : -1;
					bool bit_ok = dslot >= 0 && dslot != info.counter_slot && dslot != info.iter_slot && dslot != info.to_slot && dslot != info.step_slot && dslot != info.cont_slot && dslot != info.from_slot;
					for (int bi2 = 1; bi2 <= 2 && bit_ok; bi2++) {
						const int bw = p_code[insn.ip + bi2];
						if (is_stack_word(bw)) {
							const int bs = slot_of(bw);
							if (bs == info.to_slot || bs == info.step_slot || bs == info.cont_slot || (info.from_slot >= 0 && bs == info.from_slot)) {
								bit_ok = false;
							}
						}
					}
					if (bit_ok) {
						handled_dsts.push_back(dslot);
						continue;
					}
				}
				const bool is_neg = opw == Variant::OP_NEGATE;
				const bool is_cmp = opw == Variant::OP_EQUAL || opw == Variant::OP_NOT_EQUAL || opw == Variant::OP_LESS || opw == Variant::OP_LESS_EQUAL || opw == Variant::OP_GREATER || opw == Variant::OP_GREATER_EQUAL;
				const bool is_arith = opw == Variant::OP_ADD || opw == Variant::OP_SUBTRACT || opw == Variant::OP_MULTIPLY || opw == Variant::OP_DIVIDE || opw == Variant::OP_MODULE;
				if (is_neg || is_cmp || is_arith) {
					const int dslot = is_stack_word(p_code[insn.ip + 3]) ? slot_of(p_code[insn.ip + 3]) : -1;
					if (dslot >= 0 && (dslot == info.counter_slot || dslot == info.to_slot)) {
						reject = true;
						break;
					}
					if (dslot >= 0) {
						bool gen_elig = false;
						EligRec grec;
						if (is_arith) {
							const auto src_type_at = [&](int p_word) {
								if (is_stack_word(p_word)) {
									const int t = int(in_states[j * stack_size + slot_of(p_word)]);
									return (t == 1 || t == 2) ? t : 0;
								}
								if (addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_CONSTANT && p_fn->_constants_ptr) {
									const int cidx = p_word & GDScriptFunction::ADDR_MASK;
									if (cidx >= 0 && p_fn->_constant_count > cidx) {
										const Variant::Type ct = p_fn->_constants_ptr[cidx].get_type();
										return ct == Variant::INT ? 1 : ct == Variant::FLOAT ? 2
																							 : 0;
									}
								}
								return 0;
							};
							const int ta = src_type_at(p_code[insn.ip + 1]);
							const int tb = src_type_at(p_code[insn.ip + 2]);
							const bool mixed_num = ta > 0 && tb > 0 && (ta == 1 || ta == 2) && (tb == 1 || tb == 2) && ta != tb && opw != Variant::OP_MODULE;
							if (ta > 0 && ((ta == tb && !(opw == Variant::OP_MODULE && ta == 2)) || mixed_num)) {
								gen_elig = true;
								grec.a = is_stack_word(p_code[insn.ip + 1]) ? slot_of(p_code[insn.ip + 1]) : -1;
								grec.b = is_stack_word(p_code[insn.ip + 2]) ? slot_of(p_code[insn.ip + 2]) : -1;
								grec.dst = dslot;
								grec.ret = ta == tb ? ta : 2;
							}
						}
						if (gen_elig) {
							elig.push_back(grec);
						} else {
							handled_dsts.push_back(dslot);
						}
					}
					continue;
				}
			}
			bool elig_op = false;
			EligRec rec;
			if (op == GDScriptFunction::OPCODE_OPERATOR_VALIDATED) {
				Variant dummy;
				const bool folded = try_fold_operator(p_fn->_constants_ptr, p_fn->_constant_count, p_fn->_operator_funcs_ptr, p_fn->_operator_funcs_count, p_code, insn.ip, dummy);
				const int oi = p_code[insn.ip + 4];
				if (!folded && p_fn->_operator_funcs_ptr && oi >= 0 && p_fn->_operator_funcs_count > oi) {
					int rop = -1;
					Variant::Type rret = Variant::NIL;
					const auto src_ok_elig = [&](int p_word) {
						if (is_stack_word(p_word)) {
							return true;
						}
						if (addr_type_of(p_word) != GDScriptFunction::ADDR_TYPE_CONSTANT || !p_fn->_constants_ptr) {
							return false;
						}
						const int cidx = p_word & GDScriptFunction::ADDR_MASK;
						return cidx >= 0 && p_fn->_constant_count > cidx && p_fn->_constants_ptr[cidx].get_type() == rret;
					};
					if (recover_fastpath_operator(p_fn->_operator_funcs_ptr[oi], rop, rret) && is_stack_word(p_code[insn.ip + 3]) && src_ok_elig(p_code[insn.ip + 1]) && src_ok_elig(p_code[insn.ip + 2])) {
						elig_op = true;
						rec.a = is_stack_word(p_code[insn.ip + 1]) ? slot_of(p_code[insn.ip + 1]) : -1;
						rec.b = is_stack_word(p_code[insn.ip + 2]) ? slot_of(p_code[insn.ip + 2]) : -1;
						rec.dst = slot_of(p_code[insn.ip + 3]);
						rec.ret = rret == Variant::INT ? 1 : 2;
					}
				}
			}
			if (!elig_op && op == GDScriptFunction::OPCODE_OPERATOR_VALIDATED && p_fn->_operator_funcs_ptr) {
				const int oi = p_code[insn.ip + 4];
				if (oi >= 0 && oi < p_fn->_operator_funcs_count) {
					const Variant::Operator bit_ops[5] = { Variant::OP_BIT_AND, Variant::OP_BIT_OR, Variant::OP_BIT_XOR, Variant::OP_SHIFT_LEFT, Variant::OP_SHIFT_RIGHT };
					bool is_bit_validated = false;
					for (int bi3 = 0; bi3 < 5; bi3++) {
						if (Variant::get_validated_operator_evaluator(bit_ops[bi3], Variant::INT, Variant::INT) == p_fn->_operator_funcs_ptr[oi]) {
							is_bit_validated = true;
							break;
						}
					}
					if (is_bit_validated) {
						const int dslot = is_stack_word(p_code[insn.ip + 3]) ? slot_of(p_code[insn.ip + 3]) : -1;
						bool bit_ok = dslot >= 0 && dslot != info.counter_slot && dslot != info.to_slot;
						for (int bi2 = 1; bi2 <= 2 && bit_ok; bi2++) {
							const int bw = p_code[insn.ip + bi2];
							if (is_stack_word(bw) && slot_of(bw) == info.to_slot) {
								bit_ok = false;
							}
						}
						if (bit_ok) {
							handled_dsts.push_back(dslot);
							continue;
						}
					}
				}
			}
			if (elig_op) {
				if (rec.dst == info.counter_slot || rec.dst == info.to_slot) {
					reject = true;
					break;
				}
				elig.push_back(rec);
			} else {
				other_insns.push_back(j);
				if (insn_refs_slot(j, info.counter_slot) || insn_refs_slot(j, info.to_slot)) {
					reject = true;
					break;
				}
			}
		}
		if (reject) {
			continue;
		}
		HashMap<int, int> cand_ret;
		HashSet<int> cand_bad;
		for (int ei = 0; elig.size() > ei; ei++) {
			const int refs[3] = { elig[ei].a, elig[ei].b, elig[ei].dst };
			for (int ri = 0; 3 > ri; ri++) {
				const int s = refs[ri];
				if (s == info.counter_slot || s == info.to_slot) {
					continue;
				}
				if (GDScriptFunction::FIXED_ADDRESSES_MAX > s) {
					cand_bad.insert(s);
					continue;
				}
				auto cit = cand_ret.find(s);
				if (!cit) {
					cand_ret.insert(s, elig[ei].ret);
				} else if (cit->value != elig[ei].ret) {
					cand_bad.insert(s);
				}
			}
		}
		const auto is_elig_temp = [&](int p_t) {
			if (0 > p_t || cand_bad.has(p_t) || !cand_ret.find(p_t)) {
				return false;
			}
			bool is_dst = false;
			for (int ei2 = 0; elig.size() > ei2; ei2++) {
				if (elig[ei2].dst == p_t) {
					is_dst = true;
					break;
				}
			}
			if (!is_dst) {
				return false;
			}
			for (int ai2 = 0; assigns.size() > ai2; ai2++) {
				if (assigns[ai2].dst == p_t) {
					return false;
				}
			}
			for (int oi3 = 0; other_insns.size() > oi3; oi3++) {
				if (insn_refs_slot(other_insns[oi3], p_t)) {
					return false;
				}
			}
			return true;
		};
		for (int ai2 = 0; assigns.size() > ai2; ai2++) {
			const int s = assigns[ai2].dst;
			const int t = assigns[ai2].src;
			if (0 > s) {
				continue;
			}
			if (s == info.counter_slot || s == info.to_slot) {
				continue;
			}
			if (GDScriptFunction::FIXED_ADDRESSES_MAX > s) {
				cand_bad.insert(s);
				continue;
			}
			if (is_elig_temp(t)) {
				auto tit = cand_ret.find(t);
				const int tret = tit->value;
				auto cit2 = cand_ret.find(s);
				if (!cit2) {
					cand_ret.insert(s, tret);
				} else if (cit2->value != tret) {
					cand_bad.insert(s);
				}
			} else {
				cand_bad.insert(s);
			}
		}
		for (int ai2 = 0; assigns.size() > ai2; ai2++) {
			const int s = assigns[ai2].src;
			if (0 > s || !cand_ret.find(s)) {
				continue;
			}
			if (info.iterate_ip >= assigns[ai2].ip) {
				cand_bad.insert(s);
			}
		}
		for (int ci2 = 0; calls.size() > ci2; ci2++) {
			const bool plain_call = calls[ci2].opcode == GDScriptFunction::OPCODE_CALL || calls[ci2].opcode == GDScriptFunction::OPCODE_CALL_RETURN || calls[ci2].opcode == GDScriptFunction::OPCODE_CALL_ASYNC;
			const int danger_lo = plain_call ? calls[ci2].argc : 0;
			for (int k = danger_lo; calls[ci2].count > k; k++) {
				const int w = p_code[calls[ci2].ip + 2 + k];
				if (is_stack_word(w)) {
					cand_bad.insert(slot_of(w));
				}
			}
		}
		for (const KeyValue<int, int> &E : cand_ret) {
			const int s = E.key;
			bool handled_dst = false;
			for (int hd = 0; handled_dsts.size() > hd; hd++) {
				if (handled_dsts[hd] == s) {
					handled_dst = true;
					break;
				}
			}
			if (handled_dst) {
				continue;
			}
			if (cand_bad.has(s)) {
				continue;
			}
			bool bad = false;
			for (int oi2 = 0; other_insns.size() > oi2 && !bad; oi2++) {
				if (insn_refs_slot(other_insns[oi2], s)) {
					const LiftInsn &oinsn = p_pre.insns[other_insns[oi2]];
					if (oinsn.opcode == GDScriptFunction::OPCODE_ASSIGN && oinsn.ip > info.iterate_ip && slot_of(p_code[oinsn.ip + 1]) != s) {
						continue;
					}
					bad = true;
				}
			}
			if (bad || int(in_states[ci * stack_size + s]) != E.value) {
				continue;
			}
			info.accumulators.push_back(Pair<int, int>(s, E.value));
		}
		for (int ai = 0; info.accumulators.size() > ai; ai++) {
			for (int aj = ai + 1; info.accumulators.size() > aj; aj++) {
				if (info.accumulators[ai].first > info.accumulators[aj].first) {
					const Pair<int, int> tmp = info.accumulators[ai];
					info.accumulators.write[ai] = info.accumulators[aj];
					info.accumulators.write[aj] = tmp;
				}
			}
		}
		if (temp_slot >= 0) {
			bool temp_is_cand = false;
			for (int ai = 0; info.accumulators.size() > ai; ai++) {
				if (info.accumulators[ai].first == temp_slot) {
					temp_is_cand = true;
					break;
				}
			}
			if (temp_is_cand) {
				continue;
			}
		}
		info.loop_id = r_out.size();
		r_out.insert(cip, info);
	}
	if (p_typed_out) {
		p_typed_out->clear();
		bool has_lambda = false;
		for (int i = 0; n > i; i++) {
			if (p_pre.insns[i].opcode == GDScriptFunction::OPCODE_CREATE_LAMBDA || p_pre.insns[i].opcode == GDScriptFunction::OPCODE_CREATE_SELF_LAMBDA) {
				has_lambda = true;
				break;
			}
		}
		if (!has_lambda) {
			GDScript *owner_script = p_fn->get_script();
			if (owner_script && owner_script->get_lambda_info().has(p_fn)) {
				has_lambda = true;
			}
		}
		if (!has_lambda) {
			HashSet<int> loop_slots;
			for (const KeyValue<int, PromotedLoopInfo> &E : r_out) {
				const int lslots[6] = { E.value.counter_slot, E.value.iter_slot, E.value.to_slot, E.value.step_slot, E.value.cont_slot, E.value.from_slot };
				for (int li = 0; 6 > li; li++) {
					if (lslots[li] >= 0) {
						loop_slots.insert(lslots[li]);
					}
				}
				for (int ai = 0; E.value.accumulators.size() > ai; ai++) {
					loop_slots.insert(E.value.accumulators[ai].first);
				}
			}
			GDScriptMIRJIT *jit = GDScriptMIRJIT::get_singleton();
			GDScriptMIRJIT::Entry *fb_entry = jit ? jit->find_entry(p_fn) : nullptr;
			const auto insn_defines = [&](int p_idx, int p_slot) {
				const LiftInsn &insn = p_pre.insns[p_idx];
				const int op = insn.opcode;
				const int ip = insn.ip;
				if (op == GDScriptFunction::OPCODE_CONSTRUCT || op == GDScriptFunction::OPCODE_CONSTRUCT_VALIDATED) {
					const int ccnt = p_code[ip + 1];
					return ccnt >= 0 && p_code[ip + 1 + ccnt] == p_slot;
				}
				if (op == GDScriptFunction::OPCODE_ASSIGN || op == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN || op == GDScriptFunction::OPCODE_ASSIGN_NULL || op == GDScriptFunction::OPCODE_ASSIGN_TRUE || op == GDScriptFunction::OPCODE_ASSIGN_FALSE || op == GDScriptFunction::OPCODE_ASSIGN_TYPED_ARRAY || op == GDScriptFunction::OPCODE_ASSIGN_TYPED_DICTIONARY || op == GDScriptFunction::OPCODE_ASSIGN_TYPED_NATIVE || op == GDScriptFunction::OPCODE_ASSIGN_TYPED_SCRIPT || op == GDScriptFunction::OPCODE_TYPE_ADJUST_INT || op == GDScriptFunction::OPCODE_TYPE_ADJUST_FLOAT) {
					return p_code[ip + 1] == p_slot;
				}
				if (op == GDScriptFunction::OPCODE_OPERATOR || op == GDScriptFunction::OPCODE_OPERATOR_VALIDATED || op == GDScriptFunction::OPCODE_GET_KEYED) {
					return p_code[ip + 3] == p_slot;
				}
				if (op == GDScriptFunction::OPCODE_GET_NAMED || op == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED) {
					return p_code[ip + 2] == p_slot;
				}
				if (op == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE) {
					return p_code[ip + 1] == p_slot || p_code[ip + 5] == p_slot;
				}
				if (op == GDScriptFunction::OPCODE_ITERATE_RANGE) {
					return p_code[ip + 4] == p_slot;
				}
				if (op == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT || op == GDScriptFunction::OPCODE_ITERATE_INT) {
					return p_code[ip + 1] == p_slot || p_code[ip + 3] == p_slot;
				}
				if (op == GDScriptFunction::OPCODE_ITERATE_BEGIN_ARRAY) {
					return p_code[ip + 1] == p_slot || p_code[ip + 3] == p_slot;
				}
				if (op == GDScriptFunction::OPCODE_CALL_RETURN || op == GDScriptFunction::OPCODE_CALL_ASYNC) {
					const int ic = p_code[ip + 1];
					const int ac = ic >= 0 ? p_code[ip + 2 + ic] : -1;
					return ac >= 0 && p_code[ip + 2 + ac + 1] == p_slot;
				}
				return false;
			};
			for (int s = GDScriptFunction::FIXED_ADDRESSES_MAX; stack_size > s; s++) {
				if (loop_slots.has(s)) {
					continue;
				}
				int slot_type = 0;
				bool bad = false;
				for (int j = 0; n > j && !bad; j++) {
					if (!insn_refs_slot(j, s)) {
						continue;
					}
					const LiftInsn &insn = p_pre.insns[j];
					const bool is_def = insn_defines(j, s);
					const bool is_adjust = insn.opcode == GDScriptFunction::OPCODE_TYPE_ADJUST_INT || insn.opcode == GDScriptFunction::OPCODE_TYPE_ADJUST_FLOAT;
					if (!is_def || is_adjust) {
						const int t = int(in_states[j * stack_size + s]);
						if (t == 0 || (slot_type && slot_type != t)) {
							bad = true;
							break;
						}
						slot_type = t;
					}
					if (is_def) {
						const int t = int(out_states[j * stack_size + s]);
						if (t == 0 || (slot_type && slot_type != t)) {
							bad = true;
							break;
						}
						slot_type = t;
					}
					if (fb_entry && slot_type) {
						const int dom = feedback_dominant(fb_entry, insn.ip);
						const int dom_typed = int(slot_type_to_variant(slot_type));
						if (dom >= 0 && dom != dom_typed) {
							bad = true;
						}
					}
				}
				if (!bad && slot_type >= 1 && 17 >= slot_type) {
					p_typed_out->insert(s, slot_type);
				}
			}
		}
	}
}

static uint8_t fixed_slot_mask_for_prescan(const int *p_code, const LiftPrescan &p_pre) {
	uint8_t mask = 0;
	const auto hit = [&](const LiftInsn &p_insn, int p_off) {
		if (p_off <= 0 || p_off >= p_insn.incr) {
			return;
		}
		const int w = p_code[p_insn.ip + p_off];
		if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
			const int slot = w & GDScriptFunction::ADDR_MASK;
			if (slot >= 0 && slot < GDScriptFunction::FIXED_ADDRESSES_MAX) {
				mask |= uint8_t(1u << slot);
			}
		}
	};
	for (int i = 0; p_pre.insn_count > i; i++) {
		const LiftInsn &insn = p_pre.insns[i];
		const int op = insn.opcode;
		if (is_jump_if_op(op)) {
			hit(insn, 1);
			continue;
		}
		const int toff = jump_target_offset(op);
		if (toff > 0 && (is_iterate(op) || is_iterate_begin(op))) {
			for (int k = 1; toff > k; k++) {
				hit(insn, k);
			}
			continue;
		}
		switch (GDScriptFunction::Opcode(op)) {
			case GDScriptFunction::OPCODE_JUMP:
			case GDScriptFunction::OPCODE_LINE:
			case GDScriptFunction::OPCODE_JUMP_TO_DEF_ARGUMENT:
			case GDScriptFunction::OPCODE_END:
			case GDScriptFunction::OPCODE_BREAKPOINT:
				break;
			case GDScriptFunction::OPCODE_OPERATOR:
			case GDScriptFunction::OPCODE_OPERATOR_VALIDATED:
				hit(insn, 1);
				hit(insn, 2);
				hit(insn, 3);
				break;
			case GDScriptFunction::OPCODE_TYPE_TEST_BUILTIN:
			case GDScriptFunction::OPCODE_TYPE_TEST_ARRAY:
			case GDScriptFunction::OPCODE_TYPE_TEST_DICTIONARY:
			case GDScriptFunction::OPCODE_TYPE_TEST_NATIVE:
			case GDScriptFunction::OPCODE_TYPE_TEST_SCRIPT:
			case GDScriptFunction::OPCODE_SET_NAMED:
			case GDScriptFunction::OPCODE_SET_NAMED_VALIDATED:
			case GDScriptFunction::OPCODE_GET_NAMED:
			case GDScriptFunction::OPCODE_GET_NAMED_VALIDATED:
			case GDScriptFunction::OPCODE_SET_STATIC_VARIABLE:
			case GDScriptFunction::OPCODE_GET_STATIC_VARIABLE:
			case GDScriptFunction::OPCODE_ASSIGN:
			case GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN:
			case GDScriptFunction::OPCODE_ASSIGN_TYPED_ARRAY:
			case GDScriptFunction::OPCODE_ASSIGN_TYPED_DICTIONARY:
			case GDScriptFunction::OPCODE_ASSIGN_TYPED_NATIVE:
			case GDScriptFunction::OPCODE_ASSIGN_TYPED_SCRIPT:
			case GDScriptFunction::OPCODE_CAST_TO_BUILTIN:
			case GDScriptFunction::OPCODE_CAST_TO_NATIVE:
			case GDScriptFunction::OPCODE_CAST_TO_SCRIPT:
				hit(insn, 1);
				hit(insn, 2);
				break;
			case GDScriptFunction::OPCODE_SET_KEYED:
			case GDScriptFunction::OPCODE_SET_KEYED_VALIDATED:
			case GDScriptFunction::OPCODE_SET_INDEXED_VALIDATED:
			case GDScriptFunction::OPCODE_GET_KEYED:
			case GDScriptFunction::OPCODE_GET_KEYED_VALIDATED:
			case GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED:
				hit(insn, 1);
				hit(insn, 2);
				hit(insn, 3);
				break;
			case GDScriptFunction::OPCODE_SET_MEMBER:
			case GDScriptFunction::OPCODE_GET_MEMBER:
			case GDScriptFunction::OPCODE_ASSIGN_NULL:
			case GDScriptFunction::OPCODE_ASSIGN_TRUE:
			case GDScriptFunction::OPCODE_ASSIGN_FALSE:
			case GDScriptFunction::OPCODE_RETURN:
			case GDScriptFunction::OPCODE_RETURN_TYPED_BUILTIN:
			case GDScriptFunction::OPCODE_RETURN_TYPED_ARRAY:
			case GDScriptFunction::OPCODE_RETURN_TYPED_DICTIONARY:
			case GDScriptFunction::OPCODE_RETURN_TYPED_NATIVE:
			case GDScriptFunction::OPCODE_RETURN_TYPED_SCRIPT:
			case GDScriptFunction::OPCODE_STORE_GLOBAL:
			case GDScriptFunction::OPCODE_STORE_NAMED_GLOBAL:
			case GDScriptFunction::OPCODE_ASSERT:
			case GDScriptFunction::OPCODE_AWAIT:
			case GDScriptFunction::OPCODE_AWAIT_RESUME:
				hit(insn, 1);
				break;
			case GDScriptFunction::OPCODE_CONSTRUCT:
			case GDScriptFunction::OPCODE_CONSTRUCT_VALIDATED: {
				if (insn.incr > 2) {
					const int ccnt = p_code[insn.ip + 1];
					if (ccnt >= 1 && 1 + ccnt < insn.incr) {
						hit(insn, 1 + ccnt);
						for (int k = 2; ccnt >= k; k++) {
							hit(insn, k);
						}
					}
				}
				break;
			}
			case GDScriptFunction::OPCODE_CONSTRUCT_ARRAY:
			case GDScriptFunction::OPCODE_CONSTRUCT_TYPED_ARRAY:
			case GDScriptFunction::OPCODE_CONSTRUCT_DICTIONARY:
			case GDScriptFunction::OPCODE_CONSTRUCT_TYPED_DICTIONARY:
			case GDScriptFunction::OPCODE_CALL:
			case GDScriptFunction::OPCODE_CALL_RETURN:
			case GDScriptFunction::OPCODE_CALL_ASYNC:
			case GDScriptFunction::OPCODE_CALL_UTILITY:
			case GDScriptFunction::OPCODE_CALL_UTILITY_VALIDATED:
			case GDScriptFunction::OPCODE_CALL_GDSCRIPT_UTILITY:
			case GDScriptFunction::OPCODE_CALL_BUILTIN_TYPE_VALIDATED:
			case GDScriptFunction::OPCODE_CALL_SELF_BASE:
			case GDScriptFunction::OPCODE_CALL_METHOD_BIND:
			case GDScriptFunction::OPCODE_CALL_METHOD_BIND_RET:
			case GDScriptFunction::OPCODE_CALL_BUILTIN_STATIC:
			case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC:
			case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC_VALIDATED_RETURN:
			case GDScriptFunction::OPCODE_CALL_NATIVE_STATIC_VALIDATED_NO_RETURN:
			case GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_RETURN:
			case GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN:
			case GDScriptFunction::OPCODE_CREATE_LAMBDA:
			case GDScriptFunction::OPCODE_CREATE_SELF_LAMBDA: {
				if (insn.incr > 2) {
					const int ccnt = p_code[insn.ip + 1];
					const int last = ccnt + 1;
					for (int k = 2; last >= k; k++) {
						hit(insn, k);
					}
				}
				break;
			}
			default: {
				const bool type_adjust = is_in_range(op, GDScriptFunction::OPCODE_TYPE_ADJUST_BOOL, GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_VECTOR4_ARRAY);
				if (type_adjust) {
					hit(insn, 1);
				} else {
					for (int k = 1; insn.incr > k; k++) {
						hit(insn, k);
					}
				}
				break;
			}
		}
	}
	return mask;
}

namespace {

struct LiftBuild;

// One eligible direct self-call site in the expanded inlining tree of
// the top-level function being lifted. block_reg is the MIR_T_BLK
// register (allocated by MIR_ALLOCA at the top-level entry) holding
// that site's JITInlineBlock frame.
struct InlineSiteDesc {
	GDScriptFunction *caller = nullptr;
	GDScriptFunction *target = nullptr;
	GDScriptMIRJIT::Entry *target_entry = nullptr;
	int ip = 0;
	int name_idx = 0;
	int argc = 0;
	int dst_word = 0;
	int result_type = -1;
	int64_t guard_kind = 0;
	int depth = 0;
	MIR_reg_t block_reg = 0;
	int64_t block_size = 0;
};
// One eligible outlined direct-call site (CALL/CALL_RETURN/CALL_ASYNC
// with SELF base and acyclic target, see try_outline). import_item
// binds the target's generated code via MIR_load_external at native
// generation; block_reg holds the callee JITInlineBlock frame.
struct OutlinedSiteDesc {
	GDScriptFunction *caller = nullptr;
	GDScriptFunction *target = nullptr;
	GDScriptMIRJIT::Entry *target_entry = nullptr;
	int ip = 0;
	int opcode = 0;
	int name_idx = 0;
	int argc = 0;
	int dst_word = -1;
	int result_type = -1;
	bool per_invocation = false;
	MIR_item_t import_item = nullptr;
	MIR_reg_t block_reg = 0;
	int64_t block_size = 0;
};

// Emission state for one body (the top-level function or one inlined
// expansion). err3_label is where handled-error results (dispatch
// return 3) go: the top-level epilogue, or the inline finish label
// for inlined bodies. Dispatch failures in inlined bodies branch to
// per-instruction stubs (recorded in stubs as (callee ip, label)) that
// the enclosing site emission turns into InlineDeoptResume blocks; at
// the top level they branch straight to LiftBuild::deopt_label.
struct BodyEmit {
	LiftBuild *build = nullptr;
	GDScriptFunction *fn = nullptr;
	GDScriptMIRJIT::Entry *entry = nullptr;
	GDScriptMIRJIT::TierData *tier_data = nullptr;
	const int *code = nullptr;
	const LiftPrescan *prescan = nullptr;
	MIR_reg_t ctx_reg = 0;
	MIR_label_t err3_label = nullptr;
	bool is_top = false;
	int self_depth = 0;
	GDScriptMIRJIT::TierMode tier = GDScriptMIRJIT::TierMode::Tier1;
	HashMap<int, int> typed_slots;
	HashMap<int, uint16_t> struct_comp_masks;
	HashMap<int, uint16_t> struct_dirty_masks;
	bool typed_active = false;
	bool unbox_active = false;
	HashMap<GDScriptFunction *, int> *expansion_stack = nullptr;
	MIR_reg_t stack_reg = 0;
	bool stack_ready = false;
	MIR_reg_t flag_reg = 0;
	bool flag_ready = false;
	HashMap<int, PromotedLoopInfo> promo_loops;
	HashMap<int, ContainerCache> container_caches;
	HashMap<int, MIR_reg_t> osr_counter_regs;
	HashSet<int> osr_cache_skip;
	HashMap<int, MIR_label_t> osr_resume_labels;
	PromotedState *promo = nullptr;
	Vector<MIR_label_t> labels;
	struct Stub {
		int ip = 0;
		MIR_label_t label = nullptr;
	};
	Vector<Stub> stubs;
};

struct LiftBuild {
	int reg_name_counter = 0;
	jmp_buf jmp;
	char error_buf[512] = {};
	MIR_context_t ctx = nullptr;
	MIR_module_t module = nullptr;
	MIR_item_t func_item = nullptr;
	MIR_item_t proto_item = nullptr;
	MIR_item_t import_item = nullptr;
	MIR_item_t callee_proto_item = nullptr;
	MIR_item_t vassign_proto_item = nullptr;
	MIR_item_t self_import_item = nullptr;
	MIR_item_t class_import_item = nullptr;
	MIR_item_t vassign_import_item = nullptr;
	MIR_item_t vdtor_import_item = nullptr;
	MIR_item_t feedback_miss_proto_item = nullptr;
	MIR_item_t feedback_miss_import_item = nullptr;
	MIR_item_t string_add_proto_item = nullptr;
	MIR_item_t string_add_import_item = nullptr;
	MIR_item_t vec2_rotated_proto_item = nullptr;
	MIR_item_t vec2_rotated_import_item = nullptr;
	MIR_item_t vec_sqrtf_proto_item = nullptr;
	MIR_item_t vec_sqrtf_import_item = nullptr;
	MIR_item_t bind_call_proto_item = nullptr;
	MIR_item_t bind_call_import_item = nullptr;
	MIR_reg_t bind_arg_reg = 0;
	MIR_item_t variant_hash_import_item = nullptr;
	MIR_item_t dict_capacity_import_item = nullptr;
	MIR_item_t string_equal_import_item = nullptr;
	MIR_item_t dict_set_missing_import_item = nullptr;
	MIR_item_t string_length_import_item = nullptr;
	MIR_item_t array_size_import_item = nullptr;
	MIR_item_t dict_size_import_item = nullptr;
	MIR_item_t array_or_dict_size_import_item = nullptr;
	MIR_item_t set_try_proto_item = nullptr;
	MIR_item_t array_try_set_import_item = nullptr;
	MIR_item_t dict_try_set_import_item = nullptr;
	MIR_item_t array_set_guard_import_item = nullptr;
	MIR_item_t dict_set_guard_import_item = nullptr;
	MIR_item_t util_proto_none_d = nullptr;
	MIR_item_t util_proto_none_i = nullptr;
	MIR_item_t util_proto_d_d = nullptr;
	MIR_item_t util_proto_d_i = nullptr;
	MIR_item_t util_proto_dd_d = nullptr;
	MIR_item_t util_proto_dd_i = nullptr;
	MIR_item_t util_proto_ddd_d = nullptr;
	MIR_item_t util_proto_d5_d = nullptr;
	MIR_item_t util_proto_i_i = nullptr;
	MIR_item_t util_proto_ii_i = nullptr;
	MIR_item_t util_proto_iii_i = nullptr;
	MIR_item_t util_proto_di_i = nullptr;
	MIR_item_t util_proto_poly1_i = nullptr;
	MIR_item_t util_proto_poly3_i = nullptr;
	HashMap<String, MIR_item_t> direct_imports;
	MIR_item_t method_proto_item = nullptr;
	MIR_item_t validated_builtin_proto_item = nullptr;
	MIR_item_t from_angle_proto_item = nullptr;
	MIR_item_t from_angle_import_item = nullptr;
	MIR_item_t color_from_hsv_proto_item = nullptr;
	MIR_item_t color_from_hsv_import_item = nullptr;
	MIR_item_t string_chr_import_item = nullptr;
	MIR_item_t indexed_get_import_item = nullptr;
	MIR_item_t indexed_set_import_item = nullptr;
	MIR_item_t string_format_import_item = nullptr;
	MIR_item_t validated_op_import_item = nullptr;
	MIR_item_t named_get_validated_import_item = nullptr;
	MIR_item_t named_set_validated_import_item = nullptr;
	MIR_item_t named_get_import_item = nullptr;
	MIR_item_t named_set_import_item = nullptr;
	MIR_item_t named_proto_item = nullptr;
	MIR_item_t ensure_struct_proto_item = nullptr;
	HashMap<int, MIR_alias_t> stack_slot_aliases;
	MIR_item_t inline_dynamic_proto_item = nullptr;
	MIR_item_t inline_dynamic_guard_proto_item = nullptr;
	bool prop_cache_used = false;
	MIR_item_t get_member_import_item = nullptr;
	MIR_item_t set_member_import_item = nullptr;
	MIR_item_t tri_proto_item = nullptr;
	MIR_item_t str_value_import_item = nullptr;
	MIR_item_t op_proto_item = nullptr;
	MIR_item_t op_import_item = nullptr;
	MIR_item_t osr_import_item = nullptr;
	MIR_label_t osr_entry_label = nullptr;
	MIR_label_t osr_deopt_label = nullptr;
	MIR_reg_t walk_reg = 0;
	MIR_reg_t walk_key_reg = 0;
	MIR_reg_t dict_magic_reg = 0;
	MIR_reg_t dict_kind_reg = 0;
	MIR_reg_t dict_tmp_reg = 0;
	MIR_label_t epilogue_label = nullptr;
	MIR_label_t deopt_label = nullptr;
	MIR_reg_t ctx_reg = 0;
	MIR_reg_t res_reg = 0;
	MIR_reg_t t0_reg = 0;
	MIR_reg_t t1_reg = 0;
	MIR_reg_t stack_reg = 0;
	MIR_reg_t tag_reg = 0;
	MIR_reg_t zero_reg = 0;
	MIR_reg_t ia_reg = 0;
	MIR_reg_t ib_reg = 0;
	MIR_reg_t da_reg = 0;
	MIR_reg_t db_reg = 0;
	MIR_reg_t dc_reg = 0;
	MIR_reg_t dd_reg = 0;
	MIR_reg_t de_reg = 0;
	MIR_reg_t df_reg = 0;
	MIR_reg_t str_ptr_reg = 0;
	MIR_reg_t fa_reg = 0;
	MIR_reg_t fb_reg = 0;
	MIR_reg_t fc_reg = 0;
	MIR_reg_t fd_reg = 0;
	MIR_reg_t fe_reg = 0;
	MIR_reg_t ff_reg = 0;
	MIR_reg_t fg_reg = 0;
	MIR_reg_t fh_reg = 0;
	MIR_reg_t outlined_depth_ptr_reg = 0;
	PromotedState *top_promo = nullptr;
	HashMap<GDScriptFunction *, HashSet<int>> temp_skip_cache;
	Vector<OutlinedSiteDesc> outlined_sites;
	Vector<InlineSiteDesc> sites;
	GDScriptMIRJIT::TierData *tier_data = nullptr;
};

thread_local LiftBuild *lift_tls = nullptr;

// 2dog: libmir callbacks must never return and clang enforces it, so crash when no trap can unwind.
void MIR_NO_RETURN mir_lift_error_throw(MIR_error_type_t p_type, const char *p_fmt, ...) {
	// Nested errors (e.g. from MIR_finish cleanup on a half-built ctx)
	// must not format %s args: libmir can pass pointers into freed
	// state (curr_func after module teardown). Longjmp straight out.
	static thread_local int lift_error_depth = 0;
	if (lift_error_depth > 0) {
		if (lift_tls) {
			longjmp(lift_tls->jmp, 1);
		}
		CRASH_NOW_MSG("Nested libmir error outside a trap.");
	}
	lift_error_depth++;
	char buf[512];
	va_list ap;
	va_start(ap, p_fmt);
	vsnprintf(buf, sizeof(buf), p_fmt, ap);
	va_end(ap);
	lift_error_depth--;
	buf[sizeof(buf) - 1] = 0;
	if (lift_tls) {
		size_t n = 0;
		while (buf[n] != 0) {
			if (n + 1 >= sizeof(lift_tls->error_buf)) {
				break;
			}
			lift_tls->error_buf[n] = buf[n];
			n++;
		}
		lift_tls->error_buf[n] = 0;
		longjmp(lift_tls->jmp, 1);
	}
	if (std::getenv("GODOT_GDSCRIPT_MIR_JIT_TRACE")) {
		fprintf(stderr, "GDScript MIR JIT lift: libmir error %d: %s\n", int(p_type), buf);
	}
	CRASH_NOW_MSG(vformat("libmir error outside a trap: %s", buf));
}

} // namespace

HashSet<int> compute_temp_skip_set(const Vector<int> &p_temp_slots, const int *p_code, const LiftPrescan &p_pre) {
	HashSet<int> temps;
	for (int ti = 0; p_temp_slots.size() > ti; ti++) {
		temps.insert(p_temp_slots[ti]);
	}
	HashSet<int> result;
	if (temps.is_empty() || !p_code) {
		return result;
	}
	const int n = p_pre.insn_count;
	Vector<int> block_starts;
	for (int li = 0; p_pre.leader_count > li; li++) {
		const int ii = find_insn(p_pre.insns, n, p_pre.leaders[li]);
		if (ii >= 0) {
			block_starts.push_back(ii);
		}
	}
	const int nb = block_starts.size();
	if (nb == 0) {
		return result;
	}
	Vector<int> insn_block;
	insn_block.resize(n);
	for (int bi = 0; nb > bi; bi++) {
		const int end_i = nb > bi + 1 ? block_starts[bi + 1] : n;
		for (int ii = block_starts[bi]; end_i > ii; ii++) {
			insn_block.write[ii] = bi;
		}
	}
	const auto block_of_ip = [&](int p_ip) {
		const int ii = find_insn(p_pre.insns, n, p_ip);
		return ii >= 0 ? insn_block[ii] : -1;
	};
	Vector<Vector<int>> succs;
	Vector<Vector<int>> preds;
	succs.resize(nb);
	preds.resize(nb);
	for (int bi = 0; nb > bi; bi++) {
		const int end_i = nb > bi + 1 ? block_starts[bi + 1] : n;
		for (int ii = block_starts[bi]; end_i > ii; ii++) {
			const LiftInsn &insn = p_pre.insns[ii];
			const int toff = jump_target_offset(insn.opcode);
			if (toff >= 0) {
				const int tb = block_of_ip(p_code[insn.ip + toff]);
				if (tb >= 0) {
					succs.write[bi].push_back(tb);
				}
			}
			if (insn.opcode == GDScriptFunction::OPCODE_JUMP_TO_DEF_ARGUMENT) {
				for (int d = 0; p_pre.def_target_count > d; d++) {
					const int tb = block_of_ip(p_pre.def_targets[d]);
					if (tb >= 0) {
						succs.write[bi].push_back(tb);
					}
				}
			}
		}
		const int last_op = p_pre.insns[end_i - 1].opcode;
		if (nb > bi + 1 && last_op != GDScriptFunction::OPCODE_JUMP && !is_return_op(last_op) && last_op != GDScriptFunction::OPCODE_END && last_op != GDScriptFunction::OPCODE_JUMP_TO_DEF_ARGUMENT) {
			succs.write[bi].push_back(bi + 1);
		}
	}
	for (int bi = 0; nb > bi; bi++) {
		for (int si = 0; succs[bi].size() > si; si++) {
			preds.write[succs[bi][si]].push_back(bi);
		}
	}
	const auto slot_is_temp_word = [&](int p_word) {
		return addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK && temps.has(p_word & GDScriptFunction::ADDR_MASK);
	};
	const auto process_insn = [&](const LiftInsn &p_insn, HashSet<int> &p_cur, HashSet<int> *p_bad) {
		const int op = p_insn.opcode;
		const int ip = p_insn.ip;
		const auto use_word = [&](int p_word) {
			if (slot_is_temp_word(p_word) && p_bad && !p_cur.has(p_word & GDScriptFunction::ADDR_MASK)) {
				p_bad->insert(p_word & GDScriptFunction::ADDR_MASK);
			}
		};
		const auto def_word = [&](int p_word) {
			if (slot_is_temp_word(p_word)) {
				p_cur.insert(p_word & GDScriptFunction::ADDR_MASK);
			}
		};
		const auto use_all = [&]() {
			for (int k = 1; p_insn.incr > k; k++) {
				use_word(p_code[ip + k]);
			}
		};
		if (op == GDScriptFunction::OPCODE_OPERATOR_VALIDATED) {
			use_word(p_code[ip + 1]);
			use_word(p_code[ip + 2]);
			def_word(p_code[ip + 3]);
		} else if (op == GDScriptFunction::OPCODE_OPERATOR) {
			use_word(p_code[ip + 2]);
			use_word(p_code[ip + 3]);
			def_word(p_code[ip + 1]);
		} else if (op == GDScriptFunction::OPCODE_ASSIGN) {
			use_word(p_code[ip + 2]);
			def_word(p_code[ip + 1]);
		} else if (op == GDScriptFunction::OPCODE_ASSIGN_NULL || op == GDScriptFunction::OPCODE_ASSIGN_TRUE || op == GDScriptFunction::OPCODE_ASSIGN_FALSE) {
			def_word(p_code[ip + 1]);
		} else if (op == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN) {
			use_word(p_code[ip + 2]);
			def_word(p_code[ip + 1]);
		} else if (is_in_range(op, GDScriptFunction::OPCODE_TYPE_ADJUST_BOOL, GDScriptFunction::OPCODE_TYPE_ADJUST_PACKED_VECTOR4_ARRAY)) {
			use_word(p_code[ip + 1]);
			def_word(p_code[ip + 1]);
		} else if (op == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE) {
			use_word(p_code[ip + 2]);
			use_word(p_code[ip + 3]);
			use_word(p_code[ip + 4]);
			def_word(p_code[ip + 1]);
			def_word(p_code[ip + 5]);
		} else if (op == GDScriptFunction::OPCODE_ITERATE_RANGE) {
			use_word(p_code[ip + 1]);
			use_word(p_code[ip + 2]);
			use_word(p_code[ip + 3]);
			def_word(p_code[ip + 1]);
			def_word(p_code[ip + 4]);
		} else if (op == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT) {
			use_word(p_code[ip + 2]);
			def_word(p_code[ip + 1]);
			def_word(p_code[ip + 3]);
		} else if (op == GDScriptFunction::OPCODE_ITERATE_INT) {
			use_word(p_code[ip + 1]);
			use_word(p_code[ip + 2]);
			def_word(p_code[ip + 1]);
			def_word(p_code[ip + 3]);
		} else if (op == GDScriptFunction::OPCODE_CALL_SELF_BASE || op == GDScriptFunction::OPCODE_CALL || op == GDScriptFunction::OPCODE_CALL_RETURN || op == GDScriptFunction::OPCODE_CALL_ASYNC) {
			const int icount = p_code[ip + 1];
			const int argc_off = ip + 2 + icount;
			bool parsed = icount >= 0 && p_insn.incr > argc_off - ip + 1;
			const int argc = parsed ? p_code[argc_off] : -1;
			if (!parsed || 0 > argc || argc > icount) {
				use_all();
			} else {
				for (int ai = 0; argc > ai; ai++) {
					use_word(p_code[ip + 2 + ai]);
				}
				if (op == GDScriptFunction::OPCODE_CALL_SELF_BASE) {
					if (icount > argc) {
						def_word(p_code[ip + 2 + argc]);
					}
				} else if (op != GDScriptFunction::OPCODE_CALL && icount > argc + 1) {
					def_word(p_code[ip + 2 + argc + 1]);
				}
			}
		} else {
			use_all();
		}
	};
	Vector<HashSet<int>> in_sets;
	Vector<HashSet<int>> out_sets;
	in_sets.resize(nb);
	out_sets.resize(nb);
	for (int bi = 0; nb > bi; bi++) {
		out_sets.write[bi] = temps;
		if (bi > 0) {
			in_sets.write[bi] = temps;
		}
	}
	for (int round = 0; nb + 2 > round; round++) {
		bool changed = false;
		for (int bi = 0; nb > bi; bi++) {
			HashSet<int> new_in;
			if (bi > 0) {
				bool first_pred = true;
				for (int pi = 0; preds[bi].size() > pi; pi++) {
					const HashSet<int> &po = out_sets[preds[bi][pi]];
					if (first_pred) {
						new_in = po;
						first_pred = false;
					} else {
						Vector<int> erase_list;
						for (const int &t : new_in) {
							if (!po.has(t)) {
								erase_list.push_back(t);
							}
						}
						for (int ei = 0; erase_list.size() > ei; ei++) {
							new_in.erase(erase_list[ei]);
						}
					}
				}
				if (first_pred) {
					new_in = temps;
				}
			}
			HashSet<int> cur;
			for (const int &t : new_in) {
				cur.insert(t);
			}
			const int end_i = nb > bi + 1 ? block_starts[bi + 1] : n;
			for (int ii = block_starts[bi]; end_i > ii; ii++) {
				process_insn(p_pre.insns[ii], cur, nullptr);
			}
			if (new_in.size() != in_sets[bi].size() || cur.size() != out_sets[bi].size()) {
				changed = true;
			} else {
				for (const int &t : cur) {
					if (!out_sets[bi].has(t)) {
						changed = true;
						break;
					}
				}
			}
			in_sets.write[bi] = new_in;
			out_sets.write[bi] = cur;
		}
		if (!changed) {
			break;
		}
	}
	HashSet<int> bad;
	for (int bi = 0; nb > bi; bi++) {
		HashSet<int> cur;
		for (const int &t : in_sets[bi]) {
			cur.insert(t);
		}
		const int end_i = nb > bi + 1 ? block_starts[bi + 1] : n;
		for (int ii = block_starts[bi]; end_i > ii; ii++) {
			process_insn(p_pre.insns[ii], cur, &bad);
		}
	}
	for (const int &t : temps) {
		if (!bad.has(t)) {
			result.insert(t);
		}
	}
	return result;
}

// 2dog: MSVC does not finish optimizing this 9,600-line function. It only builds MIR, so leave it unoptimized.
#if defined(_MSC_VER) && !defined(__clang__)
#pragma optimize("", off)
#endif
bool GDScriptMIRJIT::build_libmir(GDScriptFunction *p_fn, Entry &p_entry, TierMode p_tier) {
	LiftBuild *prev_lift_tls = lift_tls;
	TierData &td = p_entry.tier_data(p_tier);
	td.shadow_constants.clear();
	td.call_arg_lists.clear();
	td.outlined_calls.clear();
	td.inline_site_count = 0;
	if (p_tier == TierMode::Tier1) {
		p_entry.mir_built = false;
		p_entry.state = State::Building;
	}
	const auto fail = [&](const String &p_reason) {
		if (std::getenv("GODOT_GDSCRIPT_MIR_JIT_TRACE")) {
			fprintf(stderr, "[build-fail] %s: %s\n", String(p_fn->get_name()).utf8().get_data(), p_reason.utf8().get_data());
			fflush(stderr);
		}
		td.shadow_constants.clear();
		td.call_arg_lists.clear();
		td.outlined_calls.clear();
		td.inline_site_count = 0;
		if (p_tier == TierMode::Tier2) {
			p_entry.tier2_state.store(3, std::memory_order_release);
			p_entry.tier2_blacklisted.store(true, std::memory_order_release);
			p_entry.tier2_mir_ctx = nullptr;
			p_entry.tier2_module = nullptr;
			p_entry.tier2_func_item = nullptr;
			p_entry.tier2_code = nullptr;
			return false;
		}
		p_entry.state = State::Unsupported;
		p_entry.unsupported_reason = p_reason;
		p_entry.mir_built = false;
		p_entry.mir_ctx = nullptr;
		p_entry.module = nullptr;
		p_entry.func_item = nullptr;
		p_entry.dispatch_proto = nullptr;
		p_entry.code = nullptr;
		return false;
	};
	if (!p_fn || !p_fn->_code_ptr || !(p_fn->_code_size > 0)) {
		return fail("missing bytecode");
	}
	const int *code = p_fn->_code_ptr;
	const int code_size = p_fn->_code_size;

	LiftPrescan top_prescan;
	String prescan_reason;
	if (!prescan_code(p_fn->_code_ptr, p_fn->_code_size, p_fn->_default_arg_ptr, p_fn->_default_arg_count, top_prescan, prescan_reason)) {
		return fail(prescan_reason.is_empty() ? String("prescan failed") : prescan_reason);
	}
	(void)code_size;

	// Build the libmir representation under a setjmp/longjmp trap, the
	// same pattern as emit_native in gdscript_jit_mirlib.cpp. Build
	// state lives in the heap LiftBuild so values read on the trap path
	// are not clobbered registers.
	LiftBuild *build = memnew(LiftBuild);
	build->tier_data = &td;
	build->ctx = (MIR_context_t)gdjit_mir_init_ctx();
	if (!build->ctx) {
		if (build->top_promo) {
			memdelete(build->top_promo);
			build->top_promo = nullptr;
		}
		memdelete(build);
		free_prescan(top_prescan);
		return fail("MIR_init failed");
	}
	MIR_set_error_func(build->ctx, &mir_lift_error_throw);
	lift_tls = build;
	if (setjmp(build->jmp) != 0) {
		lift_tls = prev_lift_tls;
		String err(build->error_buf);
		MIR_context_t dead_ctx = build->ctx;
		if (build->top_promo) {
			memdelete(build->top_promo);
			build->top_promo = nullptr;
		}
		memdelete(build);
		free_prescan(top_prescan);
		// Intentionally leak dead_ctx: MIR_finish on a half-built ctx
		// dereferences freed curr_func state and crashes in the error
		// formatter. Traps are rare (validation errors) and the ctx is
		// small; leaking beats crashing. See mir_error_throw depth guard.
		(void)dead_ctx;
		return fail(err.is_empty() ? String("libmir error") : err);
	}
	const int module_id = counter++;
	MIR_context_t ctx = build->ctx;
	String module_name = "gdjit_" + itos(module_id);
	CharString module_cstr = module_name.utf8();
	build->module = MIR_new_module(ctx, module_cstr.get_data());

	MIR_type_t dispatch_res[] = { MIR_T_I64 };
	MIR_var_t dispatch_args[] = {
		{ MIR_T_P, "ctx", 0 },
		{ MIR_T_I64, "kind", 0 },
		{ MIR_T_I64, "args_id", 0 },
		{ MIR_T_I64, "ip", 0 },
		{ MIR_T_I64, "extra", 0 },
		{ MIR_T_I64, "extra2", 0 },
	};
	build->proto_item = MIR_new_proto_arr(ctx, "gdjit_dispatch_proto", 1, dispatch_res, 6, dispatch_args);
	build->import_item = MIR_new_import(ctx, "gdjit_dispatch");
	MIR_type_t callee_res[] = { MIR_T_I64 };
	MIR_var_t callee_args[] = { { MIR_T_I64, "ctx", 0 } };
	build->callee_proto_item = MIR_new_proto_arr(ctx, "gdjit_callee_proto", 1, callee_res, 1, callee_args);
	MIR_var_t vassign_args[] = { { MIR_T_I64, "dst", 0 }, { MIR_T_I64, "src", 0 } };
	build->vassign_proto_item = MIR_new_proto_arr(ctx, "gdjit_vassign_proto", 1, callee_res, 2, vassign_args);
	build->self_import_item = MIR_new_import(ctx, "gdjit_self_assign");
	build->class_import_item = MIR_new_import(ctx, "gdjit_class_assign");
	build->vassign_import_item = MIR_new_import(ctx, "gdjit_variant_assign");
	build->vdtor_import_item = MIR_new_import(ctx, "gdjit_variant_dtor");
	MIR_var_t miss_args[] = { { MIR_T_I64, "ctx", 0 }, { MIR_T_I64, "ip", 0 } };
	build->feedback_miss_proto_item = MIR_new_proto_arr(ctx, "gdjit_feedback_miss_proto", 1, callee_res, 2, miss_args);
	build->feedback_miss_import_item = MIR_new_import(ctx, "gdjit_feedback_miss");
	MIR_var_t sadd_args[] = { { MIR_T_I64, "dst", 0 }, { MIR_T_I64, "a", 0 }, { MIR_T_I64, "b", 0 } };
	build->string_add_proto_item = MIR_new_proto_arr(ctx, "gdjit_string_add_proto", 1, callee_res, 3, sadd_args);
	build->string_add_import_item = MIR_new_import(ctx, "gdjit_string_add");
	MIR_var_t rot_args[] = { { MIR_T_I64, "dst", 0 }, { MIR_T_I64, "base", 0 }, { MIR_T_D, "angle", 0 } };
	build->vec2_rotated_proto_item = MIR_new_proto_arr(ctx, "gdjit_vec2_rotated_proto", 1, callee_res, 3, rot_args);
	build->vec2_rotated_import_item = MIR_new_import(ctx, "gdjit_vec2_rotated");
	{
		MIR_type_t sqrt_res[] = { MIR_T_F };
		MIR_var_t sqrt_args[] = { { MIR_T_F, "x", 0 } };
		build->vec_sqrtf_proto_item = MIR_new_proto_arr(ctx, "gdjit_vec_sqrtf_proto", 1, sqrt_res, 1, sqrt_args);
		build->vec_sqrtf_import_item = MIR_new_import(ctx, "gdjit_vec_sqrtf");
	}
	MIR_var_t bind_args[] = { { MIR_T_I64, "method", 0 }, { MIR_T_I64, "receiver", 0 }, { MIR_T_I64, "args", 0 }, { MIR_T_I64, "argc", 0 }, { MIR_T_I64, "dst", 0 } };
	build->bind_call_proto_item = MIR_new_proto_arr(ctx, "gdjit_bind_call_proto", 1, callee_res, 5, bind_args);
	build->bind_call_import_item = MIR_new_import(ctx, "gdjit_validated_bind_call");
	build->variant_hash_import_item = MIR_new_import(ctx, "gdjit_variant_hash");
	build->dict_capacity_import_item = MIR_new_import(ctx, "gdjit_dict_capacity");
	build->string_equal_import_item = MIR_new_import(ctx, "gdjit_string_equal");
	build->dict_set_missing_import_item = MIR_new_import(ctx, "gdjit_dict_set_missing");
	build->string_length_import_item = MIR_new_import(ctx, "gdjit_string_length");
	build->array_size_import_item = MIR_new_import(ctx, "gdjit_array_size");
	build->dict_size_import_item = MIR_new_import(ctx, "gdjit_dict_size");
	build->array_or_dict_size_import_item = MIR_new_import(ctx, "gdjit_array_or_dict_size");
	MIR_var_t try_set_args[] = { { MIR_T_I64, "base", 0 }, { MIR_T_I64, "index", 0 }, { MIR_T_I64, "value", 0 } };
	build->set_try_proto_item = MIR_new_proto_arr(ctx, "gdjit_set_try_proto", 1, callee_res, 3, try_set_args);
	build->array_try_set_import_item = MIR_new_import(ctx, "gdjit_array_try_set");
	build->dict_try_set_import_item = MIR_new_import(ctx, "gdjit_dict_try_set");
	build->array_set_guard_import_item = MIR_new_import(ctx, "gdjit_array_set_guard");
	build->dict_set_guard_import_item = MIR_new_import(ctx, "gdjit_dict_set_guard");
	{
		MIR_type_t ures_d[] = { MIR_T_D };
		MIR_type_t ures_i[] = { MIR_T_I64 };
		MIR_var_t ua_dummy[] = { { MIR_T_I64, "unused", 0 } };
		MIR_var_t ua_d[] = { { MIR_T_D, "x", 0 } };
		MIR_var_t ua_dd[] = { { MIR_T_D, "a", 0 }, { MIR_T_D, "b", 0 } };
		MIR_var_t ua_ddd[] = { { MIR_T_D, "a", 0 }, { MIR_T_D, "b", 0 }, { MIR_T_D, "c", 0 } };
		MIR_var_t ua_d5[] = { { MIR_T_D, "a", 0 }, { MIR_T_D, "b", 0 }, { MIR_T_D, "c", 0 }, { MIR_T_D, "d", 0 }, { MIR_T_D, "e", 0 } };
		MIR_var_t ua_i[] = { { MIR_T_I64, "x", 0 } };
		MIR_var_t ua_ii[] = { { MIR_T_I64, "a", 0 }, { MIR_T_I64, "b", 0 } };
		MIR_var_t ua_iii[] = { { MIR_T_I64, "a", 0 }, { MIR_T_I64, "b", 0 }, { MIR_T_I64, "c", 0 } };
		MIR_var_t ua_di[] = { { MIR_T_D, "a", 0 }, { MIR_T_I64, "b", 0 } };
		MIR_var_t ua_poly1[] = { { MIR_T_I64, "dst", 0 }, { MIR_T_I64, "a", 0 } };
		MIR_var_t ua_poly3[] = { { MIR_T_I64, "dst", 0 }, { MIR_T_I64, "a", 0 }, { MIR_T_I64, "b", 0 }, { MIR_T_I64, "c", 0 } };
		build->util_proto_none_d = MIR_new_proto_arr(ctx, "u_none_d", 1, ures_d, 0, ua_dummy);
		build->util_proto_none_i = MIR_new_proto_arr(ctx, "u_none_i", 1, ures_i, 0, ua_dummy);
		build->util_proto_d_d = MIR_new_proto_arr(ctx, "u_d_d", 1, ures_d, 1, ua_d);
		build->util_proto_d_i = MIR_new_proto_arr(ctx, "u_d_i", 1, ures_i, 1, ua_d);
		build->util_proto_dd_d = MIR_new_proto_arr(ctx, "u_dd_d", 1, ures_d, 2, ua_dd);
		build->util_proto_dd_i = MIR_new_proto_arr(ctx, "u_dd_i", 1, ures_i, 2, ua_dd);
		build->util_proto_ddd_d = MIR_new_proto_arr(ctx, "u_ddd_d", 1, ures_d, 3, ua_ddd);
		build->util_proto_d5_d = MIR_new_proto_arr(ctx, "u_d5_d", 1, ures_d, 5, ua_d5);
		build->util_proto_i_i = MIR_new_proto_arr(ctx, "u_i_i", 1, ures_i, 1, ua_i);
		build->util_proto_ii_i = MIR_new_proto_arr(ctx, "u_ii_i", 1, ures_i, 2, ua_ii);
		build->util_proto_iii_i = MIR_new_proto_arr(ctx, "u_iii_i", 1, ures_i, 3, ua_iii);
		build->util_proto_di_i = MIR_new_proto_arr(ctx, "u_di_i", 1, ures_i, 2, ua_di);
		build->util_proto_poly1_i = MIR_new_proto_arr(ctx, "u_poly1_i", 1, ures_i, 2, ua_poly1);
		build->util_proto_poly3_i = MIR_new_proto_arr(ctx, "u_poly3_i", 1, ures_i, 4, ua_poly3);
	}
	MIR_var_t method_args[] = {
		{ MIR_T_I64, "dst", 0 }, { MIR_T_I64, "base", 0 },
		{ MIR_T_I64, "a0", 0 }, { MIR_T_I64, "a1", 0 }, { MIR_T_I64, "a2", 0 }
	};
	build->method_proto_item = MIR_new_proto_arr(ctx, "gdjit_method_proto", 1, callee_res, 5, method_args);
	MIR_var_t vbm_args[] = {
		{ MIR_T_I64, "dst", 0 }, { MIR_T_I64, "base", 0 },
		{ MIR_T_I64, "a0", 0 }, { MIR_T_I64, "a1", 0 }, { MIR_T_I64, "a2", 0 },
		{ MIR_T_I64, "a3", 0 }, { MIR_T_I64, "argc", 0 }, { MIR_T_I64, "fn", 0 }
	};
	build->validated_builtin_proto_item = MIR_new_proto_arr(ctx, "gdjit_vbm_proto", 1, callee_res, 8, vbm_args);
	MIR_var_t from_angle_args[] = { { MIR_T_I64, "dst", 0 }, { MIR_T_D, "angle", 0 } };
	build->from_angle_proto_item = MIR_new_proto_arr(ctx, "gdjit_from_angle_proto", 1, callee_res, 2, from_angle_args);
	build->from_angle_import_item = MIR_new_import(ctx, "gdjit_vec2_from_angle");
	MIR_var_t color_hsv_args[] = {
		{ MIR_T_I64, "dst", 0 }, { MIR_T_D, "h", 0 }, { MIR_T_D, "s", 0 },
		{ MIR_T_D, "v", 0 }, { MIR_T_D, "a", 0 }
	};
	build->color_from_hsv_proto_item = MIR_new_proto_arr(ctx, "gdjit_color_hsv_proto", 1, callee_res, 5, color_hsv_args);
	build->color_from_hsv_import_item = MIR_new_import(ctx, "gdjit_color_from_hsv");
	build->string_chr_import_item = MIR_new_import(ctx, "gdjit_string_chr");
	build->indexed_get_import_item = MIR_new_import(ctx, "gdjit_indexed_get");
	build->indexed_set_import_item = MIR_new_import(ctx, "gdjit_indexed_set");
	MIR_var_t tri_args[] = { { MIR_T_I64, "a0", 0 }, { MIR_T_I64, "a1", 0 }, { MIR_T_I64, "a2", 0 } };
	build->tri_proto_item = MIR_new_proto_arr(ctx, "gdjit_tri_proto", 1, callee_res, 3, tri_args);
	build->string_format_import_item = MIR_new_import(ctx, "gdjit_string_format");
	build->validated_op_import_item = MIR_new_import(ctx, "gdjit_validated_op");
	build->named_get_validated_import_item = MIR_new_import(ctx, "gdjit_named_get_validated");
	build->named_set_validated_import_item = MIR_new_import(ctx, "gdjit_named_set_validated");
	build->named_get_import_item = MIR_new_import(ctx, "gdjit_named_get");
	build->named_set_import_item = MIR_new_import(ctx, "gdjit_named_set");
	MIR_var_t named_args[] = {
		{ MIR_T_I64, "a0", 0 }, { MIR_T_I64, "a1", 0 }, { MIR_T_I64, "a2", 0 },
		{ MIR_T_I64, "a3", 0 }, { MIR_T_I64, "a4", 0 }
	};
	build->named_proto_item = MIR_new_proto_arr(ctx, "gdjit_named_proto", 1, callee_res, 5, named_args);
	MIR_var_t ensure_struct_args[] = { { MIR_T_I64, "slot", 0 }, { MIR_T_I64, "type", 0 } };
	build->ensure_struct_proto_item = MIR_new_proto_arr(ctx, "gdjit_ensure_struct_proto", 1, callee_res, 2, ensure_struct_args);
	MIR_var_t inline_dyn_args[] = {
		{ MIR_T_I64, "ctx", 0 }, { MIR_T_I64, "args_id", 0 }, { MIR_T_I64, "target", 0 },
		{ MIR_T_I64, "block", 0 }, { MIR_T_I64, "base", 0 }, { MIR_T_I64, "name", 0 }
	};
	build->inline_dynamic_proto_item = MIR_new_proto_arr(ctx, "gdjit_inline_dyn_proto", 1, callee_res, 6, inline_dyn_args);
	MIR_var_t inline_dyn_guard_args[] = {
		{ MIR_T_I64, "block", 0 }, { MIR_T_I64, "base", 0 }, { MIR_T_I64, "target", 0 }, { MIR_T_I64, "name", 0 }
	};
	build->inline_dynamic_guard_proto_item = MIR_new_proto_arr(ctx, "gdjit_inline_dyn_guard_proto", 1, callee_res, 4, inline_dyn_guard_args);
	build->get_member_import_item = MIR_new_import(ctx, "gdjit_get_member");
	build->set_member_import_item = MIR_new_import(ctx, "gdjit_set_member");
	build->str_value_import_item = MIR_new_import(ctx, "gdjit_str_value");
	MIR_var_t op_args[] = { { MIR_T_I64, "dst", 0 }, { MIR_T_I64, "a", 0 }, { MIR_T_I64, "b", 0 }, { MIR_T_I64, "op", 0 } };
	build->op_proto_item = MIR_new_proto_arr(ctx, "gdjit_op_proto", 1, callee_res, 4, op_args);
	build->op_import_item = MIR_new_import(ctx, "gdjit_variant_operator");
	build->osr_import_item = MIR_new_import(ctx, "gdjit_loop_osr");

	MIR_type_t func_res[] = { MIR_T_I64 };
	MIR_var_t func_args[] = { { MIR_T_P, "ctx", 0 } };
	String func_name = "gdjit_func_" + itos(module_id);
	CharString func_cstr = func_name.utf8();
	build->func_item = MIR_new_func_arr(ctx, func_cstr.get_data(), 1, func_res, 1, func_args);
	MIR_func_t func = MIR_get_item_func(ctx, build->func_item);

	build->ctx_reg = MIR_reg(ctx, "ctx", func);
	build->res_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "res");
	build->t0_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "t0");
	build->t1_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "t1");
	build->stack_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "stackp");
	build->zero_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "zero");
	build->tag_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "tag");
	build->ia_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "ia");
	build->ib_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "ib");
	build->bind_arg_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "bindarg");
	build->walk_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "walk");
	build->walk_key_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "walkkey");
	build->dict_magic_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "dictmagic");
	build->dict_kind_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "dictkind");
	build->dict_tmp_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "dicttmp");
	build->da_reg = MIR_new_func_reg(ctx, func, MIR_T_D, "da");
	build->db_reg = MIR_new_func_reg(ctx, func, MIR_T_D, "db");
	build->dc_reg = MIR_new_func_reg(ctx, func, MIR_T_D, "dc");
	build->dd_reg = MIR_new_func_reg(ctx, func, MIR_T_D, "dd");
	build->de_reg = MIR_new_func_reg(ctx, func, MIR_T_D, "de");
	build->df_reg = MIR_new_func_reg(ctx, func, MIR_T_D, "df");
	build->str_ptr_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "strptr");
	build->fa_reg = MIR_new_func_reg(ctx, func, MIR_T_F, "fa");
	build->fb_reg = MIR_new_func_reg(ctx, func, MIR_T_F, "fb");
	build->fc_reg = MIR_new_func_reg(ctx, func, MIR_T_F, "fc");
	build->fd_reg = MIR_new_func_reg(ctx, func, MIR_T_F, "fd");
	build->fe_reg = MIR_new_func_reg(ctx, func, MIR_T_F, "fe");
	build->ff_reg = MIR_new_func_reg(ctx, func, MIR_T_F, "ff");
	build->fg_reg = MIR_new_func_reg(ctx, func, MIR_T_F, "fg");
	build->fh_reg = MIR_new_func_reg(ctx, func, MIR_T_F, "fh");
	build->outlined_depth_ptr_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, "outdepthp");

	build->epilogue_label = MIR_new_label(ctx);
	build->deopt_label = MIR_new_label(ctx);
	build->osr_deopt_label = MIR_new_label(ctx);

	if (p_tier == TierMode::Tier2) {
		p_entry.tier2_mir_ctx = (void *)ctx;
		p_entry.tier2_module = (void *)build->module;
		p_entry.tier2_func_item = (void *)build->func_item;
	} else {
		p_entry.mir_ctx = (void *)ctx;
		p_entry.module = (void *)build->module;
		p_entry.func_item = (void *)build->func_item;
		p_entry.dispatch_proto = (void *)build->proto_item;
	}

	const auto get_label_for = [](const BodyEmit &p_body, int p_ip) {
		const LiftPrescan *pre = p_body.prescan;
		int lo = 0;
		int hi = pre->leader_count - 1;
		while (hi >= lo) {
			const int mid = lo + (hi - lo) / 2;
			if (pre->leaders[mid] == p_ip) {
				return p_body.labels[mid];
			}
			if (p_ip > pre->leaders[mid]) {
				lo = mid + 1;
			} else {
				hi = mid - 1;
			}
		}
		return p_body.labels[0];
	};
	const auto append_insn = [build](MIR_insn_t p_insn) {
		MIR_append_insn(build->ctx, build->func_item, p_insn);
	};
	const auto stack_slot_alias = [build](int p_slot) -> MIR_alias_t {
		MIR_alias_t *found = build->stack_slot_aliases.getptr(p_slot);
		if (found) {
			return *found;
		}
		const String name = "gdjit_stack_slot_" + itos(p_slot);
		const CharString cname = name.utf8();
		const MIR_alias_t id = MIR_alias(build->ctx, cname.get_data());
		build->stack_slot_aliases.insert(p_slot, id);
		return id;
	};
	const auto stack_mem_op = [build, &stack_slot_alias](MIR_type_t p_type, int64_t p_disp, MIR_reg_t p_base, int p_slot) -> MIR_op_t {
		return MIR_new_alias_mem_op(build->ctx, p_type, p_disp, p_base, 0, MIR_scale_t(1), stack_slot_alias(p_slot), 0);
	};
	const auto promo_struct_store_slot_shared = [&append_insn, build, func, &stack_slot_alias, &stack_mem_op](PromotedState *p_pr, int p_slot, int p_ty, MIR_reg_t p_stack) {
		if (!p_pr || !slot_type_is_struct(p_ty)) {
			return;
		}
		const FastProbe &probe = fast_probe();
		const int64_t vs = int64_t(sizeof(Variant));
		const int ncomp = slot_type_component_count(p_ty);
		const int64_t comp_size = slot_type_component_size(p_ty);
		bool any = false;
		for (int ci = 0; ci < ncomp; ci++) {
			if (promo_vec_reg_map(p_pr, ci)->find(p_slot)) {
				any = true;
				break;
			}
		}
		if (!any) {
			return;
		}
		append_insn(MIR_new_insn(build->ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(p_slot) * vs + int64_t(probe.type_off), p_stack, p_slot), MIR_new_int_op(build->ctx, int64_t(slot_type_to_variant(p_ty)))));
		MIR_reg_t base_reg = p_stack;
		int64_t base_off = int64_t(p_slot) * vs + int64_t(probe.int_data_off);
		if (slot_type_is_pointer_struct(p_ty)) {
			base_reg = MIR_new_func_reg(build->ctx, func, MIR_T_I64, (String("sptrw_") + itos(build->reg_name_counter++)).utf8().get_data());
			append_insn(MIR_new_insn(build->ctx, MIR_MOV, MIR_new_reg_op(build->ctx, base_reg), stack_mem_op(MIR_T_I64, base_off, p_stack, p_slot)));
			base_off = 0;
		}
		const MIR_alias_t comp_alias = base_reg == p_stack ? stack_slot_alias(p_slot) : 0;
		for (int ci = 0; ci < ncomp; ci++) {
			auto it = promo_vec_reg_map(p_pr, ci)->find(p_slot);
			if (!it || !promo_component_dirty(p_pr, p_slot, ci)) {
				continue;
			}
			jit_emit_component_store(build->ctx, build->func_item, base_reg, base_off + int64_t(ci) * comp_size, it->value, p_ty, comp_alias);
		}
	};
	const auto promo_struct_load_slot_shared = [&append_insn, build, func, &stack_slot_alias, &stack_mem_op](PromotedState *p_pr, int p_slot, int p_ty, MIR_reg_t p_stack) {
		if (!p_pr || !slot_type_is_struct(p_ty)) {
			return;
		}
		const FastProbe &probe = fast_probe();
		const int64_t vs = int64_t(sizeof(Variant));
		const int ncomp = slot_type_component_count(p_ty);
		const int64_t comp_size = slot_type_component_size(p_ty);
		MIR_reg_t base_reg = p_stack;
		int64_t base_off = int64_t(p_slot) * vs + int64_t(probe.int_data_off);
		if (slot_type_is_pointer_struct(p_ty)) {
			base_reg = MIR_new_func_reg(build->ctx, func, MIR_T_I64, (String("sptrr_") + itos(build->reg_name_counter++)).utf8().get_data());
			append_insn(MIR_new_insn(build->ctx, MIR_MOV, MIR_new_reg_op(build->ctx, base_reg), stack_mem_op(MIR_T_I64, base_off, p_stack, p_slot)));
			base_off = 0;
		}
		const MIR_alias_t comp_alias = base_reg == p_stack ? stack_slot_alias(p_slot) : 0;
		for (int ci = 0; ci < ncomp; ci++) {
			auto it = promo_vec_reg_map(p_pr, ci)->find(p_slot);
			if (!it) {
				continue;
			}
			jit_emit_component_load(build->ctx, build->func_item, it->value, base_reg, base_off + int64_t(ci) * comp_size, p_ty, comp_alias);
		}
	};
	const auto emit_dispatch_imm = [&append_insn, build](MIR_reg_t p_ctx_reg, int64_t p_kind, int64_t p_args_id, int64_t p_ip, int64_t p_extra, int64_t p_extra2) {
		append_insn(MIR_new_call_insn(build->ctx, size_t(9),
				MIR_new_ref_op(build->ctx, build->proto_item),
				MIR_new_ref_op(build->ctx, build->import_item),
				MIR_new_reg_op(build->ctx, build->res_reg),
				MIR_new_reg_op(build->ctx, p_ctx_reg),
				MIR_new_int_op(build->ctx, p_kind),
				MIR_new_int_op(build->ctx, p_args_id),
				MIR_new_int_op(build->ctx, p_ip),
				MIR_new_int_op(build->ctx, p_extra),
				MIR_new_int_op(build->ctx, p_extra2)));
	};
	static_assert(sizeof(Ref<GDScript>) == sizeof(void *), "Ref layout");
	const auto emit_native_script_guard = [&append_insn, build](MIR_reg_t p_ctx_reg, MIR_label_t p_normal, int64_t p_expected) {
		const MIR_context_t ctx = build->ctx;
		append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, instance)), p_ctx_reg, 0, MIR_scale_t(1))));
		append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, p_normal), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
		append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(GDScriptInstance, script)), build->tag_reg, 0, MIR_scale_t(1))));
		append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, p_expected)));
		append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, p_normal), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
	};
	const auto emit_dispatch_block = [&append_insn, build](MIR_reg_t p_ctx_reg, int64_t p_kind, int64_t p_args_id, int64_t p_ip, int64_t p_extra, MIR_reg_t p_block_reg) {
		append_insn(MIR_new_call_insn(build->ctx, size_t(9),
				MIR_new_ref_op(build->ctx, build->proto_item),
				MIR_new_ref_op(build->ctx, build->import_item),
				MIR_new_reg_op(build->ctx, build->res_reg),
				MIR_new_reg_op(build->ctx, p_ctx_reg),
				MIR_new_int_op(build->ctx, p_kind),
				MIR_new_int_op(build->ctx, p_args_id),
				MIR_new_int_op(build->ctx, p_ip),
				MIR_new_int_op(build->ctx, p_extra),
				MIR_new_reg_op(build->ctx, p_block_reg)));
	};
	const auto emit_jmp = [&append_insn, build](MIR_label_t p_label) {
		append_insn(MIR_new_insn(build->ctx, MIR_JMP, MIR_new_label_op(build->ctx, p_label)));
	};
	const auto emit_bf = [&append_insn, build](MIR_label_t p_label) {
		append_insn(MIR_new_insn(build->ctx, MIR_BF, MIR_new_label_op(build->ctx, p_label), MIR_new_reg_op(build->ctx, build->res_reg)));
	};
	const auto emit_beq_imm = [&append_insn, build](MIR_label_t p_label, int64_t p_value, MIR_reg_t p_reg) {
		append_insn(MIR_new_insn(build->ctx, MIR_BEQ, MIR_new_label_op(build->ctx, p_label), MIR_new_reg_op(build->ctx, p_reg), MIR_new_int_op(build->ctx, p_value)));
	};
	const auto append_args_for = [](GDScriptMIRJIT::TierData *p_td, const int *p_code, int p_ip, int p_incr) {
		const int args_id = p_td->call_arg_lists.size();
		p_td->call_arg_lists.resize(args_id + 1);
		auto &args = p_td->call_arg_lists.write[args_id];
		args.resize(p_incr - 1);
		for (int k = 0; p_incr - 1 > k; k++) {
			args.write[k] = int32_t(p_code[p_ip + 1 + k]);
		}
		return args_id;
	};
	const auto append_custom_args = [](GDScriptMIRJIT::TierData *p_td, const int32_t *p_vals, int p_count) {
		const int args_id = p_td->call_arg_lists.size();
		p_td->call_arg_lists.resize(args_id + 1);
		auto &args = p_td->call_arg_lists.write[args_id];
		args.resize(p_count);
		for (int k = 0; p_count > k; k++) {
			args.write[k] = p_vals[k];
		}
		return args_id;
	};

	HashMap<GDScriptFunction *, int> expansion_counts;
	expansion_counts.insert(p_fn, 1);
	const auto expansion_count_of = [&](GDScriptFunction *p_fn2) {
		auto it = expansion_counts.find(p_fn2);
		return it ? it->value : 0;
	};
	const auto expansion_inc = [&](GDScriptFunction *p_fn2) {
		auto it = expansion_counts.find(p_fn2);
		if (it) {
			it->value++;
		} else {
			expansion_counts.insert(p_fn2, 1);
		}
	};
	const auto expansion_dec = [&](GDScriptFunction *p_fn2) {
		auto it = expansion_counts.find(p_fn2);
		if (it) {
			it->value--;
			if (0 >= it->value) {
				expansion_counts.erase(p_fn2);
			}
		}
	};

	const auto resolve_member_fn = [](GDScriptFunction *p_caller, int p_name_idx, bool p_super_only, GDScriptFunction *&r_target) {
		r_target = nullptr;
		if (!p_caller || !p_caller->_code_ptr || !p_caller->_global_names_ptr || 0 > p_name_idx || p_name_idx >= p_caller->_global_names_count) {
			return false;
		}
		GDScript *script = p_caller->get_script();
		if (!script) {
			return false;
		}
		const StringName &name = p_caller->_global_names_ptr[p_name_idx];
		if (p_super_only) {
			// Super-call resolution (gdscript_vm.cpp CALL_SELF_BASE):
			// walk the defining script's base chain, never itself.
			while (script->base.ptr()) {
				script = script->base.ptr();
				auto it = script->member_functions.find(name);
				if (it) {
					r_target = it->value;
					return true;
				}
			}
			return false;
		}
		while (script) {
			auto it = script->member_functions.find(name);
			if (it) {
				r_target = it->value;
				return true;
			}
			script = script->base.ptr();
		}
		return false;
	};
	const auto try_inline = [&](GDScriptFunction *p_caller, int p_ip, int p_incr, int p_opcode, InlineSiteDesc &r_desc, LiftPrescan &r_tpre) {
		r_tpre = LiftPrescan();
		if (!p_caller || !p_caller->_code_ptr || !p_caller->_global_names_ptr) {
			return false;
		}
		const int *ccode = p_caller->_code_ptr;
		if (2 > p_incr) {
			return false;
		}
		const int instr_arg_count = ccode[p_ip + 1];
		if (0 > instr_arg_count) {
			return false;
		}
		const int argc_off = p_ip + 2 + instr_arg_count;
		const int name_off = argc_off + 1;
		if (!(p_incr > name_off - p_ip)) {
			return false;
		}
		const int argc = ccode[argc_off];
		const int name_idx = ccode[name_off];
		if (0 > argc || argc >= instr_arg_count) {
			return false;
		}
		if (0 > name_idx || name_idx >= p_caller->_global_names_count) {
			return false;
		}
		const bool is_self_base = p_opcode == GDScriptFunction::OPCODE_CALL_SELF_BASE;
		if (!is_self_base) {
			if (p_opcode != GDScriptFunction::OPCODE_CALL && p_opcode != GDScriptFunction::OPCODE_CALL_RETURN && p_opcode != GDScriptFunction::OPCODE_CALL_ASYNC) {
				return false;
			}
			const int base_word = ccode[p_ip + 2 + argc];
			if (addr_type_of(base_word) != GDScriptFunction::ADDR_TYPE_STACK || (base_word & GDScriptFunction::ADDR_MASK) != GDScriptFunction::ADDR_STACK_SELF) {
				return false;
			}
		}
		GDScriptFunction *target = nullptr;
		if (!resolve_member_fn(p_caller, name_idx, is_self_base, target)) {
			return false;
		}
		// Recursive self-inlining duplicates native prep/finish and the whole
		// child body at every level, bloating recursive functions; let the
		// outlined/self-call path handle recursion with one shared body.
		const bool self_inline = false;
		if (!target || (target == p_caller && !self_inline)) {
			return false;
		}
		// Hot reload replaces cross-script functions while the caller script
		// object survives; keep static inlining within one script ownership unit.
		if (!p_caller->get_script() || !target->get_script() || target->get_script() != p_caller->get_script()) {
			return false;
		}
		if (target->is_static() || target->is_vararg()) {
			return false;
		}
		if (argc != target->get_argument_count()) {
			return false;
		}
		Entry *tentry = nullptr;
		if (self_inline) {
			tentry = &p_entry;
			if (!tentry) {
				return false;
			}
		} else {
			if (!this->ensure_built_unlocked(target)) {
				return false;
			}
			tentry = this->find_entry(target);
			if (!tentry) {
				return false;
			}
		}
		if (!self_inline && expansion_count_of(target) > 0) {
			return false;
		}
		int dst_word = -1;
		if (is_self_base) {
			dst_word = ccode[p_ip + 2 + argc];
		} else if (p_opcode == GDScriptFunction::OPCODE_CALL_RETURN) {
			if (!(instr_arg_count > argc + 1)) {
				return false;
			}
			dst_word = ccode[p_ip + 2 + argc + 1];
		} else if (p_opcode == GDScriptFunction::OPCODE_CALL_ASYNC && instr_arg_count > argc + 1) {
			dst_word = ccode[p_ip + 2 + argc + 1];
		}
		String treason;
		if (!prescan_code(target->_code_ptr, target->_code_size, target->_default_arg_ptr, target->_default_arg_count, r_tpre, treason)) {
			return false;
		}
		r_desc.caller = p_caller;
		r_desc.target = target;
		r_desc.target_entry = tentry;
		r_desc.ip = p_ip;
		r_desc.name_idx = name_idx;
		r_desc.argc = argc;
		r_desc.guard_kind = is_self_base ? JIT_KIND_CALL_SELF_RESOLVE : JIT_KIND_OUTLINED_GUARD;
		r_desc.dst_word = dst_word;
		r_desc.result_type = dominant_return_type(tentry, r_tpre);
		r_desc.block_size = int64_t(sizeof(JITInlineBlock)) + int64_t(sizeof(Variant *)) * int64_t(target->_instruction_args_size) + int64_t(sizeof(Variant)) * int64_t(target->_stack_size);
		return true;
	};

	const auto try_inline_dynamic = [&](GDScriptFunction *p_caller, int p_ip, int p_incr, int p_opcode, InlineSiteDesc &r_desc, LiftPrescan &r_tpre) {
		r_tpre = LiftPrescan();
		if (p_tier != TierMode::Tier2 || !p_caller || !p_caller->_code_ptr || !p_caller->_global_names_ptr) {
			return false;
		}
		Entry *caller_entry = p_caller == p_fn ? &p_entry : this->find_entry(p_caller);
		if (!caller_entry || !caller_entry->feedback) {
			return false;
		}
		if (p_opcode != GDScriptFunction::OPCODE_CALL && p_opcode != GDScriptFunction::OPCODE_CALL_RETURN && p_opcode != GDScriptFunction::OPCODE_CALL_ASYNC) {
			return false;
		}
		const int *ccode = p_caller->_code_ptr;
		if (2 > p_incr) {
			return false;
		}
		const int instr_arg_count = ccode[p_ip + 1];
		if (0 > instr_arg_count) {
			return false;
		}
		const int argc_off = p_ip + 2 + instr_arg_count;
		const int name_off = argc_off + 1;
		if (!(p_incr > name_off - p_ip)) {
			return false;
		}
		const int argc = ccode[argc_off];
		const int name_idx = ccode[name_off];
		if (0 > argc || argc >= instr_arg_count) {
			return false;
		}
		if (0 > name_idx || name_idx >= p_caller->_global_names_count) {
			return false;
		}
		const int base_word = ccode[p_ip + 2 + argc];
		const int base_type = addr_type_of(base_word);
		if (base_type == GDScriptFunction::ADDR_TYPE_STACK) {
			const int base_slot = base_word & GDScriptFunction::ADDR_MASK;
			if (base_slot == GDScriptFunction::ADDR_STACK_SELF || base_slot < 0 || base_slot >= p_caller->_stack_size) {
				return false;
			}
		} else if (base_type == GDScriptFunction::ADDR_TYPE_CONSTANT) {
			const int base_idx = base_word & GDScriptFunction::ADDR_MASK;
			if (!p_caller->_constants_ptr || base_idx < 0 || base_idx >= p_caller->_constant_count) {
				return false;
			}
		} else {
			return false;
		}
		if (p_ip < 0 || p_ip >= caller_entry->feedback_size) {
			return false;
		}
		const SiteFeedback &fb = caller_entry->feedback[p_ip];
		if (fb.call_target_conflict.load(std::memory_order_relaxed)) {
			return false;
		}
		GDScriptFunction *target = (GDScriptFunction *)fb.call_target.load(std::memory_order_relaxed);
		if (!target || target == p_caller || target == p_fn) {
			return false;
		}
		// Disable cross-script dynamic inlining: feedback pointers may be
		// invalidated by hot reload of another script while this caller lives.
		if (!p_caller->get_script() || !target->get_script() || target->get_script() != p_caller->get_script()) {
			return false;
		}
		if (target->is_static() || target->is_vararg()) {
			return false;
		}
		if (argc != target->get_argument_count()) {
			return false;
		}
		if (!this->ensure_built_unlocked(target)) {
			return false;
		}
		Entry *tentry = this->find_entry(target);
		if (!tentry || expansion_count_of(target) > 0) {
			return false;
		}
		int dst_word = -1;
		if (p_opcode == GDScriptFunction::OPCODE_CALL_RETURN) {
			if (!(instr_arg_count > argc + 1)) {
				return false;
			}
			dst_word = ccode[p_ip + 2 + argc + 1];
		} else if (p_opcode == GDScriptFunction::OPCODE_CALL_ASYNC && instr_arg_count > argc + 1) {
			dst_word = ccode[p_ip + 2 + argc + 1];
		}
		String treason;
		if (!prescan_code(target->_code_ptr, target->_code_size, target->_default_arg_ptr, target->_default_arg_count, r_tpre, treason)) {
			return false;
		}
		r_desc.caller = p_caller;
		r_desc.target = target;
		r_desc.target_entry = tentry;
		r_desc.ip = p_ip;
		r_desc.name_idx = name_idx;
		r_desc.argc = argc;
		r_desc.guard_kind = JIT_KIND_DYNAMIC_INLINE_GUARD;
		r_desc.dst_word = dst_word;
		r_desc.result_type = dominant_return_type(tentry, r_tpre);
		r_desc.block_size = int64_t(sizeof(JITInlineBlock)) + int64_t(sizeof(Variant *)) * int64_t(target->_instruction_args_size) + int64_t(sizeof(Variant)) * int64_t(target->_stack_size);
		return true;
	};

	std::function<void(GDScriptFunction *, const LiftPrescan &, int)> collect;
	const auto dfs_reachable = [&resolve_member_fn](GDScriptFunction *p_from, GDScriptFunction *p_goal) {
		HashSet<GDScriptFunction *> visited;
		Vector<GDScriptFunction *> stack;
		Vector<int> depths;
		visited.insert(p_from);
		stack.push_back(p_from);
		depths.push_back(0);
		while (!stack.is_empty()) {
			const int last = stack.size() - 1;
			GDScriptFunction *node = stack[last];
			const int depth = depths[last];
			stack.resize(last);
			depths.resize(last);
			if (depth > 16) {
				continue;
			}
			if (!node->_code_ptr || !node->_global_names_ptr) {
				continue;
			}
			LiftPrescan npre;
			String nreason;
			if (!prescan_code(node->_code_ptr, node->_code_size, node->_default_arg_ptr, node->_default_arg_count, npre, nreason)) {
				continue;
			}
			Vector<GDScriptFunction *> edges;
			const int *ncode = node->_code_ptr;
			for (int ni = 0; npre.insn_count > ni; ni++) {
				const LiftInsn &ninsn = npre.insns[ni];
				GDScriptFunction *et = nullptr;
				if (ninsn.opcode == GDScriptFunction::OPCODE_CALL_SELF_BASE) {
					const int icount = ncode[ninsn.ip + 1];
					if (0 > icount) {
						continue;
					}
					const int name_off = ninsn.ip + 2 + icount + 1;
					if (!(ninsn.incr > name_off - ninsn.ip)) {
						continue;
					}
					resolve_member_fn(node, ncode[name_off], true, et);
				} else if (ninsn.opcode == GDScriptFunction::OPCODE_CALL || ninsn.opcode == GDScriptFunction::OPCODE_CALL_RETURN || ninsn.opcode == GDScriptFunction::OPCODE_CALL_ASYNC) {
					const int icount = ncode[ninsn.ip + 1];
					if (0 > icount) {
						continue;
					}
					const int argc_off = ninsn.ip + 2 + icount;
					const int argc = ncode[argc_off];
					if (0 > argc || argc > icount || !(ninsn.incr > argc_off - ninsn.ip + 1)) {
						continue;
					}
					const int base_word = ncode[ninsn.ip + 2 + argc];
					if (addr_type_of(base_word) != GDScriptFunction::ADDR_TYPE_STACK || (base_word & GDScriptFunction::ADDR_MASK) != GDScriptFunction::ADDR_STACK_SELF) {
						continue;
					}
					resolve_member_fn(node, ncode[argc_off + 1], false, et);
				} else {
					continue;
				}
				if (et) {
					edges.push_back(et);
				}
			}
			free_prescan(npre);
			for (int ei = 0; edges.size() > ei; ei++) {
				if (edges[ei] == p_goal) {
					return true;
				}
			}
			for (int ei = edges.size() - 1; ei >= 0; ei--) {
				GDScriptFunction *e = edges[ei];
				if (!visited.has(e) && 64 > visited.size()) {
					visited.insert(e);
					stack.push_back(e);
					depths.push_back(depth + 1);
				}
			}
		}
		return false;
	};
	const auto try_outline = [&](GDScriptFunction *p_caller, int p_ip, int p_incr, int p_opcode, OutlinedSiteDesc &r_desc) {
		if (p_opcode != GDScriptFunction::OPCODE_CALL && p_opcode != GDScriptFunction::OPCODE_CALL_RETURN && p_opcode != GDScriptFunction::OPCODE_CALL_ASYNC) {
			return false;
		}
		if (!p_caller || !p_caller->_code_ptr || !p_caller->_global_names_ptr) {
			return false;
		}
		const int *ccode = p_caller->_code_ptr;
		const int icount = ccode[p_ip + 1];
		if (0 > icount) {
			return false;
		}
		const int argc_off = p_ip + 2 + icount;
		if (!(p_incr > argc_off - p_ip + 1)) {
			return false;
		}
		const int argc = ccode[argc_off];
		if (0 > argc || argc >= icount) {
			return false;
		}
		const int base_word = ccode[p_ip + 2 + argc];
		if (addr_type_of(base_word) != GDScriptFunction::ADDR_TYPE_STACK || (base_word & GDScriptFunction::ADDR_MASK) != GDScriptFunction::ADDR_STACK_SELF) {
			return false;
		}
		const int name_idx = ccode[argc_off + 1];
		GDScriptFunction *target = nullptr;
		if (!resolve_member_fn(p_caller, name_idx, false, target)) {
			return false;
		}
		if (!target) {
			return false;
		}
		// Keep outlined call specialization within one script ownership unit;
		// another script's hot reload can replace its functions.
		if (!p_caller->get_script() || !target->get_script() || target->get_script() != p_caller->get_script()) {
			return false;
		}
		if (target->is_static() || target->is_vararg()) {
			return false;
		}
		if (argc != target->get_argument_count()) {
			return false;
		}
		Entry *tentry = nullptr;
		if (target == p_caller) {
			tentry = &p_entry;
			if (!tentry) {
				return false;
			}
		} else {
			if (!this->ensure_built_unlocked(target)) {
				return false;
			}
			tentry = this->find_entry(target);
			if (!tentry) {
				return false;
			}
		}
		int dst_word = -1;
		if (p_opcode == GDScriptFunction::OPCODE_CALL_RETURN) {
			if (!(icount > argc + 1)) {
				return false;
			}
			dst_word = ccode[p_ip + 2 + argc + 1];
		} else if (p_opcode == GDScriptFunction::OPCODE_CALL_ASYNC && icount > argc + 1) {
			dst_word = ccode[p_ip + 2 + argc + 1];
		}
		int rt_result = -1;
		if (tentry->feedback) {
			LiftPrescan tpre2;
			String treason2;
			if (prescan_code(target->_code_ptr, target->_code_size, target->_default_arg_ptr, target->_default_arg_count, tpre2, treason2)) {
				rt_result = dominant_return_type(tentry, tpre2);
				free_prescan(tpre2);
			}
		}
		r_desc.per_invocation = target == p_caller || dfs_reachable(target, p_caller);
		r_desc.caller = p_caller;
		r_desc.target = target;
		r_desc.target_entry = tentry;
		r_desc.ip = p_ip;
		r_desc.opcode = p_opcode;
		r_desc.name_idx = name_idx;
		r_desc.argc = argc;
		r_desc.dst_word = dst_word;
		r_desc.result_type = rt_result;
		r_desc.block_size = int64_t(sizeof(JITInlineBlock)) + int64_t(sizeof(Variant *)) * int64_t(target->_instruction_args_size) + int64_t(sizeof(Variant)) * int64_t(target->_stack_size);
		return true;
	};
	// Cap cumulative inline expansion per compiled function. Without this, a
	// binary chain of small functions can produce exponential inline sites and
	// stack frames. Once either budget is exhausted, calls stay ordinary.
	constexpr int64_t MAX_INLINE_INSNS = 4096;
	constexpr int64_t MAX_INLINE_FRAME_BYTES = 128 * 1024;
	int64_t total_inline_insns = 0;
	int64_t total_inline_frame_bytes = 0;
	collect = [&](GDScriptFunction *p_fn2, const LiftPrescan &p_pre, int p_depth) {
		for (int i = 0; p_pre.insn_count > i; i++) {
			const LiftInsn &insn = p_pre.insns[i];
			if (insn.opcode != GDScriptFunction::OPCODE_CALL_SELF_BASE && insn.opcode != GDScriptFunction::OPCODE_CALL && insn.opcode != GDScriptFunction::OPCODE_CALL_RETURN && insn.opcode != GDScriptFunction::OPCODE_CALL_ASYNC) {
				continue;
			}
			InlineSiteDesc desc;
			LiftPrescan tpre;
			bool inlined = false;
			if (try_inline(p_fn2, insn.ip, insn.incr, insn.opcode, desc, tpre) || (insn.opcode != GDScriptFunction::OPCODE_CALL_SELF_BASE && try_inline_dynamic(p_fn2, insn.ip, insn.incr, insn.opcode, desc, tpre))) {
				if (total_inline_insns + int64_t(tpre.insn_count) <= MAX_INLINE_INSNS && total_inline_frame_bytes + desc.block_size <= MAX_INLINE_FRAME_BYTES) {
					total_inline_insns += int64_t(tpre.insn_count);
					total_inline_frame_bytes += desc.block_size;
					const int site_idx = build->sites.size();
					String blk_name = "inlblk_" + itos(site_idx);
					CharString blk_cstr = blk_name.utf8();
					desc.block_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, blk_cstr.get_data());
					desc.depth = p_depth;
					build->sites.push_back(desc);
					td.inline_site_count++;
					expansion_inc(desc.target);
					collect(desc.target, tpre, desc.target == p_fn2 ? p_depth + 1 : 0);
					expansion_dec(desc.target);
					inlined = true;
				}
				free_prescan(tpre);
			}
			if (!inlined && p_fn2 == p_fn && insn.opcode != GDScriptFunction::OPCODE_CALL_SELF_BASE) {
				OutlinedSiteDesc odesc;
				if (try_outline(p_fn2, insn.ip, insn.incr, insn.opcode, odesc)) {
					const int out_idx = build->outlined_sites.size();
					String imp_name = "gdjit_out_" + itos(out_idx);
					CharString imp_cstr = imp_name.utf8();
					odesc.import_item = MIR_new_import(ctx, imp_cstr.get_data());
					String blk_name = "outblk_" + itos(out_idx);
					CharString blk_cstr = blk_name.utf8();
					odesc.block_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, blk_cstr.get_data());
					build->outlined_sites.push_back(odesc);
					GDScriptMIRJIT::OutlinedCall oc;
					oc.target = odesc.target;
					oc.import_name = imp_name;
					td.outlined_calls.push_back(oc);
				}
			}
		}
	};
	collect(p_fn, top_prescan, 0);
	for (int si = 0; build->sites.size() > si; si++) {
		append_insn(MIR_new_insn(ctx, MIR_ALLOCA, MIR_new_reg_op(ctx, build->sites[si].block_reg), MIR_new_int_op(ctx, build->sites[si].block_size)));
	}
	{
		const auto store_static_imm = [&](MIR_reg_t p_block_reg, int64_t p_field_off, int64_t p_imm) {
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, p_imm)));
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITInlineBlock, ctx)) + p_field_off, p_block_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
		};
		const auto store_static_32 = [&](MIR_reg_t p_block_reg, int64_t p_field_off, int64_t p_imm) {
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(offsetof(JITInlineBlock, ctx)) + p_field_off, p_block_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, p_imm)));
		};
		const auto store_static_block_addr = [&](MIR_reg_t p_block_reg, int64_t p_field_off, int64_t p_block_off) {
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, p_block_reg)));
			append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, p_block_off)));
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITInlineBlock, ctx)) + p_field_off, p_block_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
		};
		for (int si = 0; build->sites.size() > si; si++) {
			const InlineSiteDesc &site = build->sites[si];
			const MIR_reg_t br = site.block_reg;
			GDScriptFunction *target = site.target;
			Entry *tentry = site.target_entry;
			store_static_imm(br, int64_t(offsetof(JITCtx, fn)), int64_t(uintptr_t(target)));
			store_static_imm(br, int64_t(offsetof(JITCtx, script)), int64_t(uintptr_t(static_cast<Object *>(target->get_script()))));
			store_static_imm(br, int64_t(offsetof(JITCtx, constants)), int64_t(uintptr_t(target->_constants_ptr)));
			store_static_imm(br, int64_t(offsetof(JITCtx, shadow_constants_vec)), int64_t(uintptr_t(&td.shadow_constants)));
			store_static_imm(br, int64_t(offsetof(JITCtx, call_arg_lists)), int64_t(uintptr_t(&td.call_arg_lists)));
			store_static_imm(br, int64_t(offsetof(JITCtx, call_mf_cache)), 0);
			store_static_32(br, int64_t(offsetof(JITCtx, call_mf_count)), 0);
			store_static_imm(br, int64_t(offsetof(JITCtx, call_native_methods)), 0);
			store_static_32(br, int64_t(offsetof(JITCtx, call_native_count)), 0);
			store_static_imm(br, int64_t(offsetof(JITCtx, prop_cache)), 0);
			store_static_32(br, int64_t(offsetof(JITCtx, prop_cache_count)), 0);
			store_static_imm(br, int64_t(offsetof(JITCtx, entry)), int64_t(uintptr_t(tentry)));
			store_static_imm(br, int64_t(offsetof(JITCtx, owner_entry)), int64_t(uintptr_t(&p_entry)));
			store_static_block_addr(br, int64_t(offsetof(JITCtx, stack)), int64_t(sizeof(JITInlineBlock)) + int64_t(sizeof(Variant *)) * int64_t(target->_instruction_args_size));
			store_static_block_addr(br, int64_t(offsetof(JITCtx, retvalue)), int64_t(offsetof(JITInlineBlock, result)));
			store_static_block_addr(br, int64_t(offsetof(JITCtx, ip_ptr)), int64_t(offsetof(JITInlineBlock, ip)));
			store_static_block_addr(br, int64_t(offsetof(JITCtx, line_ptr)), int64_t(offsetof(JITInlineBlock, line)));
			store_static_block_addr(br, int64_t(offsetof(JITCtx, instruction_args)), int64_t(sizeof(JITInlineBlock)));
			store_static_32(br, int64_t(offsetof(JITCtx, stack_size)), int64_t(target->_stack_size));
		}
	}

	std::function<void(BodyEmit &)> emit_body;
	HashMap<GDScriptFunction *, uint8_t> fixed_slot_masks;
	const auto get_fixed_mask = [&](GDScriptFunction *p_target2) -> uint8_t {
		auto it = fixed_slot_masks.find(p_target2);
		if (it) {
			return it->value;
		}
		uint8_t mask = uint8_t((1u << GDScriptFunction::ADDR_STACK_SELF) | (1u << GDScriptFunction::ADDR_STACK_CLASS));
		LiftPrescan mpre;
		String mreason;
		if (p_target2 && p_target2->_code_ptr && prescan_code(p_target2->_code_ptr, p_target2->_code_size, p_target2->_default_arg_ptr, p_target2->_default_arg_count, mpre, mreason)) {
			mask = fixed_slot_mask_for_prescan(p_target2->_code_ptr, mpre);
			free_prescan(mpre);
		}
		fixed_slot_masks.insert(p_target2, mask);
		return mask;
	};
	// One frame per outlined site per function invocation: recursive calls
	// execute in their own native stack frame, so loop iterations reuse this
	// storage instead of accumulating frames per call.
	for (int oi = 0; build->outlined_sites.size() > oi; oi++) {
		append_insn(MIR_new_insn(ctx, MIR_ALLOCA, MIR_new_reg_op(ctx, build->outlined_sites[oi].block_reg), MIR_new_int_op(ctx, build->outlined_sites[oi].block_size)));
	}
	emit_body = [&](BodyEmit &body) {
		const LiftPrescan *pre = body.prescan;
		{
			GDScriptMIRJIT *jit_single = GDScriptMIRJIT::get_singleton();
			const bool want_typed = body.tier == GDScriptMIRJIT::TierMode::Tier2 && jit_single;
			const bool want_unbox = want_typed && jit_single->unbox_enabled.load(std::memory_order_relaxed);
			const bool want_struct = want_typed && jit_single->struct_enabled.load(std::memory_order_relaxed);
			analyze_promoted_loops(body.fn, body.code, pre, &body.promo_loops, (want_unbox || want_struct) ? &body.typed_slots : nullptr);
			if (want_typed && !body.typed_slots.is_empty()) {
				Vector<int> erase_keys;
				for (const KeyValue<int, int> &kv : body.typed_slots) {
					const bool is_struct = slot_type_is_struct(kv.value);
					if ((is_struct && !want_struct) || (!is_struct && !want_unbox)) {
						erase_keys.push_back(kv.key);
					}
				}
				for (int ki = 0; erase_keys.size() > ki; ki++) {
					body.typed_slots.erase(erase_keys[ki]);
				}
			}
			if (want_typed && want_struct && !body.typed_slots.is_empty()) {
				HashMap<int, uint16_t> masks;
				HashMap<int, uint16_t> dirty_masks;
				HashSet<int> direct_use;
				for (const KeyValue<int, int> &kv : body.typed_slots) {
					if (slot_type_is_struct(kv.value)) {
						masks.insert(kv.key, uint16_t(0));
						dirty_masks.insert(kv.key, uint16_t(0));
					}
				}
				const auto all_mask_of = [](int p_ty) -> uint16_t {
					const int n = slot_type_component_count(p_ty);
					return n >= 16 ? uint16_t(0xffff) : uint16_t((1u << n) - 1u);
				};
				const auto mark_all = [&](int p_slot, bool p_dirty) {
					uint16_t *m = masks.getptr(p_slot);
					if (m) {
						const int ty = body.typed_slots[p_slot];
						const uint16_t all = all_mask_of(ty);
						*m = all;
						if (p_dirty) {
							uint16_t *d = dirty_masks.getptr(p_slot);
							if (d) {
								*d = all;
							}
						}
					}
				};
				const auto mark_comp = [&](int p_slot, int p_comp, bool p_dirty) {
					uint16_t *m = masks.getptr(p_slot);
					if (m && p_comp >= 0 && p_comp < 16) {
						const uint16_t bit = uint16_t(1u << p_comp);
						*m |= bit;
						if (p_dirty) {
							uint16_t *d = dirty_masks.getptr(p_slot);
							if (d) {
								*d |= bit;
							}
						}
					}
				};
				const int *mcode = body.code;
				const int code_size = body.fn->_code_size;
				for (int ii = 0; ii < pre->insn_count; ii++) {
					const LiftInsn &mi = pre->insns[ii];
					const int op = mi.opcode;
					const int ip = mi.ip;
					if (op == GDScriptFunction::OPCODE_LINE) {
						continue;
					}
					if (op == GDScriptFunction::OPCODE_GET_NAMED || op == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED || op == GDScriptFunction::OPCODE_SET_NAMED || op == GDScriptFunction::OPCODE_SET_NAMED_VALIDATED) {
						const int base_w = mcode[ip + 1];
						if (addr_type_of(base_w) == GDScriptFunction::ADDR_TYPE_STACK) {
							const int bs = base_w & GDScriptFunction::ADDR_MASK;
							if (masks.has(bs)) {
								const bool mg = op == GDScriptFunction::OPCODE_GET_NAMED || op == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED;
								const bool mv = op == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED || op == GDScriptFunction::OPCODE_SET_NAMED_VALIDATED;
								const int aux = mcode[ip + 3];
								const void *aux_ptr = nullptr;
								if (mv) {
									if (mg) {
										if (body.fn->_getters_ptr && aux >= 0 && aux < body.fn->_getters_count) {
											aux_ptr = (const void *)body.fn->_getters_ptr[aux];
										}
									} else if (body.fn->_setters_ptr && aux >= 0 && aux < body.fn->_setters_count) {
										aux_ptr = (const void *)body.fn->_setters_ptr[aux];
									}
								} else if (body.fn->_global_names_ptr && aux >= 0 && aux < body.fn->_global_names_count) {
									aux_ptr = (const void *)&body.fn->_global_names_ptr[aux];
								}
								const InlineMemberSpec *im = inline_member_spec_for(mg, mv, aux_ptr);
								const int bty = body.typed_slots[bs];
								if (im && slot_type_from_variant(im->type) == bty) {
									mark_comp(bs, im->comp, !mg);
									direct_use.insert(bs);
								} else {
									mark_all(bs, true);
								}
							}
						}
						continue;
					}
					if (op == GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED || op == GDScriptFunction::OPCODE_SET_INDEXED_VALIDATED) {
						const int base_w = mcode[ip + 1];
						if (addr_type_of(base_w) == GDScriptFunction::ADDR_TYPE_STACK) {
							const int bs = base_w & GDScriptFunction::ADDR_MASK;
							if (masks.has(bs)) {
								const int idx_w = mcode[ip + 2];
								bool done = false;
								if (addr_type_of(idx_w) == GDScriptFunction::ADDR_TYPE_CONSTANT && body.fn->_constants_ptr) {
									const int ci = idx_w & GDScriptFunction::ADDR_MASK;
									if (ci >= 0 && ci < body.fn->_constant_count && body.fn->_constants_ptr[ci].get_type() == Variant::INT) {
										const int64_t idx = int64_t(body.fn->_constants_ptr[ci]);
										if (idx >= 0 && idx < slot_type_component_count(body.typed_slots[bs])) {
											mark_comp(bs, int(idx), op == GDScriptFunction::OPCODE_SET_INDEXED_VALIDATED);
											direct_use.insert(bs);
											done = true;
										}
									}
								}
								if (!done) {
									mark_all(bs, true);
								}
							}
						}
						continue;
					}
					if (op == GDScriptFunction::OPCODE_OPERATOR_VALIDATED) {
						for (int wi = 1; wi < mi.incr && wi <= 3 && ip + wi < code_size; wi++) {
							const int w = mcode[ip + wi];
							if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
								const int sl = w & GDScriptFunction::ADDR_MASK;
								if (masks.has(sl)) {
									mark_all(sl, wi == 3);
									if (body.typed_slots[sl] >= 3 && body.typed_slots[sl] <= 9) {
										direct_use.insert(sl);
									}
								}
							}
						}
						continue;
					}
					if (op == GDScriptFunction::OPCODE_CALL_BUILTIN_TYPE_VALIDATED) {
						const int bcount = ip + 1 < code_size ? mcode[ip + 1] : -1;
						const int b_argc_m = bcount >= 2 ? bcount - 2 : -1;
						const int ret_off = b_argc_m >= 0 ? 3 + b_argc_m : -1;
						for (int wi = 1; wi < mi.incr && ip + wi < code_size; wi++) {
							const int w = mcode[ip + wi];
							if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
								const int sl = w & GDScriptFunction::ADDR_MASK;
								if (masks.has(sl)) {
									mark_all(sl, wi == ret_off);
									direct_use.insert(sl);
								}
							}
						}
						continue;
					}
					if (op == GDScriptFunction::OPCODE_ASSIGN || op == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN) {
						const int dw = ip + 1 < code_size ? mcode[ip + 1] : 0;
						const int sw = ip + 2 < code_size ? mcode[ip + 2] : 0;
						if (addr_type_of(sw) == GDScriptFunction::ADDR_TYPE_STACK) {
							const int ss = sw & GDScriptFunction::ADDR_MASK;
							if (masks.has(ss)) {
								mark_all(ss, false);
							}
						}
						if (addr_type_of(dw) == GDScriptFunction::ADDR_TYPE_STACK) {
							const int ds = dw & GDScriptFunction::ADDR_MASK;
							if (masks.has(ds)) {
								mark_all(ds, true);
							}
						}
						continue;
					}
					for (int wi = 1; wi < mi.incr && ip + wi < code_size; wi++) {
						const int w = mcode[ip + wi];
						if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
							const int sl = w & GDScriptFunction::ADDR_MASK;
							if (masks.has(sl)) {
								mark_all(sl, true);
							}
						}
					}
				}
				const int max_components = 64;
				const int max_slots = 16;
				int remaining_components = max_components;
				int promoted_slots = 0;
				Vector<int> lazy_erase;
				for (const KeyValue<int, int> &kv : body.typed_slots) {
					if (!slot_type_is_struct(kv.value)) {
						continue;
					}
					const uint16_t mask = masks[kv.key];
					int need = 0;
					for (int ci = 0; ci < slot_type_component_count(kv.value); ci++) {
						if (mask & uint16_t(1u << ci)) {
							need++;
						}
					}
					if (need == 0 || !direct_use.has(kv.key) || need > remaining_components || promoted_slots >= max_slots) {
						lazy_erase.push_back(kv.key);
						continue;
					}
					remaining_components -= need;
					promoted_slots++;
					body.struct_comp_masks.insert(kv.key, mask);
					body.struct_dirty_masks.insert(kv.key, dirty_masks[kv.key]);
				}
				for (int ki = 0; ki < lazy_erase.size(); ki++) {
					body.typed_slots.erase(lazy_erase[ki]);
				}
			}
			bool has_scalar_typed = false;
			for (const KeyValue<int, int> &kv : body.typed_slots) {
				if (kv.value == 1 || kv.value == 2) {
					has_scalar_typed = true;
					break;
				}
			}
			body.unbox_active = want_typed && has_scalar_typed && fast_probe().ok;
			body.typed_active = want_typed && !body.typed_slots.is_empty() && fast_probe().ok;
		}
		if (!body.promo_loops.is_empty() || body.typed_active) {
			body.promo = memnew(PromotedState);
			for (const KeyValue<int, uint16_t> &dk : body.struct_dirty_masks) {
				body.promo->vec_dirty.insert(dk.key, dk.value);
			}
			body.promo->flag_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("promoflag_") + itos(build->reg_name_counter++)).utf8().get_data());
			body.promo->stack_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("promostk_") + itos(build->reg_name_counter++)).utf8().get_data());
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.promo->flag_reg), MIR_new_int_op(ctx, 0)));
			if (body.is_top) {
				build->top_promo = body.promo;
			}
		}
		if (body.is_top && body.tier == GDScriptMIRJIT::TierMode::Tier2) {
			for (const KeyValue<int, PromotedLoopInfo> &pk : body.promo_loops) {
				if (pk.value.is_while || pk.value.iterate_ip < 0) {
					continue;
				}
				const int resume_ip = pk.value.iterate_ip + (pk.value.is_range ? 6 : 5);
				if (!body.osr_resume_labels.has(resume_ip)) {
					body.osr_resume_labels.insert(resume_ip, MIR_new_label(ctx));
				}
			}
		}
		body.labels.resize(pre->leader_count);
		for (int li = 0; pre->leader_count > li; li++) {
			body.labels.write[li] = MIR_new_label(ctx);
		}
		const auto ensure_stack = [&]() {
			if (!body.stack_reg) {
				body.stack_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("stackp_body_") + itos(build->reg_name_counter++)).utf8().get_data());
			}
			if (!body.stack_ready) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.stack_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, stack)), body.ctx_reg, 0, MIR_scale_t(1))));
				body.stack_ready = true;
			}
			return body.stack_reg;
		};
		const auto ensure_flag = [&]() {
			if (!body.flag_reg) {
				body.flag_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("dbgflag_") + itos(build->reg_name_counter++)).utf8().get_data());
			}
			if (!body.flag_ready) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.flag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(offsetof(JITCtx, debugger_active)), body.ctx_reg, 0, MIR_scale_t(1))));
				body.flag_ready = true;
			}
			return body.flag_reg;
		};
		const auto promo_is_temp = [&body](int p_slot, Variant::Type p_type) {
			for (int ti = 0; body.fn->temporary_slots.size() > ti; ti++) {
				if (body.fn->temporary_slots[ti].first == p_slot && body.fn->temporary_slots[ti].second == p_type) {
					return true;
				}
			}
			return false;
		};
		const auto ensure_promo_regs = [&body, ctx, func, build](const PromotedLoopInfo &p_info) {
			if (!body.promo) {
				return;
			}
			PromotedState *pr = body.promo;
			if (!pr->counter_reg) {
				pr->counter_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("promocnt_") + itos(build->reg_name_counter++)).utf8().get_data());
			}
			if (!pr->iter_reg) {
				pr->iter_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("promoiter_") + itos(build->reg_name_counter++)).utf8().get_data());
			}
			if (!pr->to_reg) {
				pr->to_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("promoto_") + itos(build->reg_name_counter++)).utf8().get_data());
			}
			if (!pr->step_reg) {
				pr->step_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("promostep_") + itos(build->reg_name_counter++)).utf8().get_data());
			}
			if (!pr->cont_reg) {
				pr->cont_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("promocont_") + itos(build->reg_name_counter++)).utf8().get_data());
			}
			for (int ai = 0; p_info.accumulators.size() > ai; ai++) {
				const int slot = p_info.accumulators[ai].first;
				if (!pr->slot_regs.find(slot)) {
					String rname = "promo_" + itos(slot) + "_" + itos(build->reg_name_counter++);
					CharString rcstr = rname.utf8();
					pr->slot_regs.insert(slot, MIR_new_func_reg(ctx, func, p_info.accumulators[ai].second == 1 ? MIR_T_I64 : MIR_T_D, rcstr.get_data()));
				}
			}
		};
		const auto promo_reg_for = [&body, ctx, func, build, &ensure_stack, &append_insn](int p_slot, int &r_type) {
			r_type = 0;
			if (!body.promo) {
				return MIR_reg_t(0);
			}
			if (body.promo->active && body.promo->active_loop) {
				const PromotedLoopInfo *info = body.promo->active_loop;
				if (p_slot == info->counter_slot) {
					r_type = 1;
					return body.promo->counter_reg;
				}
				if (p_slot == info->iter_slot) {
					r_type = 1;
					return body.promo->iter_reg;
				}
				for (int ai = 0; info->accumulators.size() > ai; ai++) {
					if (info->accumulators[ai].first == p_slot) {
						r_type = info->accumulators[ai].second;
						auto it = body.promo->slot_regs.find(p_slot);
						return it ? it->value : MIR_reg_t(0);
					}
				}
			}
			if (body.typed_active) {
				auto tit = body.typed_slots.find(p_slot);
				if (tit && (tit->value == 1 || tit->value == 2)) {
					auto it = body.promo->slot_regs.find(p_slot);
					if (!it) {
						String rname = "promo_" + itos(p_slot) + "_" + itos(build->reg_name_counter++);
						CharString rcstr = rname.utf8();
						const MIR_reg_t r = MIR_new_func_reg(ctx, func, tit->value == 1 ? MIR_T_I64 : MIR_T_D, rcstr.get_data());
						body.promo->slot_regs.insert(p_slot, r);
						const FastProbe &probe = fast_probe();
						const int64_t vs = int64_t(sizeof(Variant));
						const MIR_reg_t sr = ensure_stack();
						if (tit->value == 1) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, r), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(p_slot) * vs + int64_t(probe.int_data_off), sr, 0, MIR_scale_t(1))));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, r), MIR_new_mem_op(ctx, MIR_T_D, int64_t(p_slot) * vs + int64_t(probe.float_data_off), sr, 0, MIR_scale_t(1))));
						}
						r_type = tit->value;
						return r;
					}
					r_type = tit->value;
					return it->value;
				}
			}
			return MIR_reg_t(0);
		};
		const auto promo_slot_type_at = [&body](int p_ip, int p_slot) {
			if (!body.promo || !body.promo->active || !body.promo->active_loop || p_slot < 0) {
				return 0;
			}
			auto it = body.promo->active_loop->insn_types.find(p_ip);
			if (!it) {
				return 0;
			}
			const Vector<uint8_t> &ts = it->value;
			return p_slot < ts.size() ? int(ts[p_slot]) : 0;
		};
		const auto promo_slot_safe_at = [&body](int p_ip, int p_slot) {
			if (!body.promo || !body.promo->active || !body.promo->active_loop || p_slot < 0) {
				return false;
			}
			auto it = body.promo->active_loop->insn_safe.find(p_ip);
			if (!it) {
				return false;
			}
			const Vector<uint8_t> &sf = it->value;
			return p_slot < sf.size() && sf[p_slot] != 0;
		};
		const auto promo_vec_reg = [&body, ctx, func, build, &ensure_stack, &append_insn](int p_slot, int p_comp) {
			HashMap<int, MIR_reg_t> *mp = promo_vec_reg_map(body.promo, p_comp);
			auto it = mp->find(p_slot);
			if (it) {
				return it->value;
			}
			auto tit = body.typed_slots.find(p_slot);
			const int ty = tit ? tit->value : 0;
			const int comp_size = slot_type_component_size(ty);
			String rname = "promovec_" + itos(p_slot) + "_" + itos(p_comp) + "_" + itos(build->reg_name_counter++);
			CharString rcstr = rname.utf8();
			const MIR_reg_t r = MIR_new_func_reg(ctx, func, slot_type_component_reg_type(ty), rcstr.get_data());
			mp->insert(p_slot, r);
			const FastProbe &probe = fast_probe();
			const int64_t vs = int64_t(sizeof(Variant));
			const MIR_reg_t stack = ensure_stack();
			if (slot_type_is_pointer_struct(ty)) {
				const MIR_reg_t ptr = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("sptr_") + itos(build->reg_name_counter++)).utf8().get_data());
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, ptr), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(p_slot) * vs + int64_t(probe.int_data_off), stack, 0, MIR_scale_t(1))));
				jit_emit_component_load(ctx, build->func_item, r, ptr, int64_t(p_comp) * comp_size, ty);
			} else {
				const int64_t off = int64_t(p_slot) * vs + int64_t(probe.int_data_off) + int64_t(p_comp) * comp_size;
				jit_emit_component_load(ctx, build->func_item, r, stack, off, ty);
			}
			return r;
		};
		const auto promo_reg_lo = [&promo_vec_reg](int p_slot) { return promo_vec_reg(p_slot, 0); };
		const auto promo_reg_hi = [&promo_vec_reg](int p_slot) { return promo_vec_reg(p_slot, 1); };
		const auto promo_reg_third = [&promo_vec_reg](int p_slot) { return promo_vec_reg(p_slot, 2); };
		const auto promo_reg_fourth = [&promo_vec_reg](int p_slot) { return promo_vec_reg(p_slot, 3); };
		const auto promo_struct_store_slot = [&ctx, &append_insn, build, func, &stack_slot_alias, &stack_mem_op](PromotedState *p_pr, int p_slot, int p_ty, MIR_reg_t p_stack) {
			if (!p_pr || !slot_type_is_struct(p_ty)) {
				return;
			}
			const FastProbe &probe = fast_probe();
			const int64_t vs = int64_t(sizeof(Variant));
			const int ncomp = slot_type_component_count(p_ty);
			const int64_t comp_size = slot_type_component_size(p_ty);
			bool any = false;
			for (int ci = 0; ci < ncomp; ci++) {
				HashMap<int, MIR_reg_t> *mp = promo_vec_reg_map(p_pr, ci);
				if (mp->find(p_slot)) {
					any = true;
					break;
				}
			}
			if (!any) {
				return;
			}
			append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(p_slot) * vs + int64_t(probe.type_off), p_stack, p_slot), MIR_new_int_op(ctx, int64_t(slot_type_to_variant(p_ty)))));
			MIR_reg_t base_reg = p_stack;
			int64_t base_off = int64_t(p_slot) * vs + int64_t(probe.int_data_off);
			if (slot_type_is_pointer_struct(p_ty)) {
				base_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("sptrw_") + itos(build->reg_name_counter++)).utf8().get_data());
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, base_reg), stack_mem_op(MIR_T_I64, base_off, p_stack, p_slot)));
				base_off = 0;
			}
			const MIR_alias_t comp_alias = base_reg == p_stack ? stack_slot_alias(p_slot) : 0;
			for (int ci = 0; ci < ncomp; ci++) {
				HashMap<int, MIR_reg_t> *mp = promo_vec_reg_map(p_pr, ci);
				auto it = mp->find(p_slot);
				if (!it || !promo_component_dirty(p_pr, p_slot, ci)) {
					continue;
				}
				jit_emit_component_store(ctx, build->func_item, base_reg, base_off + int64_t(ci) * comp_size, it->value, p_ty, comp_alias);
			}
		};
		const auto promo_struct_load_slot = [&ctx, &append_insn, build, func, &stack_slot_alias, &stack_mem_op](PromotedState *p_pr, int p_slot, int p_ty, MIR_reg_t p_stack) {
			if (!p_pr || !slot_type_is_struct(p_ty)) {
				return;
			}
			const FastProbe &probe = fast_probe();
			const int64_t vs = int64_t(sizeof(Variant));
			const int ncomp = slot_type_component_count(p_ty);
			const int64_t comp_size = slot_type_component_size(p_ty);
			MIR_reg_t base_reg = p_stack;
			int64_t base_off = int64_t(p_slot) * vs + int64_t(probe.int_data_off);
			if (slot_type_is_pointer_struct(p_ty)) {
				base_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("sptrr_") + itos(build->reg_name_counter++)).utf8().get_data());
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, base_reg), stack_mem_op(MIR_T_I64, base_off, p_stack, p_slot)));
				base_off = 0;
			}
			const MIR_alias_t comp_alias = base_reg == p_stack ? stack_slot_alias(p_slot) : 0;
			for (int ci = 0; ci < ncomp; ci++) {
				HashMap<int, MIR_reg_t> *mp = promo_vec_reg_map(p_pr, ci);
				auto it = mp->find(p_slot);
				if (!it) {
					continue;
				}
				jit_emit_component_load(ctx, build->func_item, it->value, base_reg, base_off + int64_t(ci) * comp_size, p_ty, comp_alias);
			}
		};
		const auto emit_promo_store = [&ctx, &append_insn, &stack_mem_op](int p_slot, MIR_reg_t p_reg, int p_type, MIR_reg_t p_stack) {
			const FastProbe &probe = fast_probe();
			const int64_t vs = int64_t(sizeof(Variant));
			append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(p_slot) * vs + int64_t(probe.type_off), p_stack, p_slot), MIR_new_int_op(ctx, int64_t(p_type == 1 ? int(Variant::INT) : int(Variant::FLOAT)))));
			if (p_type == 1) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I64, int64_t(p_slot) * vs + int64_t(probe.int_data_off), p_stack, p_slot), MIR_new_reg_op(ctx, p_reg)));
			} else {
				append_insn(MIR_new_insn(ctx, MIR_DMOV, stack_mem_op(MIR_T_D, int64_t(p_slot) * vs + int64_t(probe.float_data_off), p_stack, p_slot), MIR_new_reg_op(ctx, p_reg)));
			}
		};
		const auto emit_promo_load = [&ctx, &append_insn, &stack_mem_op](int p_slot, MIR_reg_t p_reg, int p_type, MIR_reg_t p_stack) {
			const FastProbe &probe = fast_probe();
			const int64_t vs = int64_t(sizeof(Variant));
			if (p_type == 1) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_reg), stack_mem_op(MIR_T_I64, int64_t(p_slot) * vs + int64_t(probe.int_data_off), p_stack, p_slot)));
			} else {
				append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_reg), stack_mem_op(MIR_T_D, int64_t(p_slot) * vs + int64_t(probe.float_data_off), p_stack, p_slot)));
			}
		};
		HashMap<int, int> temp_slot_types;
		for (int ti = 0; body.fn->temporary_slots.size() > ti; ti++) {
			const int st = temp_type_from_variant(body.fn->temporary_slots[ti].second);
			if (st != 0) {
				temp_slot_types.insert(body.fn->temporary_slots[ti].first, st);
			}
		}
		HashMap<int, MIR_reg_t> temp_float_regs;
		HashMap<int, MIR_reg_t> temp_int_regs;
		HashMap<int, MIR_reg_t> temp_bool_regs;
		HashMap<int, Vector<MIR_reg_t>> temp_struct_regs;
		const auto temp_slot_type = [&temp_slot_types](int p_slot) {
			const int *t = temp_slot_types.getptr(p_slot);
			return t ? *t : 0;
		};
		const auto is_temp_float_slot = [&temp_slot_types](int p_slot) {
			const int *t = temp_slot_types.getptr(p_slot);
			return t && *t == 2;
		};
		const auto is_temp_scalar_slot = [&temp_slot_types](int p_slot, int p_ty) {
			const int *t = temp_slot_types.getptr(p_slot);
			return t && *t == p_ty;
		};
		const auto new_temp_reg = [ctx, func, build](MIR_type_t p_type, const char *p_prefix) {
			String rname = String(p_prefix) + "_" + itos(build->reg_name_counter++);
			CharString rcstr = rname.utf8();
			return MIR_new_func_reg(ctx, func, p_type, rcstr.get_data());
		};
		const auto new_temp_float_reg = [&new_temp_reg]() {
			return new_temp_reg(MIR_T_D, "tempf");
		};
		const auto new_temp_int_reg = [&new_temp_reg]() {
			return new_temp_reg(MIR_T_I64, "tempi");
		};
		const auto new_temp_bool_reg = [&new_temp_reg]() {
			return new_temp_reg(MIR_T_I64, "tempb");
		};
		const auto store_virtual_temps = [&]() {
			if (temp_float_regs.is_empty() && temp_int_regs.is_empty() && temp_bool_regs.is_empty() && temp_struct_regs.is_empty()) {
				return;
			}
			const FastProbe &probe = fast_probe();
			const int64_t vs = int64_t(sizeof(Variant));
			const MIR_reg_t sr = ensure_stack();
			for (const KeyValue<int, MIR_reg_t> &kv : temp_float_regs) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(kv.key) * vs + int64_t(probe.type_off), sr, kv.key), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
				append_insn(MIR_new_insn(ctx, MIR_DMOV, stack_mem_op(MIR_T_D, int64_t(kv.key) * vs + int64_t(probe.float_data_off), sr, kv.key), MIR_new_reg_op(ctx, kv.value)));
			}
			for (const KeyValue<int, MIR_reg_t> &kv : temp_int_regs) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(kv.key) * vs + int64_t(probe.type_off), sr, kv.key), MIR_new_int_op(ctx, int64_t(Variant::INT))));
				append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I64, int64_t(kv.key) * vs + int64_t(probe.int_data_off), sr, kv.key), MIR_new_reg_op(ctx, kv.value)));
			}
			for (const KeyValue<int, MIR_reg_t> &kv : temp_bool_regs) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(kv.key) * vs + int64_t(probe.type_off), sr, kv.key), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
				append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(kv.key) * vs + int64_t(probe.int_data_off), sr, kv.key), MIR_new_reg_op(ctx, kv.value)));
			}
			for (const KeyValue<int, Vector<MIR_reg_t>> &kv : temp_struct_regs) {
				const int st = temp_slot_type(kv.key);
				if (!slot_type_is_struct(st)) {
					continue;
				}
				const int ncomp = slot_type_component_count(st);
				const int64_t comp_size = slot_type_component_size(st);
				append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(kv.key) * vs + int64_t(probe.type_off), sr, kv.key), MIR_new_int_op(ctx, int64_t(slot_type_to_variant(st)))));
				MIR_reg_t base_reg = sr;
				int64_t base_off = int64_t(kv.key) * vs + int64_t(probe.int_data_off);
				if (slot_type_is_pointer_struct(st)) {
					MIR_reg_t slotp = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("tsp_") + itos(build->reg_name_counter++)).utf8().get_data());
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, slotp), MIR_new_reg_op(ctx, sr), MIR_new_int_op(ctx, int64_t(kv.key) * vs)));
					String key("gdjit_variant_ensure_struct");
					MIR_item_t *found = build->direct_imports.getptr(key);
					MIR_item_t imp = found ? *found : MIR_new_import(ctx, "gdjit_variant_ensure_struct");
					if (!found) {
						build->direct_imports.insert(key, imp);
					}
					MIR_reg_t dummy = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("tsd_") + itos(build->reg_name_counter++)).utf8().get_data());
					append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->ensure_struct_proto_item), MIR_new_ref_op(ctx, imp), MIR_new_reg_op(ctx, dummy), MIR_new_reg_op(ctx, slotp), MIR_new_int_op(ctx, int64_t(slot_type_to_variant(st)))));
					base_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("tptr_") + itos(build->reg_name_counter++)).utf8().get_data());
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, base_reg), stack_mem_op(MIR_T_I64, base_off, sr, kv.key)));
					base_off = 0;
				}
				for (int ci = 0; ci < ncomp && ci < kv.value.size(); ci++) {
					const int64_t comp_off = base_off + int64_t(ci) * comp_size;
					const MIR_alias_t ca = base_reg == sr ? stack_slot_alias(kv.key) : 0;
					MIR_op_t cmem = MIR_new_alias_mem_op(ctx, slot_type_component_int(st) ? MIR_T_I32 : (slot_type_component_f32(st) ? MIR_T_F : MIR_T_D), comp_off, base_reg, 0, MIR_scale_t(1), ca, 0);
					if (slot_type_component_int(st)) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, cmem, MIR_new_reg_op(ctx, kv.value[ci])));
					} else if (slot_type_component_f32(st)) {
						append_insn(MIR_new_insn(ctx, MIR_FMOV, cmem, MIR_new_reg_op(ctx, kv.value[ci])));
					} else {
						append_insn(MIR_new_insn(ctx, MIR_DMOV, cmem, MIR_new_reg_op(ctx, kv.value[ci])));
					}
				}
			}
		};
		const auto flush_temp_float_regs = [&]() {
			if (temp_float_regs.is_empty() && temp_int_regs.is_empty() && temp_bool_regs.is_empty() && temp_struct_regs.is_empty()) {
				return;
			}
			store_virtual_temps();
			temp_float_regs.clear();
			temp_int_regs.clear();
			temp_bool_regs.clear();
			temp_struct_regs.clear();
		};
		const auto has_virtual_temps = [&]() {
			return !temp_float_regs.is_empty() || !temp_int_regs.is_empty() || !temp_bool_regs.is_empty() || !temp_struct_regs.is_empty();
		};
		const auto temp_struct_reg_list = [&](int p_slot) -> Vector<MIR_reg_t> * {
			return temp_struct_regs.getptr(p_slot);
		};
		const auto promo_sync_loop = [&body, ctx, &append_insn, &ensure_stack, &emit_promo_store, &promo_struct_store_slot](const PromotedLoopInfo &p_info, bool p_include_iter) {
			if (!body.promo) {
				return;
			}
			const MIR_reg_t sr = ensure_stack();
			if (body.promo->counter_reg) {
				emit_promo_store(p_info.counter_slot, body.promo->counter_reg, 1, sr);
			}
			if (p_include_iter && p_info.iter_slot >= 0 && body.promo->iter_reg) {
				emit_promo_store(p_info.iter_slot, body.promo->iter_reg, 1, sr);
			}
			for (int ai = 0; p_info.accumulators.size() > ai; ai++) {
				auto it = body.promo->slot_regs.find(p_info.accumulators[ai].first);
				if (it) {
					emit_promo_store(p_info.accumulators[ai].first, it->value, p_info.accumulators[ai].second, sr);
				}
			}
			if (body.typed_active) {
				for (const KeyValue<int, int> &kv : body.typed_slots) {
					const int slot = kv.key;
					const int ty = kv.value;
					if (ty == 1 || ty == 2) {
						auto it = body.promo->slot_regs.find(slot);
						if (it) {
							emit_promo_store(slot, it->value, ty, sr);
						}
					} else {
						promo_struct_store_slot(body.promo, slot, ty, sr);
					}
				}
			}
		};
		const auto promo_reload_loop = [&body, ctx, &append_insn, &ensure_stack, &emit_promo_load, &promo_struct_load_slot](const PromotedLoopInfo &p_info) {
			if (!body.promo) {
				return;
			}
			const MIR_reg_t sr = ensure_stack();
			if (body.promo->counter_reg) {
				emit_promo_load(p_info.counter_slot, body.promo->counter_reg, 1, sr);
			}
			if (p_info.iter_slot >= 0 && body.promo->iter_reg) {
				emit_promo_load(p_info.iter_slot, body.promo->iter_reg, 1, sr);
			}
			for (int ai = 0; p_info.accumulators.size() > ai; ai++) {
				auto it = body.promo->slot_regs.find(p_info.accumulators[ai].first);
				if (it) {
					emit_promo_load(p_info.accumulators[ai].first, it->value, p_info.accumulators[ai].second, sr);
				}
			}
			if (body.typed_active) {
				for (const KeyValue<int, int> &kv : body.typed_slots) {
					const int slot = kv.key;
					const int ty = kv.value;
					if (ty == 1 || ty == 2) {
						auto it = body.promo->slot_regs.find(slot);
						if (it) {
							emit_promo_load(slot, it->value, ty, sr);
						}
					} else {
						promo_struct_load_slot(body.promo, slot, ty, sr);
					}
				}
			}
		};
		const auto promo_sync_one_typed = [&body, ctx, &append_insn, &ensure_stack, &emit_promo_store, &promo_struct_store_slot](int p_slot) {
			if (!body.typed_active || !body.promo) {
				return;
			}
			auto tit = body.typed_slots.find(p_slot);
			if (!tit) {
				return;
			}
			const int ty = tit->value;
			const MIR_reg_t sr = ensure_stack();
			if (ty == 1 || ty == 2) {
				auto it = body.promo->slot_regs.find(p_slot);
				if (it) {
					emit_promo_store(p_slot, it->value, ty, sr);
				}
			} else {
				promo_struct_store_slot(body.promo, p_slot, ty, sr);
			}
		};
		const auto promo_reload_one_typed = [&body, ctx, &append_insn, &ensure_stack, &emit_promo_load, &promo_struct_load_slot](int p_slot) {
			if (!body.typed_active || !body.promo) {
				return;
			}
			auto tit = body.typed_slots.find(p_slot);
			if (!tit) {
				return;
			}
			const int ty = tit->value;
			const MIR_reg_t sr = ensure_stack();
			if (ty == 1 || ty == 2) {
				auto it = body.promo->slot_regs.find(p_slot);
				if (it) {
					emit_promo_load(p_slot, it->value, ty, sr);
				}
			} else {
				promo_struct_load_slot(body.promo, p_slot, ty, sr);
			}
		};
		const auto promo_sync_typed = [&body, &promo_sync_one_typed]() {
			if (!body.typed_active) {
				return;
			}
			for (const KeyValue<int, int> &kv : body.typed_slots) {
				promo_sync_one_typed(kv.key);
			}
		};
		const auto promo_reload_typed = [&body, &promo_reload_one_typed]() {
			if (!body.typed_active) {
				return;
			}
			for (const KeyValue<int, int> &kv : body.typed_slots) {
				promo_reload_one_typed(kv.key);
			}
		};
		const auto setup_container_caches = [&](const PromotedLoopInfo &p_info) -> Vector<int> {
			Vector<int> slots;
			body.container_caches.clear();
			const LiftPrescan *pp = body.prescan;
			if (!pp) {
				return slots;
			}
			HashSet<int> written;
			HashSet<int> bases;
			HashSet<int> set_bases;
			const int *cc_code = body.code;
			if (p_info.counter_slot >= 0) {
				written.insert(p_info.counter_slot);
			}
			if (p_info.iter_slot >= 0) {
				written.insert(p_info.iter_slot);
			}
			if (p_info.to_slot >= 0) {
				written.insert(p_info.to_slot);
			}
			if (p_info.step_slot >= 0) {
				written.insert(p_info.step_slot);
			}
			if (p_info.cont_slot >= 0) {
				written.insert(p_info.cont_slot);
			}
			for (int ai = 0; p_info.accumulators.size() > ai; ai++) {
				written.insert(p_info.accumulators[ai].first);
			}
			bool pure = true;
			for (int pi = 0; pp->insn_count > pi; pi++) {
				const LiftInsn &ln = pp->insns[pi];
				if (ln.ip <= p_info.begin_ip || ln.ip >= p_info.end_ip) {
					continue;
				}
				const int w1 = ln.ip + 1 < body.fn->_code_size ? cc_code[ln.ip + 1] : 0;
				const int w3 = ln.ip + 3 < body.fn->_code_size ? cc_code[ln.ip + 3] : 0;
				const auto maybe_write = [&](int p_word) {
					if (addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK) {
						const int sl = p_word & GDScriptFunction::ADDR_MASK;
						if (sl >= 0 && body.fn->_stack_size > sl) {
							written.insert(sl);
						}
					}
				};
				const auto maybe_base = [&](int p_word) {
					if (addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK) {
						const int sl = p_word & GDScriptFunction::ADDR_MASK;
						if (sl >= 0 && body.fn->_stack_size > sl) {
							bases.insert(sl);
						}
					}
				};
				const auto maybe_set_base = [&](int p_word) {
					if (addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK) {
						const int sl = p_word & GDScriptFunction::ADDR_MASK;
						if (sl >= 0 && body.fn->_stack_size > sl) {
							set_bases.insert(sl);
						}
					}
				};
				switch (ln.opcode) {
					case GDScriptFunction::OPCODE_LINE:
					case GDScriptFunction::OPCODE_JUMP:
					case GDScriptFunction::OPCODE_JUMP_IF:
					case GDScriptFunction::OPCODE_JUMP_IF_NOT:
					case GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE:
					case GDScriptFunction::OPCODE_ITERATE_RANGE:
					case GDScriptFunction::OPCODE_ITERATE_BEGIN_INT:
					case GDScriptFunction::OPCODE_ITERATE_INT:
						break;
					case GDScriptFunction::OPCODE_OPERATOR:
					case GDScriptFunction::OPCODE_OPERATOR_VALIDATED:
						maybe_write(w3);
						break;
					case GDScriptFunction::OPCODE_ASSIGN:
					case GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN:
					case GDScriptFunction::OPCODE_ASSIGN_NULL:
					case GDScriptFunction::OPCODE_ASSIGN_TRUE:
					case GDScriptFunction::OPCODE_ASSIGN_FALSE:
						maybe_write(w1);
						break;
					case GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED:
					case GDScriptFunction::OPCODE_GET_KEYED_VALIDATED:
						maybe_base(w1);
						maybe_write(w3);
						break;
					case GDScriptFunction::OPCODE_GET_KEYED:
						maybe_write(w3);
						break;
					case GDScriptFunction::OPCODE_SET_INDEXED_VALIDATED:
					case GDScriptFunction::OPCODE_SET_KEYED_VALIDATED:
					case GDScriptFunction::OPCODE_SET_KEYED:
						maybe_base(w1);
						maybe_set_base(w1);
						break;
					default:
						pure = false;
						break;
				}
				if (!pure) {
					break;
				}
			}
			if (!pure) {
				return slots;
			}
			for (const int &slot : bases) {
				if (written.has(slot)) {
					continue;
				}
				ContainerCache cc;
				const int cid = build->reg_name_counter++;
				const String csuf = itos(slot) + "_" + itos(cid);
				cc.valid_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, ("ccv_" + csuf).utf8().get_data());
				cc.kind_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, ("cck_" + csuf).utf8().get_data());
				cc.a_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, ("cca_" + csuf).utf8().get_data());
				cc.b_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, ("ccb_" + csuf).utf8().get_data());
				cc.c_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, ("ccc_" + csuf).utf8().get_data());
				cc.d_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, ("ccd_" + csuf).utf8().get_data());
				cc.set_guard_reg = MIR_new_func_reg(ctx, func, MIR_T_I64, ("ccs_" + csuf).utf8().get_data());
				cc.has_set = set_bases.has(slot);
				Vector<int> key_words;
				for (int pi = 0; pp->insn_count > pi; pi++) {
					const LiftInsn &ln = pp->insns[pi];
					if (ln.ip <= p_info.begin_ip || ln.ip >= p_info.end_ip) {
						continue;
					}
					if (ln.opcode != GDScriptFunction::OPCODE_GET_KEYED && ln.opcode != GDScriptFunction::OPCODE_GET_KEYED_VALIDATED && ln.opcode != GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED) {
						continue;
					}
					if (ln.ip + 2 >= body.fn->_code_size) {
						continue;
					}
					const int bw = cc_code[ln.ip + 1];
					if (addr_type_of(bw) != GDScriptFunction::ADDR_TYPE_STACK || (bw & GDScriptFunction::ADDR_MASK) != slot) {
						continue;
					}
					const int iw = cc_code[ln.ip + 2];
					if (addr_type_of(iw) != GDScriptFunction::ADDR_TYPE_CONSTANT || !body.fn->_constants_ptr) {
						continue;
					}
					const int ci = iw & GDScriptFunction::ADDR_MASK;
					if (ci < 0 || ci >= body.fn->_constant_count) {
						continue;
					}
					const Variant::Type kt = body.fn->_constants_ptr[ci].get_type();
					if (kt != Variant::INT && kt != Variant::STRING) {
						continue;
					}
					bool seen = false;
					for (int ki = 0; key_words.size() > ki; ki++) {
						if (key_words[ki] == iw) {
							seen = true;
							break;
						}
					}
					if (!seen) {
						key_words.push_back(iw);
					}
				}
				for (const int &kcw : key_words) {
					const int kid = build->reg_name_counter++;
					const String ksuf = itos(slot) + "_" + itos(kid);
					const MIR_reg_t kreg = MIR_new_func_reg(ctx, func, MIR_T_I64, ("ccks_" + ksuf).utf8().get_data());
					cc.key_slot_regs.insert(kcw, kreg);
				}
				body.container_caches.insert(slot, cc);
				slots.push_back(slot);
			}
			return slots;
		};
		const auto emit_cache_init_section = [&](const Vector<int> &p_slots) {
			if (p_slots.is_empty()) {
				return;
			}
			const FastProbe &cp = fast_probe();
			const int64_t cvs = int64_t(sizeof(Variant));
			const MIR_reg_t cstack = ensure_stack();
			const ArrayProbe &caprobe = array_probe();
			const DictProbe &cdprobe = dict_probe();
			for (const int &cslot : p_slots) {
				auto cit = body.container_caches.find(cslot);
				if (!cit) {
					continue;
				}
				const ContainerCache &cc = cit->value;
				const MIR_label_t done_lbl = MIR_new_label(ctx);
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.valid_reg), MIR_new_int_op(ctx, 0)));
				if (cc.set_guard_reg) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.set_guard_reg), MIR_new_int_op(ctx, 0)));
				}
				for (const KeyValue<int, MIR_reg_t> &kc : cc.key_slot_regs) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, kc.value), MIR_new_int_op(ctx, -1)));
				}
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(cslot) * cvs + int64_t(cp.type_off), cstack, 0, MIR_scale_t(1))));
				if (caprobe.ok) {
					const MIR_label_t not_array_lbl = MIR_new_label(ctx);
					append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, not_array_lbl), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::ARRAY))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, cstack)));
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(cslot) * cvs + int64_t(cp.int_data_off))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(caprobe.p_off), build->ia_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(caprobe.cow_off), build->ib_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_mem_op(ctx, MIR_T_I32, -int64_t(caprobe.size_back), build->ia_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.a_reg), MIR_new_reg_op(ctx, build->ia_reg)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.b_reg), MIR_new_reg_op(ctx, build->t1_reg)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.kind_reg), MIR_new_int_op(ctx, 1)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.valid_reg), MIR_new_int_op(ctx, 1)));
					if (cc.has_set && cc.set_guard_reg) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, cstack)));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(cslot) * cvs)));
						append_insn(MIR_new_call_insn(ctx, size_t(4), MIR_new_ref_op(ctx, build->callee_proto_item), MIR_new_ref_op(ctx, build->array_set_guard_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->t1_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.set_guard_reg), MIR_new_reg_op(ctx, build->tag_reg)));
					}
					emit_jmp(done_lbl);
					append_insn(not_array_lbl);
				}
				if (cdprobe.ok && !cc.has_set) {
					append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, done_lbl), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::DICTIONARY))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(cslot) * cvs + int64_t(cp.int_data_off), cstack, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, done_lbl), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 0)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(cdprobe.map_off), build->ia_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(cdprobe.map_off) + 8, build->ia_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(cdprobe.capidx_off), build->ia_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
					append_insn(MIR_new_call_insn(ctx, size_t(4), MIR_new_ref_op(ctx, build->callee_proto_item), MIR_new_ref_op(ctx, build->dict_capacity_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.d_reg), MIR_new_reg_op(ctx, build->tag_reg)));
					append_insn(MIR_new_insn(ctx, MIR_URSH, MIR_new_reg_op(ctx, cc.d_reg), MIR_new_reg_op(ctx, cc.d_reg), MIR_new_int_op(ctx, 32)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(0xffffffffULL))));
					append_insn(MIR_new_insn(ctx, MIR_AND, MIR_new_reg_op(ctx, cc.c_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->t0_reg)));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, done_lbl), MIR_new_reg_op(ctx, cc.c_reg), MIR_new_int_op(ctx, 0)));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, done_lbl), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, done_lbl), MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_int_op(ctx, 0)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.a_reg), MIR_new_reg_op(ctx, build->ib_reg)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.b_reg), MIR_new_reg_op(ctx, build->dict_tmp_reg)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.kind_reg), MIR_new_int_op(ctx, 2)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, cc.valid_reg), MIR_new_int_op(ctx, 1)));
				}
				append_insn(done_lbl);
			}
		};
		const auto emit_loop_osr_check = [&](const PromotedLoopInfo &p_info, int p_cur_ip, int p_incr) {
			if (body.tier != GDScriptMIRJIT::TierMode::Tier1 || !body.is_top) {
				return;
			}
			if (body.osr_cache_skip.has(p_info.loop_id)) {
				return;
			}
			auto cit = body.osr_counter_regs.find(p_info.iterate_ip);
			if (!cit) {
				return;
			}
			const MIR_reg_t creg = cit->value;
			const MIR_label_t skip = MIR_new_label(ctx);
			const MIR_label_t transfer = MIR_new_label(ctx);
			append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, creg), MIR_new_reg_op(ctx, creg), MIR_new_int_op(ctx, 1)));
			append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, skip), MIR_new_reg_op(ctx, creg), MIR_new_int_op(ctx, 65536)));
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, creg), MIR_new_int_op(ctx, 0)));
			promo_sync_loop(p_info, true);
			promo_sync_typed();
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(p_cur_ip + p_incr))));
			append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, build->osr_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, body.ctx_reg), MIR_new_reg_op(ctx, build->t0_reg)));
			append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, skip), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
			append_insn(MIR_new_insn(ctx, MIR_BGT, MIR_new_label_op(ctx, transfer), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, creg), MIR_new_int_op(ctx, -1)));
			emit_jmp(skip);
			append_insn(transfer);
			append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, build->epilogue_label), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 1)));
			emit_jmp(build->osr_deopt_label);
			append_insn(skip);
		};
		const auto promo_sync_typed_call_args = [&body, &promo_sync_one_typed](int p_opcode, int p_cur_ip, int p_incr) {
			if (!body.typed_active || !body.promo || !promo_is_call_op(p_opcode)) {
				return;
			}
			const int *bc = body.code;
			const int ic = bc[p_cur_ip + 1];
			if (0 > ic || p_incr < ic + 2) {
				return;
			}
			Vector<int> done_slots;
			for (int ai = 0; ic > ai; ai++) {
				const int w = bc[p_cur_ip + 2 + ai];
				if (addr_type_of(w) != GDScriptFunction::ADDR_TYPE_STACK) {
					continue;
				}
				const int slot = w & GDScriptFunction::ADDR_MASK;
				bool seen = false;
				for (int di = 0; done_slots.size() > di; di++) {
					if (done_slots[di] == slot) {
						seen = true;
						break;
					}
				}
				if (!seen && body.typed_slots.find(slot)) {
					done_slots.push_back(slot);
					promo_sync_one_typed(slot);
				}
			}
		};
		const auto promo_reload_typed_word = [&body, &promo_reload_one_typed](int p_word) {
			if (!body.typed_active || addr_type_of(p_word) != GDScriptFunction::ADDR_TYPE_STACK) {
				return;
			}
			promo_reload_one_typed(p_word & GDScriptFunction::ADDR_MASK);
		};
		const auto promo_reload_typed_dst = [&body, &promo_reload_typed_word](int p_opcode, int p_cur_ip) {
			if (!body.typed_active || (p_opcode != GDScriptFunction::OPCODE_CALL_RETURN && p_opcode != GDScriptFunction::OPCODE_CALL_ASYNC)) {
				return;
			}
			const int *bc = body.code;
			const int ic = bc[p_cur_ip + 1];
			if (0 > ic) {
				return;
			}
			const int ac = bc[p_cur_ip + 2 + ic];
			if (0 > ac) {
				return;
			}
			promo_reload_typed_word(bc[p_cur_ip + 2 + ac + 1]);
		};
		const auto emit_ctx_stores = [&body, ctx, &append_insn, build](GDScriptFunction *p_target, GDScriptMIRJIT::Entry *p_tentry, MIR_reg_t p_block_reg) {
			const int64_t target_imm = int64_t(uintptr_t(p_target));
			const int64_t ctx_base = int64_t(offsetof(JITInlineBlock, ctx));
			const auto store64_imm = [&](int64_t p_field_off, int64_t p_imm) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, p_imm)));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, ctx_base + p_field_off, p_block_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
			};
			const auto store32_imm = [&](int64_t p_field_off, int64_t p_imm) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, ctx_base + p_field_off, p_block_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, p_imm)));
			};
			const auto store64_from_ctx = [&](int64_t p_field_off, int64_t p_ctx_off) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, p_ctx_off, body.ctx_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, ctx_base + p_field_off, p_block_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
			};
			const auto store64_block_addr = [&](int64_t p_field_off, int64_t p_block_off) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, p_block_reg)));
				append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, p_block_off)));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, ctx_base + p_field_off, p_block_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
			};
			store64_imm(int64_t(offsetof(JITCtx, fn)), target_imm);
			store64_from_ctx(int64_t(offsetof(JITCtx, instance)), int64_t(offsetof(JITCtx, instance)));
			store64_imm(int64_t(offsetof(JITCtx, script)), int64_t(uintptr_t(static_cast<Object *>(p_target->get_script()))));
			store64_imm(int64_t(offsetof(JITCtx, constants)), int64_t(uintptr_t(p_target->_constants_ptr)));
			GDScriptMIRJIT::TierData &ttd = p_tentry->tier1;
			store64_imm(int64_t(offsetof(JITCtx, shadow_constants_vec)), int64_t(uintptr_t(&ttd.shadow_constants)));
			store64_imm(int64_t(offsetof(JITCtx, call_arg_lists)), int64_t(uintptr_t(&ttd.call_arg_lists)));
			store64_imm(int64_t(offsetof(JITCtx, call_mf_cache)), ttd.call_mf_count > 0 && ttd.call_mf_cache ? int64_t(uintptr_t(ttd.call_mf_cache)) : 0);
			store32_imm(int64_t(offsetof(JITCtx, call_mf_count)), int64_t(ttd.call_mf_count));
			store64_imm(int64_t(offsetof(JITCtx, call_native_methods)), ttd.call_native_count > 0 && ttd.call_native_methods ? int64_t(uintptr_t(ttd.call_native_methods)) : 0);
			store32_imm(int64_t(offsetof(JITCtx, call_native_count)), int64_t(ttd.call_native_count));
			store64_imm(int64_t(offsetof(JITCtx, prop_cache)), ttd.prop_cache_count > 0 && ttd.prop_cache ? int64_t(uintptr_t(ttd.prop_cache)) : 0);
			store32_imm(int64_t(offsetof(JITCtx, prop_cache_count)), int64_t(ttd.prop_cache_count));
			store64_imm(int64_t(offsetof(JITCtx, entry)), int64_t(uintptr_t(p_tentry)));
			store64_from_ctx(int64_t(offsetof(JITCtx, owner_entry)), int64_t(offsetof(JITCtx, owner_entry)));
			store64_from_ctx(int64_t(offsetof(JITCtx, members)), int64_t(offsetof(JITCtx, members)));
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(offsetof(JITCtx, debugger_active)), body.ctx_reg, 0, MIR_scale_t(1))));
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, ctx_base + int64_t(offsetof(JITCtx, debugger_active)), p_block_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
			store64_block_addr(int64_t(offsetof(JITCtx, stack)), int64_t(sizeof(JITInlineBlock)) + int64_t(sizeof(Variant *)) * int64_t(p_target->_instruction_args_size));
			store64_block_addr(int64_t(offsetof(JITCtx, retvalue)), int64_t(offsetof(JITInlineBlock, result)));
			store64_block_addr(int64_t(offsetof(JITCtx, ip_ptr)), int64_t(offsetof(JITInlineBlock, ip)));
			store64_block_addr(int64_t(offsetof(JITCtx, line_ptr)), int64_t(offsetof(JITInlineBlock, line)));
			store64_block_addr(int64_t(offsetof(JITCtx, instruction_args)), int64_t(sizeof(JITInlineBlock)));
			store32_imm(int64_t(offsetof(JITCtx, deopt_ip)), 0);
			store32_imm(int64_t(offsetof(JITCtx, defarg)), 0);
			store32_imm(int64_t(offsetof(JITCtx, stack_size)), int64_t(p_target->_stack_size));
		};
		const auto emit_inline_ctx_dynamic = [&body, ctx, &append_insn, build](MIR_reg_t p_block_reg, bool p_copy_instance) {
			const int64_t ctx_base = int64_t(offsetof(JITInlineBlock, ctx));
			if (p_copy_instance) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, instance)), body.ctx_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, ctx_base + int64_t(offsetof(JITCtx, instance)), p_block_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, members)), body.ctx_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, ctx_base + int64_t(offsetof(JITCtx, members)), p_block_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
			}
			const auto copy64 = [&](int64_t p_off) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, p_off, body.ctx_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, ctx_base + p_off, p_block_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
			};
			const auto copy32 = [&](int64_t p_off) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I32, p_off, body.ctx_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, ctx_base + p_off, p_block_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
			};
			copy64(int64_t(offsetof(JITCtx, shadow_constants_vec)));
			copy64(int64_t(offsetof(JITCtx, call_arg_lists)));
			copy64(int64_t(offsetof(JITCtx, call_mf_cache)));
			copy32(int64_t(offsetof(JITCtx, call_mf_count)));
			copy64(int64_t(offsetof(JITCtx, call_native_methods)));
			copy32(int64_t(offsetof(JITCtx, call_native_count)));
			copy64(int64_t(offsetof(JITCtx, prop_cache)));
			copy32(int64_t(offsetof(JITCtx, prop_cache_count)));
			copy32(int64_t(offsetof(JITCtx, debugger_active)));
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, ctx_base + int64_t(offsetof(JITCtx, deopt_ip)), p_block_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, ctx_base + int64_t(offsetof(JITCtx, defarg)), p_block_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
		};
		const auto fail_for = [&body, build](int p_ip) {
			if (body.is_top) {
				return build->deopt_label;
			}
			for (int si = 0; body.stubs.size() > si; si++) {
				if (body.stubs[si].ip == p_ip) {
					return body.stubs[si].label;
				}
			}
			BodyEmit::Stub stub;
			stub.ip = p_ip;
			stub.label = MIR_new_label(build->ctx);
			body.stubs.push_back(stub);
			return stub.label;
		};
		const auto emit_ptr_compute = [&](int p_word, MIR_reg_t p_dstreg, MIR_label_t p_helper) {
			const int64_t variant_size = int64_t(sizeof(Variant));
			const int at = addr_type_of(p_word);
			const int idx = p_word & GDScriptFunction::ADDR_MASK;
			if (at == GDScriptFunction::ADDR_TYPE_STACK) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dstreg), MIR_new_reg_op(ctx, ensure_stack())));
				if (idx * variant_size != 0) {
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, p_dstreg), MIR_new_reg_op(ctx, p_dstreg), MIR_new_int_op(ctx, int64_t(idx) * variant_size)));
				}
			} else if (at == JIT_ADDR_SHADOW) {
				const int ptr_off = vector_data_ptr_offset();
				if (ptr_off < 0) {
					emit_jmp(p_helper);
					return;
				}
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dstreg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, shadow_constants_vec)), body.ctx_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, p_helper), MIR_new_reg_op(ctx, p_dstreg), MIR_new_int_op(ctx, 0)));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dstreg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(ptr_off), p_dstreg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, p_helper), MIR_new_reg_op(ctx, p_dstreg), MIR_new_int_op(ctx, 0)));
				if (idx * variant_size != 0) {
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, p_dstreg), MIR_new_reg_op(ctx, p_dstreg), MIR_new_int_op(ctx, int64_t(idx) * variant_size)));
				}
			} else {
				int64_t field_off = 0;
				if (at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
					field_off = int64_t(offsetof(JITCtx, constants));
				} else {
					field_off = int64_t(offsetof(JITCtx, members));
				}
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dstreg), MIR_new_mem_op(ctx, MIR_T_I64, field_off, body.ctx_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, p_helper), MIR_new_reg_op(ctx, p_dstreg), MIR_new_int_op(ctx, 0)));
				if (idx * variant_size != 0) {
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, p_dstreg), MIR_new_reg_op(ctx, p_dstreg), MIR_new_int_op(ctx, int64_t(idx) * variant_size)));
				}
			}
		};
		const auto emit_depth_delta = [&](int64_t p_delta) {
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I32, 0, build->outlined_depth_ptr_reg, 0, MIR_scale_t(1))));
			append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, p_delta)));
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, 0, build->outlined_depth_ptr_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
		};
		const auto emit_call1 = [&](MIR_item_t p_import, MIR_reg_t p_arg) {
			append_insn(MIR_new_call_insn(ctx, size_t(4), MIR_new_ref_op(ctx, build->callee_proto_item), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, p_arg)));
		};
		const auto emit_call2 = [&](MIR_item_t p_import, MIR_reg_t p_a, MIR_reg_t p_b) {
			append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, p_a), MIR_new_reg_op(ctx, p_b)));
		};
		const auto emit_feedback_miss = [&](int p_ip) {
			if (body.tier != GDScriptMIRJIT::TierMode::Tier2) {
				return;
			}
			append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->feedback_miss_proto_item), MIR_new_ref_op(ctx, build->feedback_miss_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, body.ctx_reg), MIR_new_int_op(ctx, int64_t(p_ip))));
		};
		const auto emit_string_add_call = [&](MIR_reg_t p_dst, MIR_reg_t p_a, MIR_reg_t p_b) {
			append_insn(MIR_new_call_insn(ctx, size_t(6), MIR_new_ref_op(ctx, build->string_add_proto_item), MIR_new_ref_op(ctx, build->string_add_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_a), MIR_new_reg_op(ctx, p_b)));
		};
		const auto emit_vec2_rotated_call = [&](MIR_reg_t p_dst, MIR_reg_t p_base, MIR_reg_t p_angle) {
			append_insn(MIR_new_call_insn(ctx, size_t(6), MIR_new_ref_op(ctx, build->vec2_rotated_proto_item), MIR_new_ref_op(ctx, build->vec2_rotated_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_base), MIR_new_reg_op(ctx, p_angle)));
		};
		const auto emit_bind_call = [&](MIR_reg_t p_method, MIR_reg_t p_receiver, MIR_reg_t p_args, MIR_reg_t p_argc, MIR_reg_t p_dst) {
			append_insn(MIR_new_call_insn(ctx, size_t(8), MIR_new_ref_op(ctx, build->bind_call_proto_item), MIR_new_ref_op(ctx, build->bind_call_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, p_method), MIR_new_reg_op(ctx, p_receiver), MIR_new_reg_op(ctx, p_args), MIR_new_reg_op(ctx, p_argc), MIR_new_reg_op(ctx, p_dst)));
		};
		const auto native_prep_eligible = [](GDScriptFunction *p_target, int p_argc) -> bool {
			const FastProbe &nprobe = fast_probe();
			if (!nprobe.ok || nprobe.int_data_off != nprobe.float_data_off) {
				return false;
			}
			for (int ti = 0; p_target->temporary_slots.size() > ti; ti++) {
				const Variant::Type tt = p_target->temporary_slots[ti].second;
				if (!jit_tag_is_trivial(int(tt))) {
					return false;
				}
			}
			for (int ai = 0; p_argc > ai; ai++) {
				const GDScriptDataType &at = p_target->argument_types[ai];
				if (at.has_type() && !(at.kind == GDScriptDataType::BUILTIN && jit_tag_is_trivial(int(at.builtin_type)) && !at.has_container_element_types())) {
					return false;
				}
			}
			return true;
		};
		const auto emit_native_prep = [&](GDScriptFunction *p_target, GDScriptMIRJIT::Entry *p_tentry, MIR_reg_t p_block_reg, int p_callsite_args_id, int p_cur_ip, MIR_label_t p_fail_label, int p_argc, MIR_reg_t p_instance_reg = 0) {
			const int32_t prep_vals[1] = { int32_t(p_callsite_args_id) };
			const int prep_args_id = append_custom_args(body.tier_data, prep_vals, 1);
			const FastProbe &nprobe = fast_probe();
			const int64_t variant_size = int64_t(sizeof(Variant));
			const int64_t target_imm = int64_t(uintptr_t(p_target));
			const bool dynamic_instance = p_instance_reg != 0;
			const bool native_prep_ok = native_prep_eligible(p_target, p_argc);
			const auto emit_load_instance = [&](MIR_reg_t p_dst) {
				if (dynamic_instance) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_instance_reg)));
				} else {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, instance)), body.ctx_reg, 0, MIR_scale_t(1))));
				}
			};
			if (native_prep_ok) {
				const MIR_label_t prep_helper_label = MIR_new_label(ctx);
				const MIR_label_t prep_done_label = MIR_new_label(ctx);
				const MIR_label_t mismatch_label = dynamic_instance ? p_fail_label : prep_helper_label;
				const int64_t callee_stack_off = int64_t(sizeof(JITInlineBlock)) + int64_t(sizeof(Variant *)) * int64_t(p_target->_instruction_args_size);
				// Callee stack base goes in t0. Callers guarantee
				// acyclicity (inline expansion stack / outlined DFS +
				// depth cap), so the helpers' inline depth counter is
				// not incremented here.
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, p_block_reg)));
				append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, callee_stack_off)));
				HashSet<int> skip_place;
				{
					auto cit = build->temp_skip_cache.find(p_target);
					if (cit) {
						skip_place = cit->value;
					} else {
						LiftPrescan tpre2;
						String treason2;
						if (prescan_code(p_target->_code_ptr, p_target->_code_size, p_target->_default_arg_ptr, p_target->_default_arg_count, tpre2, treason2)) {
							Vector<int> temp_slots;
							for (int ti = 0; p_target->temporary_slots.size() > ti; ti++) {
								temp_slots.push_back(p_target->temporary_slots[ti].first);
							}
							skip_place = compute_temp_skip_set(temp_slots, p_target->_code_ptr, tpre2);
							free_prescan(tpre2);
						}
						build->temp_skip_cache.insert(p_target, skip_place);
					}
				}
				for (int cs = 0; p_target->_stack_size > cs; cs++) {
					if (skip_place.has(cs)) {
						continue;
					}
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(cs) * variant_size + int64_t(nprobe.type_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(cs) * variant_size + int64_t(nprobe.int_data_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(cs) * variant_size + int64_t(nprobe.int_data_off) + 8, build->t0_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
				}
				for (int ai = 0; p_argc > ai; ai++) {
					const int src_word = body.code[p_cur_ip + 2 + ai];
					const GDScriptDataType &at = p_target->argument_types[ai];
					const int dst_slot = GDScriptFunction::FIXED_ADDRESSES_MAX + ai;
					const MIR_label_t copy_label = MIR_new_label(ctx);
					const MIR_label_t next_label = MIR_new_label(ctx);
					emit_ptr_compute(src_word, build->ia_reg, mismatch_label);
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(nprobe.type_off), build->ia_reg, 0, MIR_scale_t(1))));
					if (at.has_type()) {
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, mismatch_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(at.builtin_type))));
						append_insn(copy_label);
					} else {
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->t0_reg)));
						if (dst_slot * variant_size != 0) {
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, int64_t(dst_slot) * variant_size)));
						}
						emit_call2(build->vassign_import_item, build->ib_reg, build->ia_reg);
						emit_jmp(next_label);
						append_insn(copy_label);
					}
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off), build->ia_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(nprobe.type_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->tag_reg)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dst_slot) * variant_size + int64_t(nprobe.int_data_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ib_reg)));
					if (at.has_type() && jit_tag_payload_words(int(at.builtin_type)) > 1) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off) + 8, build->ia_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dst_slot) * variant_size + int64_t(nprobe.int_data_off) + 8, build->t0_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ib_reg)));
					}
					append_insn(next_label);
				}
				// Refcounted self and script class reference counts must go
				// through the checked Variant helpers: generated code must not
				// race atomic reference counters or bypass notifications.
				// Methods that never touch fixed slots skip this materialization.
				const uint8_t fixed_mask = get_fixed_mask(p_target);
				if (fixed_mask & (1u << GDScriptFunction::ADDR_STACK_SELF)) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(nprobe.type_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::OBJECT))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t0_reg)));
					emit_load_instance(build->ib_reg);
					emit_call2(build->self_import_item, build->ia_reg, build->ib_reg);
				}
				if (fixed_mask & (1u << GDScriptFunction::ADDR_STACK_CLASS)) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(variant_size) + int64_t(nprobe.type_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::OBJECT))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t0_reg)));
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, variant_size)));
					append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, build->class_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(uintptr_t(static_cast<Object *>(p_target->get_script()))))));
				}
				for (int ti = 0; p_target->temporary_slots.size() > ti; ti++) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(p_target->temporary_slots[ti].first) * variant_size + int64_t(nprobe.type_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(p_target->temporary_slots[ti].second))));
				}
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, p_block_reg)));
				append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(offsetof(JITInlineBlock, result)))));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(nprobe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off) + 8, build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
				emit_jmp(prep_done_label);
				if (!dynamic_instance) {
					append_insn(prep_helper_label);
					emit_dispatch_block(body.ctx_reg, JIT_KIND_INLINE_PREPARE_ONLY, prep_args_id, p_cur_ip, target_imm, p_block_reg);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_bf(p_fail_label);
				}
				append_insn(prep_done_label);
			} else {
				if (dynamic_instance) {
					emit_jmp(p_fail_label);
				} else {
					emit_dispatch_block(body.ctx_reg, JIT_KIND_INLINE_PREPARE_ONLY, prep_args_id, p_cur_ip, target_imm, p_block_reg);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_bf(p_fail_label);
				}
			}
		};
		const auto emit_native_finish = [&](GDScriptFunction *p_target, MIR_reg_t p_block_reg, int p_dst_word, int p_cur_ip, MIR_label_t p_fail_label, MIR_label_t p_after_label, bool p_depth_counted, int p_result_type = -1) {
			const int32_t finish_vals[1] = { int32_t(p_dst_word) };
			const int finish_args_id = append_custom_args(body.tier_data, finish_vals, 1);
			const FastProbe &nprobe = fast_probe();
			const int64_t variant_size = int64_t(sizeof(Variant));
			const int64_t target_imm = int64_t(uintptr_t(p_target));
			const bool native_finish_ok = nprobe.ok && nprobe.int_data_off == nprobe.float_data_off && (0 > p_dst_word || (addr_type_of(p_dst_word) == GDScriptFunction::ADDR_TYPE_STACK && body.fn->_stack_size > (p_dst_word & GDScriptFunction::ADDR_MASK)) || addr_type_of(p_dst_word) == GDScriptFunction::ADDR_TYPE_CONSTANT || addr_type_of(p_dst_word) == GDScriptFunction::ADDR_TYPE_MEMBER || addr_type_of(p_dst_word) == JIT_ADDR_SHADOW);
			if (native_finish_ok) {
				const MIR_label_t finish_helper_label = MIR_new_label(ctx);
				const int64_t callee_stack_off = int64_t(sizeof(JITInlineBlock)) + int64_t(sizeof(Variant *)) * int64_t(p_target->_instruction_args_size);
				if (p_dst_word >= 0) {
					const MIR_label_t copy_label = MIR_new_label(ctx);
					const MIR_label_t done_label = MIR_new_label(ctx);
					emit_ptr_compute(p_dst_word, build->ia_reg, finish_helper_label);
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, p_block_reg)));
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, int64_t(offsetof(JITInlineBlock, result)))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(nprobe.type_off), build->ib_reg, 0, MIR_scale_t(1))));
					if (body.tier == GDScriptMIRJIT::TierMode::Tier2 && p_result_type >= 0) {
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, finish_helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(p_result_type))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(nprobe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(p_result_type))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off), build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
						if (p_result_type == int(Variant::VECTOR2) || p_result_type == int(Variant::VECTOR3)) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off) + 8, build->ib_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off) + 8, build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
						}
						if (p_result_type == int(Variant::VECTOR3)) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off) + 16, build->ib_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off) + 16, build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
						}
					} else {
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
						emit_call2(build->vassign_import_item, build->ia_reg, build->ib_reg);
						emit_jmp(done_label);
						append_insn(copy_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off), build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(nprobe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->tag_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(nprobe.int_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
					}
					append_insn(done_label);
				}
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, p_block_reg)));
				append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, callee_stack_off)));
				for (int ds = 0; p_target->_stack_size > ds; ds++) {
					if (ds == GDScriptFunction::ADDR_STACK_CLASS) {
						continue;
					}
					if (ds == GDScriptFunction::ADDR_STACK_NIL) {
						continue;
					}
					if (ds == GDScriptFunction::ADDR_STACK_SELF && !(get_fixed_mask(p_target) & (1u << GDScriptFunction::ADDR_STACK_SELF))) {
						continue;
					}
					{
						bool proven_trivial = false;
						for (int ti = 0; p_target->temporary_slots.size() > ti; ti++) {
							const Variant::Type tt = p_target->temporary_slots[ti].second;
							if (p_target->temporary_slots[ti].first == ds && jit_tag_is_trivial(int(tt))) {
								proven_trivial = true;
								break;
							}
						}
						if (!proven_trivial && ds >= GDScriptFunction::FIXED_ADDRESSES_MAX && GDScriptFunction::FIXED_ADDRESSES_MAX + int(p_target->argument_types.size()) > ds) {
							const GDScriptDataType &at = p_target->argument_types[ds - GDScriptFunction::FIXED_ADDRESSES_MAX];
							if (at.kind == GDScriptDataType::BUILTIN && jit_tag_is_trivial(int(at.builtin_type)) && !at.has_container_element_types()) {
								proven_trivial = true;
							}
						}
						if (proven_trivial) {
							continue;
						}
					}
					const MIR_label_t skip_label = MIR_new_label(ctx);
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(ds) * variant_size + int64_t(nprobe.type_off), build->t0_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, skip_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, skip_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, skip_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, skip_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t0_reg)));
					if (ds * variant_size != 0) {
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(ds) * variant_size)));
					}
					emit_call1(build->vdtor_import_item, build->ia_reg);
					append_insn(skip_label);
				}
				{
					const MIR_label_t skip_label = MIR_new_label(ctx);
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, p_block_reg)));
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(offsetof(JITInlineBlock, result)))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(nprobe.type_off), build->ia_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, skip_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, skip_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, skip_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, skip_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
					emit_call1(build->vdtor_import_item, build->ia_reg);
					append_insn(skip_label);
				}
				if (p_depth_counted) {
					emit_depth_delta(-1);
				}
				emit_jmp(p_after_label);
				append_insn(finish_helper_label);
				emit_dispatch_block(body.ctx_reg, JIT_KIND_INLINE_FINISH, finish_args_id, p_cur_ip, target_imm, p_block_reg);
				emit_beq_imm(body.err3_label, 3, build->res_reg);
				emit_bf(p_fail_label);
				if (p_depth_counted) {
					emit_depth_delta(-1);
				}
				emit_jmp(p_after_label);
			} else {
				emit_dispatch_block(body.ctx_reg, JIT_KIND_INLINE_FINISH, finish_args_id, p_cur_ip, target_imm, p_block_reg);
				emit_beq_imm(body.err3_label, 3, build->res_reg);
				emit_bf(p_fail_label);
				if (p_depth_counted) {
					emit_depth_delta(-1);
				}
				emit_jmp(p_after_label);
			}
		};
		const auto emit_inline_child = [&](GDScriptFunction *p_target, GDScriptMIRJIT::Entry *p_tentry, MIR_reg_t p_block_reg, int p_dst_word, int p_callsite_args_id, MIR_label_t p_finish_label, MIR_label_t p_after_label, int p_cur_ip) {
			const int64_t target_imm = int64_t(uintptr_t(p_target));
			LiftPrescan tpre;
			String treason;
			if (prescan_code(p_target->_code_ptr, p_target->_code_size, p_target->_default_arg_ptr, p_target->_default_arg_count, tpre, treason)) {
				BodyEmit child;
				child.build = build;
				child.fn = p_target;
				child.entry = p_tentry;
				child.tier_data = body.tier_data;
				child.code = p_target->_code_ptr;
				child.prescan = &tpre;
				child.ctx_reg = p_block_reg;
				child.err3_label = p_finish_label;
				child.is_top = false;
				child.expansion_stack = body.expansion_stack;
				child.self_depth = p_target == body.fn ? body.self_depth + 1 : 0;
				child.tier = body.tier;
				expansion_inc(p_target);
				emit_body(child);
				expansion_dec(p_target);
				for (int si = 0; child.stubs.size() > si; si++) {
					const BodyEmit::Stub stub = child.stubs.write[si];
					append_insn(stub.label);
					if (child.promo) {
						const PromotedLoopInfo *sinfo = nullptr;
						for (const KeyValue<int, PromotedLoopInfo> &kv : child.promo_loops) {
							if (stub.ip >= kv.value.begin_ip && stub.ip < kv.value.end_ip) {
								sinfo = &kv.value;
								break;
							}
						}
						if (sinfo) {
							const MIR_label_t sskip = MIR_new_label(ctx);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, child.promo->stack_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, stack)), p_block_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BF, MIR_new_label_op(ctx, sskip), MIR_new_reg_op(ctx, child.promo->flag_reg)));
							emit_promo_store(sinfo->counter_slot, child.promo->counter_reg, 1, child.promo->stack_reg);
							emit_promo_store(sinfo->iter_slot, child.promo->iter_reg, 1, child.promo->stack_reg);
							for (int ai = 0; sinfo->accumulators.size() > ai; ai++) {
								auto ait = child.promo->slot_regs.find(sinfo->accumulators[ai].first);
								if (ait) {
									emit_promo_store(sinfo->accumulators[ai].first, ait->value, sinfo->accumulators[ai].second, child.promo->stack_reg);
								}
							}
							append_insn(sskip);
						}
					}
					if (child.typed_active && child.promo) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, child.promo->stack_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, stack)), p_block_reg, 0, MIR_scale_t(1))));
						for (const KeyValue<int, int> &kv : child.typed_slots) {
							const int slot = kv.key;
							const int ty = kv.value;
							if (ty == 1 || ty == 2) {
								auto it = child.promo->slot_regs.find(slot);
								if (it) {
									emit_promo_store(slot, it->value, ty, child.promo->stack_reg);
								}
							} else {
								promo_struct_store_slot(child.promo, slot, ty, child.promo->stack_reg);
							}
						}
					}
					const int32_t resume_vals[3] = { int32_t(stub.ip), int32_t(p_dst_word), int32_t(p_callsite_args_id) };
					const int resume_args_id = append_custom_args(body.tier_data, resume_vals, 3);
					emit_dispatch_block(body.ctx_reg, JIT_KIND_INLINE_DEOPT_RESUME, resume_args_id, stub.ip, target_imm, p_block_reg);
					promo_reload_typed_word(p_dst_word);
					emit_jmp(p_after_label);
				}
				if (child.promo) {
					memdelete(child.promo);
					child.promo = nullptr;
				}
				free_prescan(tpre);
			} else {
				emit_jmp(fail_for(p_cur_ip));
			}
		};
		int next_leader = 0;
		MIR_label_t pending_after_label = nullptr;
		struct FusedAssignInfo {
			bool ok = false;
			int assign_ip = -1;
			int assign_op = 0;
			int assign_incr = 0;
			int final_word = 0;
			int final_slot = -1;
		};
		HashSet<int> fused_skip_ips;
		const auto check_fused_assign = [&](int p_insn_idx, int p_temp_word, int p_result_type) -> FusedAssignInfo {
			FusedAssignInfo fi;
			if (0 >= body.fn->_temp_base) {
				return fi;
			}
			if (addr_type_of(p_temp_word) != GDScriptFunction::ADDR_TYPE_STACK) {
				return fi;
			}
			const int temp_slot = p_temp_word & GDScriptFunction::ADDR_MASK;
			if (0 > temp_slot || temp_slot < body.fn->_temp_base || body.fn->_stack_size <= temp_slot) {
				return fi;
			}
			const int *fcode = body.code;
			const LiftInsn *next_insn = nullptr;
			for (int j = p_insn_idx + 1; pre->insn_count > j; j++) {
				if (pre->insns[j].opcode != GDScriptFunction::OPCODE_LINE) {
					next_insn = &pre->insns[j];
					break;
				}
			}
			if (!next_insn) {
				return fi;
			}
			const int aop = next_insn->opcode;
			if (aop != GDScriptFunction::OPCODE_ASSIGN && aop != GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN) {
				return fi;
			}
			if (aop == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN && fcode[next_insn->ip + 3] != p_result_type) {
				return fi;
			}
			if (fcode[next_insn->ip + 2] != p_temp_word) {
				return fi;
			}
			const int dstw = fcode[next_insn->ip + 1];
			if (addr_type_of(dstw) != GDScriptFunction::ADDR_TYPE_STACK) {
				return fi;
			}
			const int ds = dstw & GDScriptFunction::ADDR_MASK;
			if (0 > ds || body.fn->_stack_size <= ds || ds == temp_slot) {
				return fi;
			}
			fi.ok = true;
			fi.assign_ip = next_insn->ip;
			fi.assign_op = aop;
			fi.assign_incr = next_insn->incr;
			fi.final_word = dstw;
			fi.final_slot = ds;
			return fi;
		};
		const auto get_direct_import = [&](const char *p_name) -> MIR_item_t {
			String key(p_name);
			MIR_item_t *found = build->direct_imports.getptr(key);
			if (found) {
				return *found;
			}
			MIR_item_t imp = MIR_new_import(ctx, p_name);
			build->direct_imports.insert(key, imp);
			return imp;
		};
		const auto emit_method_args = [&](const BuiltinMethodSpec *p_spec, int p_argc, const int *p_words, MIR_reg_t p_r0, MIR_reg_t p_r1, MIR_reg_t p_r2, MIR_reg_t p_stack, MIR_label_t p_fail) {
			const FastProbe &mprobe = fast_probe();
			const int64_t mvs = int64_t(sizeof(Variant));
			MIR_reg_t regs[3] = { p_r0, p_r1, p_r2 };
			for (int ai = 0; ai < 3; ai++) {
				if (ai >= p_argc) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, regs[ai]), MIR_new_int_op(ctx, p_spec->default_args[ai])));
					continue;
				}
				const int word = p_words[ai];
				const int kind = (p_spec->arg_kinds >> (2 * ai)) & 3;
				if (kind == MAK_VARIANT_PTR) {
					emit_ptr_compute(word, regs[ai], p_fail);
					continue;
				}
				const int slot = word & GDScriptFunction::ADDR_MASK;
				const bool want_bool = kind == MAK_BOOL;
				if (addr_type_of(word) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
					const Variant &cv = body.fn->_constants_ptr[slot];
					if (want_bool) {
						if (cv.get_type() != Variant::BOOL) {
							emit_jmp(p_fail);
						} else {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, regs[ai]), MIR_new_int_op(ctx, bool(cv) ? 1 : 0)));
						}
					} else {
						if (cv.get_type() != Variant::INT) {
							emit_jmp(p_fail);
						} else {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, regs[ai]), MIR_new_int_op(ctx, int64_t(cv))));
						}
					}
				} else {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(slot) * mvs + int64_t(mprobe.type_off), p_stack, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, p_fail), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(want_bool ? Variant::BOOL : Variant::INT))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, regs[ai]), MIR_new_mem_op(ctx, want_bool ? MIR_T_U8 : MIR_T_I64, int64_t(slot) * mvs + int64_t(mprobe.int_data_off), p_stack, 0, MIR_scale_t(1))));
				}
			}
		};
		const auto emit_static_specialized = [&](int p_opcode, int p_cur_ip, int p_incr, int p_ret_word, int p_argc, const int *p_arg_words, const BuiltinMethodSpec *p_spec) -> bool {
			if (!fast_probe().ok || p_argc < 1 || p_argc > 4) {
				return false;
			}
			const int rslot = p_ret_word & GDScriptFunction::ADDR_MASK;
			bool ok = addr_type_of(p_ret_word) == GDScriptFunction::ADDR_TYPE_STACK && rslot >= 0 && body.fn->_stack_size > rslot;
			if (ok) {
				int tmp = 0;
				if (promo_reg_for(rslot, tmp) || (body.typed_active && body.typed_slots.has(rslot))) {
					ok = false;
				}
			}
			int need[4] = { 0, 0, 0, 0 }; // 0 = double, 1 = int
			if (p_spec->static_special == SS_VEC2_FROM_ANGLE) {
				need[0] = 0;
			} else if (p_spec->static_special == SS_COLOR_FROM_HSV) {
				need[0] = need[1] = need[2] = 0;
				if (p_argc == 4) {
					need[3] = 0;
				}
			} else if (p_spec->static_special == SS_STRING_CHR) {
				need[0] = 1;
			} else {
				ok = false;
			}
			for (int ai = 0; ok && p_argc > ai; ai++) {
				const int w = p_arg_words[ai];
				const int sl = w & GDScriptFunction::ADDR_MASK;
				if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
					if (sl < 0 || body.fn->_stack_size <= sl || (body.typed_active && body.typed_slots.has(sl))) {
						ok = false;
					}
				} else if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
					if (!body.fn->_constants_ptr || sl < 0 || body.fn->_constant_count <= sl) {
						ok = false;
					} else {
						const Variant::Type vt = body.fn->_constants_ptr[sl].get_type();
						if ((need[ai] == 0 && vt != Variant::INT && vt != Variant::FLOAT) || (need[ai] == 1 && vt != Variant::INT)) {
							ok = false;
						}
					}
				} else {
					ok = false;
				}
			}
			if (!ok) {
				return false;
			}
			const FastProbe &probe = fast_probe();
			const int64_t vs = int64_t(sizeof(Variant));
			const MIR_label_t fb = MIR_new_label(ctx);
			const MIR_label_t after = MIR_new_label(ctx);
			const MIR_reg_t stack = ensure_stack();
			for (int ai = 0; p_argc > ai; ai++) {
				const int w = p_arg_words[ai];
				if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
					const int sl = w & GDScriptFunction::ADDR_MASK;
					int pt = 0;
					const MIR_reg_t pr = promo_reg_for(sl, pt);
					if (pr) {
						emit_promo_store(sl, pr, pt, stack);
					}
				}
			}
			emit_ptr_compute(p_ret_word, build->ia_reg, fb);
			const auto load_double = [&](const int w, MIR_reg_t dreg) {
				const int sl = w & GDScriptFunction::ADDR_MASK;
				if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
					const Variant &cv = body.fn->_constants_ptr[sl];
					const double dv = cv.get_type() == Variant::INT ? double(int64_t(cv)) : double(cv);
					append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, dreg), MIR_new_double_op(ctx, dv)));
				} else {
					const MIR_label_t dbl = MIR_new_label(ctx);
					const MIR_label_t done = MIR_new_label(ctx);
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(sl) * vs + int64_t(probe.type_off), stack, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dbl), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
					append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(sl) * vs + int64_t(probe.int_data_off), stack, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, build->walk_reg)));
					emit_jmp(done);
					append_insn(dbl);
					append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, dreg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(sl) * vs + int64_t(probe.float_data_off), stack, 0, MIR_scale_t(1))));
					append_insn(done);
				}
			};
			const auto load_int = [&](const int w, MIR_reg_t ireg) {
				const int sl = w & GDScriptFunction::ADDR_MASK;
				if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, ireg), MIR_new_int_op(ctx, int64_t(body.fn->_constants_ptr[sl]))));
				} else {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(sl) * vs + int64_t(probe.type_off), stack, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, ireg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(sl) * vs + int64_t(probe.int_data_off), stack, 0, MIR_scale_t(1))));
				}
			};
			if (p_spec->static_special == SS_VEC2_FROM_ANGLE) {
				load_double(p_arg_words[0], build->da_reg);
				append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->from_angle_proto_item), MIR_new_ref_op(ctx, build->from_angle_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->da_reg)));
			} else if (p_spec->static_special == SS_COLOR_FROM_HSV) {
				load_double(p_arg_words[0], build->da_reg);
				load_double(p_arg_words[1], build->db_reg);
				load_double(p_arg_words[2], build->dc_reg);
				if (p_argc == 4) {
					load_double(p_arg_words[3], build->dd_reg);
				} else {
					append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->dd_reg), MIR_new_double_op(ctx, 1.0)));
				}
				append_insn(MIR_new_call_insn(ctx, size_t(8), MIR_new_ref_op(ctx, build->color_from_hsv_proto_item), MIR_new_ref_op(ctx, build->color_from_hsv_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, build->dc_reg), MIR_new_reg_op(ctx, build->dd_reg)));
			} else {
				load_int(p_arg_words[0], build->ib_reg);
				append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, build->string_chr_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
			}
			append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
			emit_jmp(after);
			append_insn(fb);
			if (body.promo && body.promo->active && body.promo->active_loop) {
				promo_sync_loop(*body.promo->active_loop, true);
			}
			promo_sync_typed();
			const int args_id = append_args_for(body.tier_data, body.code, p_cur_ip, p_incr);
			emit_dispatch_imm(body.ctx_reg, p_opcode, args_id, p_cur_ip, 0, 0);
			emit_beq_imm(body.err3_label, 3, build->res_reg);
			emit_bf(fail_for(p_cur_ip));
			if (body.promo && body.promo->active && body.promo->active_loop) {
				promo_reload_loop(*body.promo->active_loop);
			}
			promo_reload_typed();
			append_insn(after);
			return true;
		};
		const auto emit_vector_method_specialized = [&](int p_opcode, int p_cur_ip, int p_incr, int p_ret_word, int p_argc, const int *p_arg_words, const BuiltinMethodSpec *p_spec) -> bool {
			if (sizeof(real_t) != 4 || !fast_probe().ok || p_spec->is_static || p_spec->scalar_string) {
				return false;
			}
			if (p_spec->type != Variant::VECTOR2 && p_spec->type != Variant::VECTOR3) {
				return false;
			}
			const bool is_v2 = p_spec->type == Variant::VECTOR2;
			enum VecMethodOp {
				VM_NONE = 0,
				VM_LENGTH,
				VM_LENGTH_SQ,
				VM_NORMALIZED,
				VM_DOT,
				VM_DIST,
				VM_DIST_SQ,
				VM_LERP,
				VM_CROSS,
			};
			VecMethodOp vop = VM_NONE;
			int need_argc = 0;
			const StringName vname(p_spec->name);
			if (vname == StringName("length")) {
				vop = VM_LENGTH;
				need_argc = 0;
			} else if (vname == StringName("length_squared")) {
				vop = VM_LENGTH_SQ;
				need_argc = 0;
			} else if (vname == StringName("normalized")) {
				vop = VM_NORMALIZED;
				need_argc = 0;
			} else if (vname == StringName("dot")) {
				vop = VM_DOT;
				need_argc = 1;
			} else if (vname == StringName("distance_to")) {
				vop = VM_DIST;
				need_argc = 1;
			} else if (vname == StringName("distance_squared_to")) {
				vop = VM_DIST_SQ;
				need_argc = 1;
			} else if (vname == StringName("lerp")) {
				vop = VM_LERP;
				need_argc = 2;
			} else if (!is_v2 && vname == StringName("cross")) {
				vop = VM_CROSS;
				need_argc = 1;
			}
			if (vop == VM_NONE || p_argc != need_argc) {
				return false;
			}
			const int rslot = p_ret_word & GDScriptFunction::ADDR_MASK;
			if (addr_type_of(p_ret_word) != GDScriptFunction::ADDR_TYPE_STACK || rslot < 0 || rslot >= body.fn->_stack_size) {
				return false;
			}
			const bool ret_is_vec = vop == VM_NORMALIZED || vop == VM_LERP || vop == VM_CROSS;
			const int spec_st = slot_type_from_variant(p_spec->type);
			int rkind = 0; // 0 stack memory, 1 promoted float, 2 promoted struct, 3 temp float, 4 temp struct
			if (ret_is_vec) {
				if (temp_slot_type(rslot) == spec_st) {
					rkind = 4;
				} else if (auto dtit = body.typed_slots.find(rslot); dtit && dtit->value == spec_st) {
					rkind = 2;
				} else {
					int tmp_slot = 0;
					if (promo_reg_for(rslot, tmp_slot) || (body.typed_active && body.typed_slots.has(rslot))) {
						return false;
					}
				}
			} else {
				if (is_temp_scalar_slot(rslot, 2)) {
					rkind = 3;
				} else {
					int tmp_slot = 0;
					const MIR_reg_t pr = promo_reg_for(rslot, tmp_slot);
					if (pr && tmp_slot == 2) {
						rkind = 1;
					} else if (pr || (body.typed_active && body.typed_slots.has(rslot))) {
						return false;
					}
				}
			}
			const int base_word = body.code[p_cur_ip + 2 + p_argc];
			const auto check_vec_operand = [&](int w, bool &r_virtual, int &r_slot) -> bool {
				r_virtual = false;
				r_slot = -1;
				const int at = addr_type_of(w);
				const int sl = w & GDScriptFunction::ADDR_MASK;
				if (at == GDScriptFunction::ADDR_TYPE_STACK) {
					if (sl < 0 || sl >= body.fn->_stack_size) {
						return false;
					}
					if (temp_struct_regs.has(sl) && temp_slot_type(sl) == spec_st) {
						r_virtual = true;
						r_slot = sl;
						return true;
					}
					if (auto tit = body.typed_slots.find(sl); tit && tit->value == spec_st) {
						r_virtual = true;
						r_slot = sl;
						return true;
					}
					int tmp_slot = 0;
					if (promo_reg_for(sl, tmp_slot) || (body.typed_active && body.typed_slots.has(sl))) {
						return false;
					}
					return true;
				}
				if (at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
					return body.fn->_constants_ptr && sl >= 0 && sl < body.fn->_constant_count;
				}
				return false;
			};
			bool base_virtual = false;
			int base_virtual_slot = -1;
			if (!check_vec_operand(base_word, base_virtual, base_virtual_slot)) {
				return false;
			}
			bool arg0_virtual = false;
			int arg0_virtual_slot = -1;
			if (need_argc >= 1 && !check_vec_operand(p_arg_words[0], arg0_virtual, arg0_virtual_slot)) {
				return false;
			}
			if (need_argc >= 2) {
				const int w = p_arg_words[1];
				const int at = addr_type_of(w);
				const int sl = w & GDScriptFunction::ADDR_MASK;
				if (at == GDScriptFunction::ADDR_TYPE_STACK) {
					if (sl < 0 || sl >= body.fn->_stack_size) {
						return false;
					}
					if (auto tit = body.typed_slots.find(sl); tit && tit->value != 1 && tit->value != 2) {
						return false;
					}
				} else if (at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
					if (!body.fn->_constants_ptr || sl < 0 || sl >= body.fn->_constant_count) {
						return false;
					}
				} else {
					return false;
				}
			}
			const FastProbe &probe = fast_probe();
			const int64_t vs = int64_t(sizeof(Variant));
			const MIR_label_t v_fb = MIR_new_label(ctx);
			const MIR_label_t v_after = MIR_new_label(ctx);
			const MIR_reg_t stack = ensure_stack();
			for (int ai = 0; p_argc > ai; ai++) {
				const int w = p_arg_words[ai];
				if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
					const int sl = w & GDScriptFunction::ADDR_MASK;
					int pt = 0;
					const MIR_reg_t pr = promo_reg_for(sl, pt);
					if (pr) {
						emit_promo_store(sl, pr, pt, stack);
					}
				}
			}
			Vector<MIR_reg_t> temp_dest_vec_regs;
			MIR_reg_t temp_dest_float_reg = 0;
			if (rkind == 3) {
				temp_dest_float_reg = new_temp_float_reg();
				temp_float_regs[rslot] = temp_dest_float_reg;
			} else if (rkind == 4) {
				const int dcount = is_v2 ? 2 : 3;
				temp_dest_vec_regs.resize(dcount);
				for (int ci = 0; ci < dcount; ci++) {
					temp_dest_vec_regs.write[ci] = new_temp_reg(MIR_T_F, "tempres");
				}
				temp_struct_regs.insert(rslot, temp_dest_vec_regs);
			}
			const auto store_vec_result = [&](const MIR_reg_t *p_regs, int p_count) {
				if (rkind == 2 || rkind == 4) {
					for (int ci = 0; ci < p_count; ci++) {
						const MIR_reg_t dreg = rkind == 2 ? promo_vec_reg(rslot, ci) : temp_dest_vec_regs[ci];
						append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, p_regs[ci])));
						if (rkind == 2) {
							promo_mark_dirty(body.promo, rslot, ci);
						}
					}
					return;
				}
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(p_spec->type))));
				for (int ci = 0; ci < p_count; ci++) {
					append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off) + ci * 4, build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, p_regs[ci])));
				}
			};
			const auto store_float_result = [&](MIR_reg_t p_freg) {
				if (rkind == 1) {
					int dty = 0;
					const MIR_reg_t dreg = promo_reg_for(rslot, dty);
					append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, p_freg)));
					append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, build->da_reg)));
					return;
				}
				if (rkind == 3) {
					append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, temp_dest_float_reg), MIR_new_reg_op(ctx, p_freg)));
					return;
				}
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
				append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, p_freg)));
				append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(probe.float_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
			};
			const auto emit_sqrtf = [&](MIR_reg_t p_dst, MIR_reg_t p_src) {
				append_insn(MIR_new_call_insn(ctx, size_t(4), MIR_new_ref_op(ctx, build->vec_sqrtf_proto_item), MIR_new_ref_op(ctx, build->vec_sqrtf_import_item), MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_src)));
			};
			if (rkind == 0) {
				emit_ptr_compute(p_ret_word, build->ia_reg, v_fb);
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 1)));
				append_insn(MIR_new_insn(ctx, MIR_LSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg)));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(jit_trivial_tag_mask()))));
				append_insn(MIR_new_insn(ctx, MIR_AND, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t1_reg)));
				append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, v_fb), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
			}
			const auto load_virtual_vec_components = [&](int p_slot, MIR_reg_t p_r0, MIR_reg_t p_r1, MIR_reg_t p_r2) {
				MIR_reg_t srcs[3] = { p_r0, p_r1, p_r2 };
				const int count = is_v2 ? 2 : 3;
				for (int ci = 0; ci < count; ci++) {
					MIR_reg_t cr = 0;
					if (auto *tv = temp_struct_regs.getptr(p_slot)) {
						cr = (*tv)[ci];
					} else {
						cr = promo_vec_reg(p_slot, ci);
					}
					append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, srcs[ci]), MIR_new_reg_op(ctx, cr)));
				}
			};
			if (base_virtual) {
				load_virtual_vec_components(base_virtual_slot, build->fa_reg, build->fb_reg, build->fc_reg);
			} else {
				emit_ptr_compute(base_word, build->ib_reg, v_fb);
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ib_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, v_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(p_spec->type))));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off), build->ib_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fb_reg), MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off) + 4, build->ib_reg, 0, MIR_scale_t(1))));
				if (!is_v2) {
					append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fc_reg), MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off) + 8, build->ib_reg, 0, MIR_scale_t(1))));
				}
			}
			if (need_argc >= 1) {
				if (arg0_virtual) {
					load_virtual_vec_components(arg0_virtual_slot, build->fd_reg, build->fe_reg, build->ff_reg);
				} else {
					emit_ptr_compute(p_arg_words[0], build->ib_reg, v_fb);
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ib_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, v_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(p_spec->type))));
					append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fd_reg), MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off), build->ib_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fe_reg), MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off) + 4, build->ib_reg, 0, MIR_scale_t(1))));
					if (!is_v2) {
						append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->ff_reg), MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off) + 8, build->ib_reg, 0, MIR_scale_t(1))));
					}
				}
			}
			if (need_argc >= 2) {
				const int w1 = p_arg_words[1];
				const int at1 = addr_type_of(w1);
				const int sl1 = w1 & GDScriptFunction::ADDR_MASK;
				if (at1 == GDScriptFunction::ADDR_TYPE_CONSTANT) {
					const Variant &cv = body.fn->_constants_ptr[sl1];
					if (cv.get_type() == Variant::INT) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(cv))));
						append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, build->ia_reg)));
					} else {
						append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_double_op(ctx, double(cv))));
					}
					append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->db_reg)));
				} else if (auto fit = temp_float_regs.find(sl1)) {
					append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, fit->value)));
				} else if (auto iit = temp_int_regs.find(sl1)) {
					append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, iit->value)));
					append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->db_reg)));
				} else {
					int st1 = 0;
					const MIR_reg_t sreg1 = promo_reg_for(sl1, st1);
					if (sreg1 && st1 == 2) {
						append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, sreg1)));
					} else if (sreg1 && st1 == 1) {
						append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, sreg1)));
						append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->db_reg)));
					} else {
						emit_ptr_compute(w1, build->ib_reg, v_fb);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, v_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
						append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(probe.float_data_off), build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->db_reg)));
					}
				}
			}
			const MIR_reg_t vec_regs_v2[2] = { build->fd_reg, build->fe_reg };
			const MIR_reg_t vec_regs_v3[3] = { build->fd_reg, build->fe_reg, build->ff_reg };
			const MIR_reg_t vec_regs_src_v2[2] = { build->fa_reg, build->fb_reg };
			const MIR_reg_t vec_regs_src_v3[3] = { build->fa_reg, build->fb_reg, build->fc_reg };
			if (vop == VM_LENGTH_SQ || vop == VM_LENGTH || vop == VM_NORMALIZED) {
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fa_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fb_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FADD, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				if (!is_v2) {
					append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fc_reg)));
					append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fh_reg)));
					append_insn(MIR_new_insn(ctx, MIR_FADD, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				}
			}
			if (vop == VM_LENGTH_SQ) {
				store_float_result(build->fg_reg);
			} else if (vop == VM_LENGTH) {
				emit_sqrtf(build->fh_reg, build->fg_reg);
				store_float_result(build->fh_reg);
			} else if (vop == VM_NORMALIZED) {
				const MIR_label_t v_zero = MIR_new_label(ctx);
				append_insn(MIR_new_insn(ctx, MIR_FBNE, MIR_new_label_op(ctx, v_fb), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_float_op(ctx, std::numeric_limits<float>::max())));
				append_insn(MIR_new_insn(ctx, MIR_FBGT, MIR_new_label_op(ctx, v_fb), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_float_op(ctx, 0.0f)));
				append_insn(MIR_new_insn(ctx, MIR_FBEQ, MIR_new_label_op(ctx, v_zero), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				emit_sqrtf(build->fh_reg, build->fg_reg);
				append_insn(MIR_new_insn(ctx, MIR_FDIV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FDIV, MIR_new_reg_op(ctx, build->fb_reg), MIR_new_reg_op(ctx, build->fb_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				if (!is_v2) {
					append_insn(MIR_new_insn(ctx, MIR_FDIV, MIR_new_reg_op(ctx, build->fc_reg), MIR_new_reg_op(ctx, build->fc_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				}
				store_vec_result(is_v2 ? vec_regs_src_v2 : vec_regs_src_v3, is_v2 ? 2 : 3);
				emit_jmp(v_after);
				append_insn(v_zero);
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_float_op(ctx, 0.0f)));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fb_reg), MIR_new_float_op(ctx, 0.0f)));
				if (!is_v2) {
					append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fc_reg), MIR_new_float_op(ctx, 0.0f)));
				}
				store_vec_result(is_v2 ? vec_regs_src_v2 : vec_regs_src_v3, is_v2 ? 2 : 3);
			} else if (vop == VM_DOT) {
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fa_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fd_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fb_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fe_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FADD, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				if (!is_v2) {
					append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fc_reg)));
					append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->ff_reg)));
					append_insn(MIR_new_insn(ctx, MIR_FADD, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				}
				store_float_result(build->fg_reg);
			} else if (vop == VM_DIST_SQ || vop == VM_DIST) {
				if (is_v2) {
					append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fd_reg)));
					append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, build->fb_reg), MIR_new_reg_op(ctx, build->fb_reg), MIR_new_reg_op(ctx, build->fe_reg)));
				} else {
					append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fd_reg), MIR_new_reg_op(ctx, build->fa_reg)));
					append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, build->fb_reg), MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fb_reg)));
					append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, build->fc_reg), MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->fc_reg)));
				}
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fa_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fb_reg), MIR_new_reg_op(ctx, build->fb_reg), MIR_new_reg_op(ctx, build->fb_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FADD, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fb_reg)));
				if (!is_v2) {
					append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fc_reg), MIR_new_reg_op(ctx, build->fc_reg), MIR_new_reg_op(ctx, build->fc_reg)));
					append_insn(MIR_new_insn(ctx, MIR_FADD, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fc_reg)));
				}
				if (vop == VM_DIST) {
					emit_sqrtf(build->fh_reg, build->fg_reg);
					store_float_result(build->fh_reg);
				} else {
					store_float_result(build->fg_reg);
				}
			} else if (vop == VM_LERP) {
				append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, build->fd_reg), MIR_new_reg_op(ctx, build->fd_reg), MIR_new_reg_op(ctx, build->fa_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fd_reg), MIR_new_reg_op(ctx, build->fd_reg), MIR_new_reg_op(ctx, build->fg_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FADD, MIR_new_reg_op(ctx, build->fd_reg), MIR_new_reg_op(ctx, build->fd_reg), MIR_new_reg_op(ctx, build->fa_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fb_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fg_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FADD, MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fb_reg)));
				if (!is_v2) {
					append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->fc_reg)));
					append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->fg_reg)));
					append_insn(MIR_new_insn(ctx, MIR_FADD, MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->fc_reg)));
				}
				store_vec_result(is_v2 ? vec_regs_v2 : vec_regs_v3, is_v2 ? 2 : 3);
			} else if (vop == VM_CROSS) {
				const MIR_reg_t cross_out[3] = { new_temp_reg(MIR_T_F, "crossx"), new_temp_reg(MIR_T_F, "crossy"), new_temp_reg(MIR_T_F, "crossz") };
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fb_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->ff_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fc_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fe_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, cross_out[0]), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fc_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fd_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fa_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->ff_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, cross_out[1]), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fa_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fe_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fb_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fh_reg), MIR_new_reg_op(ctx, build->fd_reg)));
				append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, cross_out[2]), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fh_reg)));
				store_vec_result(cross_out, 3);
			}
			emit_jmp(v_after);
			append_insn(v_fb);
			if (body.promo && body.promo->active && body.promo->active_loop) {
				promo_sync_loop(*body.promo->active_loop, true);
			}
			promo_sync_typed();
			const int v_args_id = append_args_for(body.tier_data, body.code, p_cur_ip, p_incr);
			emit_dispatch_imm(body.ctx_reg, p_opcode, v_args_id, p_cur_ip, 0, 0);
			emit_beq_imm(body.err3_label, 3, build->res_reg);
			emit_bf(fail_for(p_cur_ip));
			if (body.promo && body.promo->active && body.promo->active_loop) {
				promo_reload_loop(*body.promo->active_loop);
			}
			promo_reload_typed();
			if (rkind == 3) {
				append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, temp_dest_float_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(rslot) * vs + int64_t(probe.float_data_off), ensure_stack(), 0, MIR_scale_t(1))));
			} else if (rkind == 4) {
				const int dcount = is_v2 ? 2 : 3;
				for (int ci = 0; ci < dcount; ci++) {
					append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, temp_dest_vec_regs[ci]), MIR_new_mem_op(ctx, MIR_T_F, int64_t(rslot) * vs + int64_t(probe.int_data_off) + ci * 4, ensure_stack(), 0, MIR_scale_t(1))));
				}
			}
			append_insn(v_after);
			return true;
		};
		if (body.typed_active && body.promo) {
			for (const KeyValue<int, int> &kv : body.typed_slots) {
				if (slot_type_is_struct(kv.value)) {
					if (slot_type_is_pointer_struct(kv.value)) {
						const FastProbe &eprobe = fast_probe();
						const int64_t evs = int64_t(sizeof(Variant));
						const MIR_reg_t estack = ensure_stack();
						const MIR_reg_t eslot = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("eslot_") + itos(build->reg_name_counter++)).utf8().get_data());
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, eslot), MIR_new_reg_op(ctx, estack), MIR_new_int_op(ctx, int64_t(kv.key) * evs)));
						String ekey("gdjit_variant_ensure_struct");
						MIR_item_t *efound = build->direct_imports.getptr(ekey);
						MIR_item_t eimp = efound ? *efound : MIR_new_import(ctx, "gdjit_variant_ensure_struct");
						if (!efound) {
							build->direct_imports.insert(ekey, eimp);
						}
						const MIR_reg_t edummy = MIR_new_func_reg(ctx, func, MIR_T_I64, (String("edummy_") + itos(build->reg_name_counter++)).utf8().get_data());
						append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->ensure_struct_proto_item), MIR_new_ref_op(ctx, eimp), MIR_new_reg_op(ctx, edummy), MIR_new_reg_op(ctx, eslot), MIR_new_int_op(ctx, int64_t(slot_type_to_variant(kv.value)))));
						if (eprobe.ok) {
							// ensure_struct writes the stack slot; keep stack pointer current.
						}
					}
					const int ncomp = slot_type_component_count(kv.value);
					const uint16_t cmask = body.struct_comp_masks.has(kv.key) ? body.struct_comp_masks[kv.key] : uint16_t(0xffff);
					for (int ci = 0; ci < ncomp; ci++) {
						if (cmask & uint16_t(1u << ci)) {
							promo_vec_reg(kv.key, ci);
						}
					}
				}
			}
		}
		HashMap<int, int> branch_target_counts;
		for (int bi = 0; bi < pre->insn_count; bi++) {
			const LiftInsn &binsn = pre->insns[bi];
			const int toff = jump_target_offset(binsn.opcode);
			if (toff >= 0 && binsn.ip + toff < body.fn->_code_size) {
				const int target = body.code[binsn.ip + toff];
				int *tc = branch_target_counts.getptr(target);
				if (tc) {
					(*tc)++;
				} else {
					branch_target_counts.insert(target, 1);
				}
			}
		}
		for (int i = 0; pre->insn_count > i; i++) {
			pending_after_label = nullptr;
			const int cur_ip = pre->insns[i].ip;
			const int opcode = pre->insns[i].opcode;
			const int incr = pre->insns[i].incr;
			const int *bcode = body.code;
			if (fused_skip_ips.has(cur_ip)) {
				continue;
			}
			const bool virtual_candidate = opcode == GDScriptFunction::OPCODE_GET_NAMED || opcode == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED || opcode == GDScriptFunction::OPCODE_SET_NAMED || opcode == GDScriptFunction::OPCODE_SET_NAMED_VALIDATED || opcode == GDScriptFunction::OPCODE_OPERATOR_VALIDATED || opcode == GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED || opcode == GDScriptFunction::OPCODE_SET_INDEXED_VALIDATED || opcode == GDScriptFunction::OPCODE_LINE;
			if (!virtual_candidate && has_virtual_temps()) {
				flush_temp_float_regs();
			}
			{
				auto oit = body.osr_resume_labels.find(cur_ip);
				if (oit) {
					flush_temp_float_regs();
					append_insn(oit->value);
				}
			}
			if (pre->leader_count > next_leader && pre->leaders[next_leader] == cur_ip) {
				bool carry_label = false;
				if (i > 0) {
					const LiftInsn &pinsn = pre->insns[i - 1];
					const bool prev_falls = pinsn.opcode != GDScriptFunction::OPCODE_JUMP && pinsn.opcode != GDScriptFunction::OPCODE_JUMP_TO_DEF_ARGUMENT && pinsn.opcode != GDScriptFunction::OPCODE_END && !is_return_op(pinsn.opcode);
					if (prev_falls && pinsn.ip + pinsn.incr == cur_ip && !branch_target_counts.has(cur_ip)) {
						carry_label = true;
					}
				}
				if (!carry_label && has_virtual_temps()) {
					flush_temp_float_regs();
				}
				append_insn(body.labels[next_leader]);
				next_leader++;
				body.stack_ready = false;
				body.flag_ready = false;
			}
			if (body.promo && body.promo->active && body.promo->active_loop && cur_ip == body.promo->active_loop->end_ip) {
				body.promo->active = false;
				body.promo->active_loop = nullptr;
				if (!body.container_caches.is_empty()) {
					body.container_caches.clear();
				}
				if (body.promo->flag_reg) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.promo->flag_reg), MIR_new_int_op(ctx, 0)));
				}
			}
			if (body.promo && !body.promo->active) {
				const PromotedLoopInfo *winfo = nullptr;
				for (const KeyValue<int, PromotedLoopInfo> &kv : body.promo_loops) {
					if (kv.value.is_while && kv.value.iterate_ip == cur_ip) {
						winfo = &kv.value;
						break;
					}
				}
				if (winfo) {
					ensure_promo_regs(*winfo);
					body.promo->active_loop = winfo;
					body.promo->active = true;
					const Vector<int> wcache_slots = setup_container_caches(*winfo);
					const FastProbe &probe = fast_probe();
					const int64_t variant_size = int64_t(sizeof(Variant));
					const MIR_label_t act_skip = MIR_new_label(ctx);
					const MIR_reg_t sr = ensure_stack();
					append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, act_skip), MIR_new_reg_op(ctx, body.promo->flag_reg), MIR_new_int_op(ctx, 0)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.promo->counter_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(winfo->counter_slot) * variant_size + int64_t(probe.int_data_off), sr, 0, MIR_scale_t(1))));
					if (winfo->bound_is_const) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.promo->to_reg), MIR_new_int_op(ctx, winfo->bound_const)));
					} else {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.promo->to_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(winfo->to_slot) * variant_size + int64_t(probe.int_data_off), sr, 0, MIR_scale_t(1))));
					}
					for (int ai = 0; winfo->accumulators.size() > ai; ai++) {
						const Variant::Type at = winfo->accumulators[ai].second == 1 ? Variant::INT : Variant::FLOAT;
						if (!promo_is_temp(winfo->accumulators[ai].first, at)) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(winfo->accumulators[ai].first) * variant_size + int64_t(probe.type_off), sr, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fail_for(cur_ip)), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(at))));
						}
					}
					for (int ai = 0; winfo->accumulators.size() > ai; ai++) {
						auto ait = body.promo->slot_regs.find(winfo->accumulators[ai].first);
						if (ait) {
							emit_promo_load(winfo->accumulators[ai].first, ait->value, winfo->accumulators[ai].second, sr);
						}
					}
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.promo->flag_reg), MIR_new_int_op(ctx, int64_t(winfo->loop_id + 1))));
					emit_cache_init_section(wcache_slots);
					append_insn(act_skip);
				}
			}
			if (opcode == GDScriptFunction::OPCODE_JUMP) {
				if (body.promo && body.promo->active && body.promo->active_loop && bcode[cur_ip + 1] == body.promo->active_loop->end_ip) {
					promo_sync_loop(*body.promo->active_loop, true);
				}
				emit_jmp(get_label_for(body, bcode[cur_ip + 1]));
				continue;
			}
			if (opcode == GDScriptFunction::OPCODE_END) {
				promo_sync_typed();
				emit_jmp(body.err3_label);
				continue;
			}
			if (opcode == GDScriptFunction::OPCODE_OPERATOR_VALIDATED && has_virtual_temps()) {
				const int a_word = bcode[cur_ip + 1];
				const int b_word = bcode[cur_ip + 2];
				const int dst_word = bcode[cur_ip + 3];
				const int op_idx = bcode[cur_ip + 4];
				const Variant::ValidatedOperatorEvaluator evaluator = (body.fn->_operator_funcs_ptr && op_idx >= 0 && body.fn->_operator_funcs_count > op_idx) ? body.fn->_operator_funcs_ptr[op_idx] : nullptr;
				int vop = -1;
				Variant::Type vret = Variant::NIL;
				bool v_is_arith = false;
				bool v_is_compare = false;
				if (evaluator) {
					if (recover_fastpath_operator(evaluator, vop, vret) && (vret == Variant::INT || vret == Variant::FLOAT)) {
						v_is_arith = true;
						if (vret == Variant::FLOAT && (vop == Variant::OP_ADD || vop == Variant::OP_SUBTRACT || vop == Variant::OP_MULTIPLY || vop == Variant::OP_DIVIDE)) {
							v_is_arith = true;
						} else if (vret == Variant::INT && (vop == Variant::OP_ADD || vop == Variant::OP_SUBTRACT || vop == Variant::OP_MULTIPLY)) {
							v_is_arith = true;
						} else {
							v_is_arith = false;
						}
					} else if (recover_compare_operator(evaluator, vop, vret) && vret == Variant::BOOL) {
						v_is_compare = true;
					}
				}
				struct VirtualOperand {
					int kind = 0; // 0 invalid, 1 float reg, 2 int reg, 3 bool reg, 4 float const, 5 int const, 6 bool const
					MIR_reg_t reg = 0;
					double d = 0.0;
					int64_t i = 0;
				};
				const auto classify_operand = [&](int p_word) -> VirtualOperand {
					VirtualOperand o;
					const int at = addr_type_of(p_word);
					const int sl = p_word & GDScriptFunction::ADDR_MASK;
					if (at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
						if (!body.fn->_constants_ptr || sl < 0 || sl >= body.fn->_constant_count) {
							return o;
						}
						const Variant &cv = body.fn->_constants_ptr[sl];
						if (cv.get_type() == Variant::FLOAT) {
							o.kind = 4;
							o.d = double(cv);
						} else if (cv.get_type() == Variant::INT) {
							o.kind = 5;
							o.i = int64_t(cv);
						} else if (cv.get_type() == Variant::BOOL) {
							o.kind = 6;
							o.i = bool(cv) ? 1 : 0;
						}
						return o;
					}
					if (at != GDScriptFunction::ADDR_TYPE_STACK || sl < 0 || sl >= body.fn->_stack_size) {
						return o;
					}
					if (auto vit = temp_float_regs.find(sl)) {
						o.kind = 1;
						o.reg = vit->value;
						return o;
					}
					if (auto vit = temp_int_regs.find(sl)) {
						o.kind = 2;
						o.reg = vit->value;
						return o;
					}
					if (auto vit = temp_bool_regs.find(sl)) {
						o.kind = 3;
						o.reg = vit->value;
						return o;
					}
					int pty = 0;
					const MIR_reg_t preg = promo_reg_for(sl, pty);
					if (preg && pty == 2) {
						o.kind = 1;
						o.reg = preg;
					} else if (preg && pty == 1) {
						o.kind = 2;
						o.reg = preg;
					}
					return o;
				};
				bool v_ok = evaluator && (v_is_arith || v_is_compare);
				VirtualOperand va;
				VirtualOperand vb;
				if (v_ok) {
					va = classify_operand(a_word);
					vb = classify_operand(b_word);
					v_ok = va.kind != 0 && vb.kind != 0;
				}
				int dst_slot = -1;
				bool vdst_is_temp = false;
				bool vdst_is_bool = false;
				MIR_reg_t vdst_reg = 0;
				if (v_ok) {
					if (addr_type_of(dst_word) != GDScriptFunction::ADDR_TYPE_STACK) {
						v_ok = false;
					} else {
						dst_slot = dst_word & GDScriptFunction::ADDR_MASK;
						if (dst_slot < 0 || dst_slot >= body.fn->_stack_size) {
							v_ok = false;
						} else if (v_is_arith && vret == Variant::FLOAT) {
							if (is_temp_scalar_slot(dst_slot, 2)) {
								vdst_reg = new_temp_float_reg();
								vdst_is_temp = true;
							} else {
								int dty = 0;
								vdst_reg = promo_reg_for(dst_slot, dty);
								if (!vdst_reg || dty != 2) {
									v_ok = false;
								}
							}
						} else if (v_is_arith && vret == Variant::INT) {
							if (is_temp_scalar_slot(dst_slot, 1)) {
								vdst_reg = new_temp_int_reg();
								vdst_is_temp = true;
							} else {
								int dty = 0;
								vdst_reg = promo_reg_for(dst_slot, dty);
								if (!vdst_reg || dty != 1) {
									v_ok = false;
								}
							}
						} else if (v_is_compare && vret == Variant::BOOL) {
							if (is_temp_scalar_slot(dst_slot, TEMP_BOOL_TYPE)) {
								vdst_reg = new_temp_bool_reg();
								vdst_is_temp = true;
								vdst_is_bool = true;
							} else {
								v_ok = false;
							}
						} else {
							v_ok = false;
						}
					}
				}
				if (v_ok) {
					const auto is_int_operand = [](const VirtualOperand &o) {
						return o.kind == 2 || o.kind == 3 || o.kind == 5 || o.kind == 6;
					};
					const auto is_float_operand = [](const VirtualOperand &o) {
						return o.kind == 1 || o.kind == 4;
					};
					const auto load_double = [&](const VirtualOperand &p_op, MIR_reg_t p_dst) {
						if (p_op.kind == 1) {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_op.reg)));
						} else if (p_op.kind == 2 || p_op.kind == 3) {
							append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_op.reg)));
						} else if (p_op.kind == 4) {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_double_op(ctx, p_op.d)));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_double_op(ctx, double(p_op.i))));
						}
					};
					const auto load_int = [&](const VirtualOperand &p_op, MIR_reg_t p_dst) {
						if (p_op.kind == 2 || p_op.kind == 3) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_op.reg)));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_int_op(ctx, p_op.i)));
						}
					};
					if (v_is_arith && vret == Variant::INT) {
						if (!is_int_operand(va) || !is_int_operand(vb)) {
							v_ok = false;
						}
					} else if (v_is_arith && vret == Variant::FLOAT) {
						if (va.kind == 3 || va.kind == 6 || vb.kind == 3 || vb.kind == 6) {
							// BOOL can convert to float in Variant arithmetic, but keep
							// the fastpath for numeric operands only.
							v_ok = false;
						}
					} else if (v_is_compare) {
						if ((va.kind == 3 || va.kind == 6) && !(vb.kind == 3 || vb.kind == 6 || is_int_operand(vb) || is_float_operand(vb))) {
							v_ok = false;
						}
					}
					if (v_ok) {
						if (v_is_arith && vret == Variant::FLOAT) {
							load_double(va, build->da_reg);
							load_double(vb, build->db_reg);
							const MIR_insn_code_t vop_code = vop == Variant::OP_ADD ? MIR_DADD : vop == Variant::OP_SUBTRACT ? MIR_DSUB
									: vop == Variant::OP_MULTIPLY															 ? MIR_DMUL
																															 : MIR_DDIV;
							append_insn(MIR_new_insn(ctx, vop_code, MIR_new_reg_op(ctx, vdst_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
							if (vdst_is_temp) {
								temp_float_regs[dst_slot] = vdst_reg;
							}
						} else if (v_is_arith && vret == Variant::INT) {
							load_int(va, build->ia_reg);
							load_int(vb, build->ib_reg);
							const MIR_insn_code_t vop_code = vop == Variant::OP_ADD ? MIR_ADD : vop == Variant::OP_SUBTRACT ? MIR_SUB
																															: MIR_MUL;
							append_insn(MIR_new_insn(ctx, vop_code, MIR_new_reg_op(ctx, vdst_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
							if (vdst_is_temp) {
								temp_int_regs[dst_slot] = vdst_reg;
							}
						} else {
							const bool use_float = is_float_operand(va) || is_float_operand(vb);
							if (use_float) {
								load_double(va, build->da_reg);
								load_double(vb, build->db_reg);
								const MIR_insn_code_t cmpop = vop == Variant::OP_LESS ? MIR_DLT : vop == Variant::OP_LESS_EQUAL ? MIR_DLE
										: vop == Variant::OP_GREATER															? MIR_DGT
										: vop == Variant::OP_GREATER_EQUAL														? MIR_DGE
										: vop == Variant::OP_EQUAL																? MIR_DEQ
																																: MIR_DNE;
								append_insn(MIR_new_insn(ctx, cmpop, MIR_new_reg_op(ctx, vdst_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
							} else {
								load_int(va, build->ia_reg);
								load_int(vb, build->ib_reg);
								const MIR_insn_code_t cmpop = vop == Variant::OP_LESS ? MIR_LT : vop == Variant::OP_LESS_EQUAL ? MIR_LE
										: vop == Variant::OP_GREATER														   ? MIR_GT
										: vop == Variant::OP_GREATER_EQUAL													   ? MIR_GE
										: vop == Variant::OP_EQUAL															   ? MIR_EQ
																															   : MIR_NE;
								append_insn(MIR_new_insn(ctx, cmpop, MIR_new_reg_op(ctx, vdst_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
							}
							if (vdst_is_temp) {
								if (vdst_is_bool) {
									temp_bool_regs[dst_slot] = vdst_reg;
								} else {
									temp_int_regs[dst_slot] = vdst_reg;
								}
							}
						}
						continue;
					}
				}
				if (evaluator && addr_type_of(dst_word) == GDScriptFunction::ADDR_TYPE_STACK) {
					struct StructOperand {
						int kind = 0; // 0 invalid, 1 struct, 2 float reg, 3 int reg, 4 float const, 5 int const
						int type = 0; // slot type code for struct
						int slot = -1;
						MIR_reg_t reg = 0;
						double d = 0.0;
						int64_t i = 0;
					};
					const auto classify_struct_operand = [&](int p_word) -> StructOperand {
						StructOperand o;
						const int at = addr_type_of(p_word);
						const int sl = p_word & GDScriptFunction::ADDR_MASK;
						if (at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
							if (!body.fn->_constants_ptr || sl < 0 || sl >= body.fn->_constant_count) {
								return o;
							}
							const Variant &cv = body.fn->_constants_ptr[sl];
							if (cv.get_type() == Variant::FLOAT) {
								o.kind = 4;
								o.d = double(cv);
							} else if (cv.get_type() == Variant::INT) {
								o.kind = 5;
								o.i = int64_t(cv);
							}
							return o;
						}
						if (at != GDScriptFunction::ADDR_TYPE_STACK || sl < 0 || sl >= body.fn->_stack_size) {
							return o;
						}
						o.slot = sl;
						if (temp_struct_regs.has(sl)) {
							const int st = temp_slot_type(sl);
							if (slot_type_is_struct(st)) {
								o.kind = 1;
								o.type = st;
							}
							return o;
						}
						if (auto tit = body.typed_slots.find(sl)) {
							if (slot_type_is_struct(tit->value)) {
								o.kind = 1;
								o.type = tit->value;
								return o;
							}
						}
						if (auto vit = temp_float_regs.find(sl)) {
							o.kind = 2;
							o.reg = vit->value;
							return o;
						}
						if (auto vit = temp_int_regs.find(sl)) {
							o.kind = 3;
							o.reg = vit->value;
							return o;
						}
						int pty = 0;
						const MIR_reg_t preg = promo_reg_for(sl, pty);
						if (preg && pty == 2) {
							o.kind = 2;
							o.reg = preg;
						} else if (preg && pty == 1) {
							o.kind = 3;
							o.reg = preg;
						}
						return o;
					};
					const int s_dst_slot = dst_word & GDScriptFunction::ADDR_MASK;
					StructOperand sa = classify_struct_operand(a_word);
					StructOperand sb = classify_struct_operand(b_word);
					int s_dst_ty = 0;
					if (s_dst_slot >= 0 && s_dst_slot < body.fn->_stack_size) {
						const int ts = temp_slot_type(s_dst_slot);
						if (slot_type_is_struct(ts)) {
							s_dst_ty = ts;
						} else if (auto dtit = body.typed_slots.find(s_dst_slot)) {
							if (slot_type_is_struct(dtit->value)) {
								s_dst_ty = dtit->value;
							}
						}
					}
					bool s_ok = slot_type_is_struct(s_dst_ty) && s_dst_ty >= 3 && s_dst_ty <= 9 && sa.kind != 0 && sb.kind != 0 && (sa.kind == 1 || sb.kind == 1) && (sa.kind != 1 || sa.type == s_dst_ty) && (sb.kind != 1 || sb.type == s_dst_ty);
					int s_op = -1;
					Variant::Type s_ret = Variant::NIL;
					if (s_ok) {
						const Variant::Type at = sa.kind == 1 ? slot_type_to_variant(sa.type) : (sa.kind == 2 || sa.kind == 4 ? Variant::FLOAT : Variant::INT);
						const Variant::Type bt = sb.kind == 1 ? slot_type_to_variant(sb.type) : (sb.kind == 2 || sb.kind == 4 ? Variant::FLOAT : Variant::INT);
						if (match_validated_evaluator(evaluator, at, bt, s_op)) {
							s_ret = Variant::get_operator_return_type(Variant::Operator(s_op), at, bt);
							if (s_ret != slot_type_to_variant(s_dst_ty) || (s_op != Variant::OP_ADD && s_op != Variant::OP_SUBTRACT && s_op != Variant::OP_MULTIPLY && s_op != Variant::OP_DIVIDE)) {
								s_ok = false;
							}
						} else {
							s_ok = false;
						}
					}
					if (s_ok && slot_type_component_int(s_dst_ty) && s_op == Variant::OP_DIVIDE) {
						s_ok = false;
					}
					if (s_ok) {
						const int ncomp = slot_type_component_count(s_dst_ty);
						const bool f32 = slot_type_component_f32(s_dst_ty);
						const bool c_int = slot_type_component_int(s_dst_ty);
						const auto load_comp_operand = [&](const StructOperand &p_op, int p_comp, MIR_reg_t p_dst) {
							if (p_op.kind == 1) {
								MIR_reg_t srcreg = 0;
								bool got = false;
								if (auto *tvv = temp_struct_regs.getptr(p_op.slot)) {
									if (p_comp < tvv->size()) {
										srcreg = (*tvv)[p_comp];
										got = true;
									}
								}
								if (!got) {
									srcreg = promo_vec_reg(p_op.slot, p_comp);
								}
								if (c_int) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, srcreg)));
								} else if (f32) {
									append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, srcreg)));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, srcreg)));
								}
								return;
							}
							if (c_int) {
								if (p_op.kind == 3) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_op.reg)));
								} else if (p_op.kind == 5) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_int_op(ctx, p_op.i)));
								} else if (p_op.kind == 2) {
									append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_op.reg)));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_int_op(ctx, int64_t(p_op.d))));
								}
							} else if (f32) {
								if (p_op.kind == 2) {
									append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_op.reg)));
								} else if (p_op.kind == 3) {
									append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, p_op.reg)));
									append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, build->da_reg)));
								} else if (p_op.kind == 4) {
									append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_float_op(ctx, float(p_op.d))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_float_op(ctx, float(p_op.i))));
								}
							} else {
								if (p_op.kind == 2) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_op.reg)));
								} else if (p_op.kind == 3) {
									append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_op.reg)));
								} else if (p_op.kind == 4) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_double_op(ctx, p_op.d)));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_double_op(ctx, double(p_op.i))));
								}
							}
						};
						const bool dst_is_temp = temp_slot_type(s_dst_slot) == s_dst_ty;
						Vector<MIR_reg_t> dst_comps;
						dst_comps.resize(ncomp);
						for (int ci = 0; ci < ncomp; ci++) {
							if (dst_is_temp) {
								dst_comps.write[ci] = new_temp_reg(f32 ? MIR_T_F : (c_int ? MIR_T_I64 : MIR_T_D), "tempsum");
							} else {
								dst_comps.write[ci] = promo_vec_reg(s_dst_slot, ci);
							}
						}
						for (int ci = 0; ci < ncomp; ci++) {
							const MIR_reg_t scr_a = c_int ? new_temp_int_reg() : (f32 ? build->fa_reg : build->da_reg);
							const MIR_reg_t scr_b = c_int ? new_temp_int_reg() : (f32 ? build->fb_reg : build->db_reg);
							load_comp_operand(sa, ci, scr_a);
							load_comp_operand(sb, ci, scr_b);
							MIR_insn_code_t opcode_c = MIR_INVALID_INSN;
							if (c_int) {
								opcode_c = s_op == Variant::OP_ADD ? MIR_ADD : s_op == Variant::OP_SUBTRACT ? MIR_SUB
																											: MIR_MUL;
							} else if (f32) {
								opcode_c = s_op == Variant::OP_ADD ? MIR_FADD : s_op == Variant::OP_SUBTRACT ? MIR_FSUB
										: s_op == Variant::OP_MULTIPLY										 ? MIR_FMUL
																											 : MIR_FDIV;
							} else {
								opcode_c = s_op == Variant::OP_ADD ? MIR_DADD : s_op == Variant::OP_SUBTRACT ? MIR_DSUB
										: s_op == Variant::OP_MULTIPLY										 ? MIR_DMUL
																											 : MIR_DDIV;
							}
							append_insn(MIR_new_insn(ctx, opcode_c, MIR_new_reg_op(ctx, dst_comps[ci]), MIR_new_reg_op(ctx, scr_a), MIR_new_reg_op(ctx, scr_b)));
							if (c_int) {
								append_insn(MIR_new_insn(ctx, MIR_EXT32, MIR_new_reg_op(ctx, dst_comps[ci]), MIR_new_reg_op(ctx, dst_comps[ci])));
							}
						}
						if (dst_is_temp) {
							temp_struct_regs.insert(s_dst_slot, dst_comps);
						} else {
							for (int ci = 0; ci < ncomp; ci++) {
								promo_mark_dirty(body.promo, s_dst_slot, ci);
							}
						}
						continue;
					}
				}
				if (has_virtual_temps()) {
					flush_temp_float_regs();
				}
			}
			if (opcode == GDScriptFunction::OPCODE_OPERATOR_VALIDATED) {
				Variant folded;
				if (try_fold_operator(body.fn->_constants_ptr, body.fn->_constant_count, body.fn->_operator_funcs_ptr, body.fn->_operator_funcs_count, bcode, cur_ip, folded)) {
					const int shadow_idx = body.tier_data->shadow_constants.size();
					body.tier_data->shadow_constants.push_back(folded);
					const int shadow_word = shadow_idx | (JIT_ADDR_SHADOW * 16777216);
					const int args_id = body.tier_data->call_arg_lists.size();
					body.tier_data->call_arg_lists.resize(args_id + 1);
					auto &args = body.tier_data->call_arg_lists.write[args_id];
					args.resize(2);
					args.write[0] = int32_t(bcode[cur_ip + 3]);
					args.write[1] = int32_t(shadow_word);
					emit_dispatch_imm(body.ctx_reg, GDScriptFunction::OPCODE_ASSIGN, args_id, cur_ip, 0, 0);
					emit_bf(fail_for(cur_ip));
					continue;
				}
			}
			if (opcode == GDScriptFunction::OPCODE_CALL_SELF_BASE) {
				int site_idx = -1;
				for (int si = 0; build->sites.size() > si; si++) {
					if (build->sites.write[si].caller == body.fn && build->sites.write[si].ip == cur_ip) {
						site_idx = si;
						break;
					}
				}
				if (site_idx >= 0) {
					const InlineSiteDesc desc = build->sites.write[site_idx];
					const MIR_label_t normal_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					const MIR_label_t finish_label = MIR_new_label(ctx);
					const int callsite_args_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
					const int32_t finish_vals[1] = { int32_t(desc.dst_word) };
					const int finish_args_id = append_custom_args(body.tier_data, finish_vals, 1);
					const int64_t target_imm = int64_t(uintptr_t(desc.target));
					promo_sync_typed_call_args(opcode, cur_ip, incr);
					emit_inline_ctx_dynamic(desc.block_reg, true);
					const int32_t fused_vals[2] = { int32_t(desc.name_idx), int32_t(callsite_args_id) };
					const int fused_args_id = append_custom_args(body.tier_data, fused_vals, 2);
					emit_dispatch_block(body.ctx_reg, JIT_KIND_INLINE_GUARD_PREPARE, fused_args_id, cur_ip, target_imm, desc.block_reg);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_beq_imm(normal_label, 2, build->res_reg);
					emit_bf(fail_for(cur_ip));
					emit_inline_child(desc.target, desc.target_entry, desc.block_reg, desc.dst_word, callsite_args_id, finish_label, after_label, cur_ip);
					append_insn(finish_label);
					emit_dispatch_block(body.ctx_reg, JIT_KIND_INLINE_FINISH, finish_args_id, cur_ip, target_imm, desc.block_reg);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_bf(fail_for(cur_ip));
					promo_reload_typed_word(desc.dst_word);
					emit_jmp(after_label);
					append_insn(normal_label);
					emit_dispatch_imm(body.ctx_reg, opcode, callsite_args_id, cur_ip, 0, 0);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_bf(fail_for(cur_ip));
					promo_reload_typed_word(desc.dst_word);
					append_insn(after_label);
					continue;
				}
			}
			if (opcode == GDScriptFunction::OPCODE_OPERATOR_VALIDATED) {
				const int a_word = bcode[cur_ip + 1];
				const int b_word = bcode[cur_ip + 2];
				const int dst_word = bcode[cur_ip + 3];
				const int op_idx = bcode[cur_ip + 4];
				const FastProbe &probe = fast_probe();
				{
					int bo_op = -1;
					if (probe.ok && op_idx >= 0 && body.fn->_operator_funcs_count > op_idx && body.fn->_operator_funcs_ptr) {
						const Variant::Operator bo_ops[5] = { Variant::OP_BIT_AND, Variant::OP_BIT_OR, Variant::OP_BIT_XOR, Variant::OP_SHIFT_LEFT, Variant::OP_SHIFT_RIGHT };
						for (int boi = 0; 5 > boi; boi++) {
							if (Variant::get_validated_operator_evaluator(bo_ops[boi], Variant::INT, Variant::INT) == body.fn->_operator_funcs_ptr[op_idx]) {
								bo_op = int(bo_ops[boi]);
								break;
							}
						}
					}
					if (bo_op >= 0) {
						const int64_t variant_size = int64_t(sizeof(Variant));
						const int bo_as = a_word & GDScriptFunction::ADDR_MASK;
						const int bo_bs = b_word & GDScriptFunction::ADDR_MASK;
						const int bo_ds = dst_word & GDScriptFunction::ADDR_MASK;
						const bool bo_ac = addr_type_of(a_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
						const bool bo_bc = addr_type_of(b_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
						bool bo_ok = addr_type_of(dst_word) == GDScriptFunction::ADDR_TYPE_STACK && bo_ds >= 0 && body.fn->_stack_size > bo_ds;
						if (bo_ok) {
							bo_ok = bo_ac ? (body.fn->_constants_ptr && bo_as >= 0 && body.fn->_constant_count > bo_as && body.fn->_constants_ptr[bo_as].get_type() == Variant::INT)
										  : (addr_type_of(a_word) == GDScriptFunction::ADDR_TYPE_STACK && bo_as >= 0 && body.fn->_stack_size > bo_as);
						}
						if (bo_ok) {
							bo_ok = bo_bc ? (body.fn->_constants_ptr && bo_bs >= 0 && body.fn->_constant_count > bo_bs && body.fn->_constants_ptr[bo_bs].get_type() == Variant::INT)
										  : (addr_type_of(b_word) == GDScriptFunction::ADDR_TYPE_STACK && bo_bs >= 0 && body.fn->_stack_size > bo_bs);
						}
						int bo_ta = 0, bo_tb = 0, bo_td = 0;
						const MIR_reg_t bo_pa = (!bo_ac && bo_ok) ? promo_reg_for(bo_as, bo_ta) : MIR_reg_t(0);
						const MIR_reg_t bo_pb = (!bo_bc && bo_ok) ? promo_reg_for(bo_bs, bo_tb) : MIR_reg_t(0);
						const MIR_reg_t bo_pd = bo_ok ? promo_reg_for(bo_ds, bo_td) : MIR_reg_t(0);
						if ((bo_pa && bo_ta != 1) || (bo_pb && bo_tb != 1) || (bo_pd && bo_td != 1)) {
							bo_ok = false;
						}
						if (bo_ok) {
							const MIR_label_t bo_helper = MIR_new_label(ctx);
							const MIR_label_t bo_after = MIR_new_label(ctx);
							const MIR_reg_t bo_stack = ensure_stack();
							const auto bo_load = [&](bool p_const, int p_slot, MIR_reg_t p_preg, MIR_reg_t p_dst) {
								if (p_const) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_int_op(ctx, int64_t(body.fn->_constants_ptr[p_slot]))));
								} else if (p_preg) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_preg)));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(p_slot) * variant_size + int64_t(probe.type_off), bo_stack, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, bo_helper), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(p_slot) * variant_size + int64_t(probe.int_data_off), bo_stack, 0, MIR_scale_t(1))));
								}
							};
							bo_load(bo_ac, bo_as, bo_pa, build->ia_reg);
							bo_load(bo_bc, bo_bs, bo_pb, build->ib_reg);
							if (bo_op == int(Variant::OP_SHIFT_LEFT) || bo_op == int(Variant::OP_SHIFT_RIGHT)) {
								append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, bo_helper), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 0)));
								append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, bo_helper), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
								append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, bo_helper), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 64)));
							}
							const MIR_insn_code_t bo_code = bo_op == int(Variant::OP_BIT_AND) ? MIR_AND : bo_op == int(Variant::OP_BIT_OR) ? MIR_OR
									: bo_op == int(Variant::OP_BIT_XOR)																	   ? MIR_XOR
									: bo_op == int(Variant::OP_SHIFT_LEFT)																   ? MIR_LSH
																																		   : MIR_RSH;
							append_insn(MIR_new_insn(ctx, bo_code, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
							if (bo_pd) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, bo_pd), MIR_new_reg_op(ctx, build->ia_reg)));
							} else {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(bo_ds) * variant_size + int64_t(probe.type_off), bo_stack, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 1)));
								append_insn(MIR_new_insn(ctx, MIR_LSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(jit_trivial_tag_mask()))));
								append_insn(MIR_new_insn(ctx, MIR_AND, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t1_reg)));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, bo_helper), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(bo_ds) * variant_size + int64_t(probe.type_off), bo_stack, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(bo_ds) * variant_size + int64_t(probe.int_data_off), bo_stack, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
							}
							emit_jmp(bo_after);
							append_insn(bo_helper);
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_sync_loop(*body.promo->active_loop, true);
							}
							promo_sync_typed();
							const int boargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, boargs_id, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_bf(fail_for(cur_ip));
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_reload_loop(*body.promo->active_loop);
							}
							promo_reload_typed();
							append_insn(bo_after);
							continue;
						}
					}
				}
				if (probe.ok && op_idx >= 0 && body.fn->_operator_funcs_count > op_idx && body.fn->_operator_funcs_ptr) {
					const Variant::ValidatedOperatorEvaluator opfn = body.fn->_operator_funcs_ptr[op_idx];
					Variant::Type fmt_rhs = Variant::NIL;
					int fmt_matches = 0;
					for (int ft = 0; ft < Variant::VARIANT_MAX; ft++) {
						const Variant::ValidatedOperatorEvaluator vfn = Variant::get_validated_operator_evaluator(Variant::OP_MODULE, Variant::STRING, Variant::Type(ft));
						if (vfn && vfn == opfn) {
							fmt_rhs = Variant::Type(ft);
							fmt_matches++;
						}
					}
					if (fmt_matches == 1) {
						const int f_as = a_word & GDScriptFunction::ADDR_MASK;
						const int f_bs = b_word & GDScriptFunction::ADDR_MASK;
						const int f_ds = dst_word & GDScriptFunction::ADDR_MASK;
						const bool f_ac = addr_type_of(a_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
						const bool f_bc = addr_type_of(b_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
						bool f_ok = addr_type_of(dst_word) == GDScriptFunction::ADDR_TYPE_STACK && f_ds >= 0 && body.fn->_stack_size > f_ds;
						if (f_ok) {
							int ftmp = 0;
							if (promo_reg_for(f_ds, ftmp) || (body.typed_active && body.typed_slots.has(f_ds))) {
								f_ok = false;
							}
						}
						if (f_ok) {
							if (f_ac) {
								f_ok = body.fn->_constants_ptr && f_as >= 0 && body.fn->_constant_count > f_as && body.fn->_constants_ptr[f_as].get_type() == Variant::STRING;
							} else {
								f_ok = addr_type_of(a_word) == GDScriptFunction::ADDR_TYPE_STACK && f_as >= 0 && body.fn->_stack_size > f_as && !(body.typed_active && body.typed_slots.has(f_as));
							}
						}
						if (f_ok) {
							if (f_bc) {
								f_ok = body.fn->_constants_ptr && f_bs >= 0 && body.fn->_constant_count > f_bs && body.fn->_constants_ptr[f_bs].get_type() == fmt_rhs;
							} else {
								f_ok = addr_type_of(b_word) == GDScriptFunction::ADDR_TYPE_STACK && f_bs >= 0 && body.fn->_stack_size > f_bs && !(body.typed_active && body.typed_slots.has(f_bs));
							}
						}
						if (f_ok) {
							const MIR_label_t f_fb = MIR_new_label(ctx);
							const MIR_label_t f_after = MIR_new_label(ctx);
							const int64_t f_vs = int64_t(sizeof(Variant));
							const MIR_reg_t f_stack = ensure_stack();
							if (!f_bc) {
								int fbt = 0;
								const MIR_reg_t fbreg = promo_reg_for(f_bs, fbt);
								if (fbreg) {
									emit_promo_store(f_bs, fbreg, fbt, f_stack);
								}
							}
							if (!f_ac) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(f_as) * f_vs + int64_t(probe.type_off), f_stack, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, f_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::STRING))));
							}
							if (!f_bc) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(f_bs) * f_vs + int64_t(probe.type_off), f_stack, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, f_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(fmt_rhs))));
							}
							emit_ptr_compute(dst_word, build->ia_reg, f_fb);
							emit_ptr_compute(a_word, build->ib_reg, f_fb);
							emit_ptr_compute(b_word, build->t1_reg, f_fb);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, int64_t(uintptr_t(opfn)))));
							append_insn(MIR_new_call_insn(ctx, size_t(7), MIR_new_ref_op(ctx, build->op_proto_item), MIR_new_ref_op(ctx, build->validated_op_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->walk_reg)));
							emit_jmp(f_after);
							append_insn(f_fb);
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_sync_loop(*body.promo->active_loop, true);
							}
							promo_sync_typed();
							const int f_args = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, f_args, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_bf(fail_for(cur_ip));
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_reload_loop(*body.promo->active_loop);
							}
							promo_reload_typed();
							append_insn(f_after);
							continue;
						}
					}
				}
				int fp_op = -1;
				Variant::Type fp_ret = Variant::NIL;
				int cmp_op = -1;
				bool cmp_ok = false;
				bool fp_ok = probe.ok;
				if (fp_ok && addr_type_of(dst_word) != GDScriptFunction::ADDR_TYPE_STACK) {
					fp_ok = false;
				}
				if (fp_ok && (0 > op_idx || op_idx >= body.fn->_operator_funcs_count || !body.fn->_operator_funcs_ptr)) {
					fp_ok = false;
				}
				if (fp_ok && !recover_fastpath_operator(body.fn->_operator_funcs_ptr[op_idx], fp_op, fp_ret)) {
					if (recover_compare_operator(body.fn->_operator_funcs_ptr[op_idx], cmp_op, fp_ret)) {
						cmp_ok = true;
					} else {
						fp_ok = false;
					}
				}
				const int a_slot = a_word & GDScriptFunction::ADDR_MASK;
				const int b_slot = b_word & GDScriptFunction::ADDR_MASK;
				const int dst_slot = dst_word & GDScriptFunction::ADDR_MASK;
				const bool a_is_const = addr_type_of(a_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
				const bool b_is_const = addr_type_of(b_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
				if (opcode == GDScriptFunction::OPCODE_OPERATOR_VALIDATED) {
					// Static recovery of validated vector arithmetic (works at
					// Tier1 before any feedback exists and at Tier2; unboxed
					// tier-2 vector promotions are left to the existing path).
					const int v_a_word = bcode[cur_ip + 1];
					const int v_b_word = bcode[cur_ip + 2];
					const int v_dst_word_orig = bcode[cur_ip + 3];
					int v_dst_word = v_dst_word_orig;
					const int v_op_idx = bcode[cur_ip + 4];
					const FastProbe &vprobe = fast_probe();
					int vop = -1;
					Variant::Type vtype = Variant::NIL;
					int vside = -1;
					if (vprobe.ok && !body.unbox_active && v_op_idx >= 0 && body.fn->_operator_funcs_count > v_op_idx && body.fn->_operator_funcs_ptr) {
						const Variant::Operator vops[4] = { Variant::OP_ADD, Variant::OP_SUBTRACT, Variant::OP_MULTIPLY, Variant::OP_DIVIDE };
						const Variant::Type vtypes[2] = { Variant::VECTOR2, Variant::VECTOR3 };
						for (int vi2 = 0; 2 > vi2 && vop < 0; vi2++) {
							const Variant::Type vt = vtypes[vi2];
							const Variant::Type pa[3] = { vt, vt, Variant::FLOAT };
							const Variant::Type pb[3] = { vt, Variant::FLOAT, vt };
							for (int si2 = 0; 3 > si2 && vop < 0; si2++) {
								for (int oi2 = 0; 4 > oi2; oi2++) {
									if (Variant::get_validated_operator_evaluator(vops[oi2], pa[si2], pb[si2]) == body.fn->_operator_funcs_ptr[v_op_idx]) {
										vop = int(vops[oi2]);
										vtype = vt;
										vside = si2;
										break;
									}
								}
							}
						}
					}
					if (vop >= 0) {
						FusedAssignInfo vfuse = check_fused_assign(i, v_dst_word_orig, int(vtype));
						if (vfuse.ok) {
							int vft = 0;
							if (promo_reg_for(vfuse.final_slot, vft)) {
								vfuse.ok = false;
							} else {
								v_dst_word = vfuse.final_word;
							}
						}
						const int v_a_slot = v_a_word & GDScriptFunction::ADDR_MASK;
						const int v_b_slot = v_b_word & GDScriptFunction::ADDR_MASK;
						const int v_dst_slot = v_dst_word & GDScriptFunction::ADDR_MASK;
						const bool v_a_const = addr_type_of(v_a_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
						const bool v_b_const = addr_type_of(v_b_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
						const Variant::Type a_want = vside == 2 ? Variant::FLOAT : vtype;
						const Variant::Type b_want = vside == 1 ? Variant::FLOAT : vtype;
						bool vshape_ok = addr_type_of(v_dst_word) == GDScriptFunction::ADDR_TYPE_STACK && v_dst_slot >= 0 && body.fn->_stack_size > v_dst_slot;
						if (vshape_ok && body.typed_active && ((!v_a_const && body.typed_slots.has(v_a_slot)) || (!v_b_const && body.typed_slots.has(v_b_slot)) || body.typed_slots.has(v_dst_slot))) {
							vshape_ok = false;
						}
						if (vshape_ok) {
							if (v_a_const) {
								vshape_ok = body.fn->_constants_ptr && v_a_slot >= 0 && body.fn->_constant_count > v_a_slot && body.fn->_constants_ptr[v_a_slot].get_type() == a_want;
							} else {
								vshape_ok = addr_type_of(v_a_word) == GDScriptFunction::ADDR_TYPE_STACK && v_a_slot >= 0 && body.fn->_stack_size > v_a_slot;
							}
						}
						if (vshape_ok) {
							if (v_b_const) {
								vshape_ok = body.fn->_constants_ptr && v_b_slot >= 0 && body.fn->_constant_count > v_b_slot && body.fn->_constants_ptr[v_b_slot].get_type() == b_want;
							} else {
								vshape_ok = addr_type_of(v_b_word) == GDScriptFunction::ADDR_TYPE_STACK && v_b_slot >= 0 && body.fn->_stack_size > v_b_slot;
							}
						}
						if (vshape_ok) {
							int vtmp = 0;
							if (promo_reg_for(v_dst_slot, vtmp) || (!v_a_const && promo_reg_for(v_a_slot, vtmp)) || (!v_b_const && promo_reg_for(v_b_slot, vtmp))) {
								vshape_ok = false;
							}
						}
						if (vshape_ok) {
							const FastProbe &probe = vprobe;
							const int64_t variant_size = int64_t(sizeof(Variant));
							const MIR_label_t v_miss_label = MIR_new_label(ctx);
							const MIR_label_t v_helper_label = MIR_new_label(ctx);
							const MIR_label_t v_after_label = MIR_new_label(ctx);
							const MIR_reg_t stack_reg = ensure_stack();
							const int64_t comp_size = int64_t(sizeof(real_t));
							const bool comp_single = sizeof(real_t) == 4;
							const int ncomp = vtype == Variant::VECTOR2 ? 2 : 3;
							if (!v_a_const) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(v_a_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, v_miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(a_want))));
							}
							if (!v_b_const) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(v_b_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, v_miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(b_want))));
							}
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(v_dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 1)));
							append_insn(MIR_new_insn(ctx, MIR_LSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(jit_trivial_tag_mask()))));
							append_insn(MIR_new_insn(ctx, MIR_AND, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->ia_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, v_miss_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
							if (v_a_const || v_b_const) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
							}
							const int scalar_side = vside == 1 ? 1 : (vside == 2 ? 2 : 0);
							if (scalar_side != 0) {
								const bool sc_const = scalar_side == 1 ? v_b_const : v_a_const;
								const int sc_slot = scalar_side == 1 ? v_b_slot : v_a_slot;
								const int sc_base = sc_const ? 1 : 0;
								if (sc_const) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(sc_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(sc_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
								(void)sc_base;
								if (comp_single) {
									append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fc_reg), MIR_new_reg_op(ctx, build->db_reg)));
								}
							}
							const auto v_load_comp = [&](int p_slot, bool p_is_const, int p_ci, MIR_reg_t p_freg, MIR_reg_t p_dreg) {
								const int64_t off = int64_t(p_slot) * variant_size + int64_t(probe.int_data_off) + int64_t(p_ci) * comp_size;
								if (p_is_const) {
									if (comp_single) {
										append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, p_freg), MIR_new_mem_op(ctx, MIR_T_F, off, build->t0_reg, 0, MIR_scale_t(1))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dreg), MIR_new_mem_op(ctx, MIR_T_D, off, build->t0_reg, 0, MIR_scale_t(1))));
									}
								} else {
									if (comp_single) {
										append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, p_freg), MIR_new_mem_op(ctx, MIR_T_F, off, stack_reg, 0, MIR_scale_t(1))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dreg), MIR_new_mem_op(ctx, MIR_T_D, off, stack_reg, 0, MIR_scale_t(1))));
									}
								}
							};
							const MIR_insn_code_t fop_code = vop == int(Variant::OP_ADD) ? MIR_FADD : vop == int(Variant::OP_SUBTRACT) ? MIR_FSUB
									: vop == int(Variant::OP_MULTIPLY)																   ? MIR_FMUL
																																	   : MIR_FDIV;
							const MIR_insn_code_t dop_code = vop == int(Variant::OP_ADD) ? MIR_DADD : vop == int(Variant::OP_SUBTRACT) ? MIR_DSUB
									: vop == int(Variant::OP_MULTIPLY)																   ? MIR_DMUL
																																	   : MIR_DDIV;
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(v_dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(vtype))));
							for (int vci = 0; ncomp > vci; vci++) {
								const int64_t dst_off = int64_t(v_dst_slot) * variant_size + int64_t(probe.int_data_off) + int64_t(vci) * comp_size;
								if (comp_single) {
									if (scalar_side == 0) {
										v_load_comp(v_a_slot, v_a_const, vci, build->fa_reg, build->da_reg);
										v_load_comp(v_b_slot, v_b_const, vci, build->fb_reg, build->db_reg);
										append_insn(MIR_new_insn(ctx, fop_code, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fb_reg)));
									} else if (scalar_side == 1) {
										v_load_comp(v_a_slot, v_a_const, vci, build->fa_reg, build->da_reg);
										append_insn(MIR_new_insn(ctx, fop_code, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fc_reg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fc_reg)));
										v_load_comp(v_b_slot, v_b_const, vci, build->fb_reg, build->db_reg);
										append_insn(MIR_new_insn(ctx, fop_code, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->fb_reg)));
									}
									append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_mem_op(ctx, MIR_T_F, dst_off, stack_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->fa_reg)));
								} else {
									if (scalar_side == 0) {
										v_load_comp(v_a_slot, v_a_const, vci, build->fa_reg, build->da_reg);
										v_load_comp(v_b_slot, v_b_const, vci, build->fb_reg, build->db_reg);
										append_insn(MIR_new_insn(ctx, dop_code, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
									} else if (scalar_side == 1) {
										v_load_comp(v_a_slot, v_a_const, vci, build->fa_reg, build->da_reg);
										append_insn(MIR_new_insn(ctx, dop_code, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
										v_load_comp(v_b_slot, v_b_const, vci, build->fa_reg, build->db_reg);
										append_insn(MIR_new_insn(ctx, dop_code, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
									}
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, dst_off, stack_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
								}
							}
							emit_jmp(v_after_label);
							if (vfuse.ok) {
								fused_skip_ips.insert(vfuse.assign_ip);
							}
							append_insn(v_miss_label);
							emit_feedback_miss(cur_ip);
							append_insn(v_helper_label);
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_sync_loop(*body.promo->active_loop, true);
							}
							promo_sync_typed();
							const int vargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, vargs_id, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_bf(fail_for(cur_ip));
							if (vfuse.ok) {
								const int vfargs2 = append_args_for(body.tier_data, bcode, vfuse.assign_ip, vfuse.assign_incr);
								emit_dispatch_imm(body.ctx_reg, vfuse.assign_op, vfargs2, vfuse.assign_ip, 0, 0);
								emit_beq_imm(body.err3_label, 3, build->res_reg);
								emit_bf(fail_for(vfuse.assign_ip));
							}
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_reload_loop(*body.promo->active_loop);
							}
							promo_reload_typed();
							append_insn(v_after_label);
							continue;
						}
					}
				}
				if ((body.tier == TierMode::Tier2 || !fp_ok) && probe.ok && addr_type_of(dst_word) == GDScriptFunction::ADDR_TYPE_STACK && dst_slot >= 0 && body.fn->_stack_size > dst_slot && op_idx >= 0 && body.fn->_operator_funcs_count > op_idx && body.fn->_operator_funcs_ptr) {
					const int dom = feedback_dominant(body.entry, cur_ip);
					int spec_op = -1;
					Variant::Type spec_type = Variant::NIL;
					bool spec_string = false;
					int scalar_side = 0;
					if (dom == int(Variant::VECTOR2) || dom == int(Variant::VECTOR3)) {
						const Variant::Type vt = Variant::Type(dom);
						const Variant::Operator vops[4] = { Variant::OP_ADD, Variant::OP_SUBTRACT, Variant::OP_MULTIPLY, Variant::OP_DIVIDE };
						const Variant::Type pair_a[3] = { vt, vt, Variant::FLOAT };
						const Variant::Type pair_b[3] = { vt, Variant::FLOAT, vt };
						for (int pvi = 0; 3 > pvi; pvi++) {
							for (int vi = 0; 4 > vi; vi++) {
								if (Variant::get_validated_operator_evaluator(vops[vi], pair_a[pvi], pair_b[pvi]) == body.fn->_operator_funcs_ptr[op_idx]) {
									spec_op = int(vops[vi]);
									spec_type = vt;
									scalar_side = pvi;
								}
							}
						}
					} else if (dom == int(Variant::STRING)) {
						if (Variant::get_validated_operator_evaluator(Variant::OP_ADD, Variant::STRING, Variant::STRING) == body.fn->_operator_funcs_ptr[op_idx]) {
							spec_string = true;
						}
					}
					const Variant::Type want_type = spec_string ? Variant::STRING : spec_type;
					const Variant::Type a_want = spec_string ? Variant::STRING : (scalar_side == 2 ? Variant::FLOAT : spec_type);
					const Variant::Type b_want = spec_string ? Variant::STRING : (scalar_side == 1 ? Variant::FLOAT : spec_type);
					(void)want_type;
					const auto spec_src_ok = [&](int p_word, bool p_is_const, int p_idx, Variant::Type p_want) {
						if (p_is_const) {
							return body.fn->_constants_ptr && p_idx >= 0 && body.fn->_constant_count > p_idx && body.fn->_constants_ptr[p_idx].get_type() == p_want;
						}
						return addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK && p_idx >= 0 && body.fn->_stack_size > p_idx;
					};
					if ((spec_op >= 0 || spec_string) && spec_src_ok(a_word, a_is_const, a_slot, a_want) && spec_src_ok(b_word, b_is_const, b_slot, b_want)) {
						const MIR_label_t helper_label = MIR_new_label(ctx);
						const MIR_label_t after_label = MIR_new_label(ctx);
						const MIR_label_t miss_label = MIR_new_label(ctx);
						const int64_t variant_size = int64_t(sizeof(Variant));
						const MIR_reg_t stack_reg = ensure_stack();
						int stype_a = 0;
						int stype_b = 0;
						int stype_dst = 0;
						const bool promo_touch = body.promo && body.promo->active && body.promo->active_loop && ((!a_is_const && promo_reg_for(a_slot, stype_a)) || (!b_is_const && promo_reg_for(b_slot, stype_b)));
						(void)stype_dst;
						if (promo_touch) {
							promo_sync_loop(*body.promo->active_loop, true);
						}
						auto atit = body.typed_slots.find(a_slot);
						auto btit = body.typed_slots.find(b_slot);
						auto dtit = body.typed_slots.find(dst_slot);
						const int want_typed = spec_type == Variant::VECTOR2 ? 3 : 4;
						const bool a_typed_vec = body.typed_active && !spec_string && !a_is_const && atit && atit->value == want_typed;
						const bool b_typed_vec = body.typed_active && !spec_string && !b_is_const && btit && btit->value == want_typed;
						const bool dst_typed_vec = body.typed_active && !spec_string && dtit && dtit->value == want_typed;
						int tsc_a = 0;
						int tsc_b = 0;
						const MIR_reg_t preg_a_s = a_is_const ? MIR_reg_t(0) : promo_reg_for(a_slot, tsc_a);
						const MIR_reg_t preg_b_s = b_is_const ? MIR_reg_t(0) : promo_reg_for(b_slot, tsc_b);
						if (spec_string) {
							if (!a_is_const) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::STRING))));
							}
							if (!b_is_const) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::STRING))));
							}
							emit_ptr_compute(dst_word, build->ia_reg, helper_label);
							emit_ptr_compute(a_word, build->ib_reg, helper_label);
							emit_ptr_compute(b_word, build->t1_reg, helper_label);
							emit_string_add_call(build->ia_reg, build->ib_reg, build->t1_reg);
							append_insn(MIR_new_insn(ctx, MIR_BF, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->tag_reg)));
							emit_jmp(after_label);
						} else {
							if (!a_is_const) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(a_want))));
							}
							if (!b_is_const) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(b_want))));
							}
							{
								const MIR_label_t dst_ok_label = MIR_new_label(ctx);
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
								emit_jmp(miss_label);
								append_insn(dst_ok_label);
							}
							if (!dst_typed_vec) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(spec_type))));
							}
							if (a_is_const || b_is_const) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
							}
							const MIR_insn_code_t darith = spec_op == Variant::OP_ADD ? MIR_DADD : spec_op == Variant::OP_SUBTRACT ? MIR_DSUB
									: spec_op == Variant::OP_MULTIPLY															   ? MIR_DMUL
																																   : MIR_DDIV;
							const int ncomp = spec_type == Variant::VECTOR2 ? 2 : 3;
							if (scalar_side == 1) {
								if (preg_b_s && tsc_b == 2) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, preg_b_s)));
								} else if (b_is_const) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
							}
							for (int ci2 = 0; ncomp > ci2; ci2++) {
								const int64_t coff = int64_t(probe.int_data_off) + int64_t(ci2) * 8;
								if (a_typed_vec) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, ci2 == 0 ? promo_reg_lo(a_slot) : ci2 == 1 ? promo_reg_hi(a_slot)
																																											   : promo_reg_third(a_slot))));
								} else if (scalar_side == 2 && preg_a_s && tsc_a == 2) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, preg_a_s)));
								} else if (scalar_side == 2) {
									if (a_is_const) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
									}
								} else if (a_is_const) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + coff, build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + coff, stack_reg, 0, MIR_scale_t(1))));
								}
								if (scalar_side != 1) {
									if (b_typed_vec) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, ci2 == 0 ? promo_reg_lo(b_slot) : ci2 == 1 ? promo_reg_hi(b_slot)
																																												   : promo_reg_third(b_slot))));
									} else if (b_is_const) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + coff, build->t0_reg, 0, MIR_scale_t(1))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + coff, stack_reg, 0, MIR_scale_t(1))));
									}
								}
								append_insn(MIR_new_insn(ctx, darith, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
								if (dst_typed_vec) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, ci2 == 0 ? promo_reg_lo(dst_slot) : ci2 == 1 ? promo_reg_hi(dst_slot)
																																			 : promo_reg_third(dst_slot)),
											MIR_new_reg_op(ctx, build->da_reg)));
									promo_mark_dirty(body.promo, dst_slot, ci2);
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(dst_slot) * variant_size + coff, stack_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
								}
							}
							emit_jmp(after_label);
						}
						append_insn(miss_label);
						emit_feedback_miss(cur_ip);
						emit_jmp(helper_label);
						append_insn(helper_label);
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_sync_loop(*body.promo->active_loop, true);
						}
						const int sargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
						emit_dispatch_imm(body.ctx_reg, opcode, sargs_id, cur_ip, 0, 0);
						emit_beq_imm(body.err3_label, 3, build->res_reg);
						emit_bf(fail_for(cur_ip));
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_reload_loop(*body.promo->active_loop);
						}
						append_insn(after_label);
						continue;
					}
				}
				if (fp_ok) {
					const auto src_ok = [&](int p_word, bool p_is_const, int p_idx) {
						if (p_is_const) {
							if (!body.fn->_constants_ptr || 0 > p_idx || p_idx >= body.fn->_constant_count) {
								return false;
							}
							const Variant::Type ct = body.fn->_constants_ptr[p_idx].get_type();
							return cmp_ok ? (ct == Variant::INT || ct == Variant::FLOAT) : ct == fp_ret;
						}
						return addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK && p_idx >= 0 && body.fn->_stack_size > p_idx;
					};
					if (!src_ok(a_word, a_is_const, a_slot) || !src_ok(b_word, b_is_const, b_slot)) {
						fp_ok = false;
					}
				}
				if (fp_ok && (0 > dst_slot || dst_slot >= body.fn->_stack_size)) {
					fp_ok = false;
				}
				if (fp_ok) {
					// Disp-only mem ops (index 0): generator emits [base+disp]
					// directly; index regs force add-chains per access.
					const MIR_label_t helper_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					const int64_t variant_size = int64_t(sizeof(Variant));
					const MIR_reg_t stack_reg = ensure_stack();
					const auto is_typed_temp = [&](int p_slot) {
						for (int ti = 0; body.fn->temporary_slots.size() > ti; ti++) {
							if (body.fn->temporary_slots[ti].first == p_slot && body.fn->temporary_slots[ti].second == Variant::Type(fp_ret)) {
								return true;
							}
						}
						return false;
					};
					{
						int ptype_a = 0;
						int ptype_b = 0;
						int ptype_dst = 0;
						const MIR_reg_t preg_a = a_is_const ? MIR_reg_t(0) : promo_reg_for(a_slot, ptype_a);
						const MIR_reg_t preg_b = b_is_const ? MIR_reg_t(0) : promo_reg_for(b_slot, ptype_b);
						const MIR_reg_t preg_dst = promo_reg_for(dst_slot, ptype_dst);
						(void)ptype_a;
						(void)ptype_b;
						(void)ptype_dst;
						if (!cmp_ok && body.promo && body.promo->active && (preg_a || preg_b || preg_dst)) {
							const PromotedLoopInfo *active_info = body.promo->active_loop;
							const MIR_label_t helper_label = MIR_new_label(ctx);
							const MIR_label_t after_label = MIR_new_label(ctx);
							bool const_base_loaded = false;
							if (fp_ret == Variant::INT) {
								if (preg_a) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, preg_a)));
								} else if (a_is_const) {
									if (!const_base_loaded) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded = true;
									}
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									if (!is_typed_temp(a_slot)) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(fp_ret))));
									}
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
								if (preg_b) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, preg_b)));
								} else if (b_is_const) {
									if (!const_base_loaded) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded = true;
									}
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									if (!is_typed_temp(b_slot)) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(fp_ret))));
									}
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
								if (fp_op == Variant::OP_DIVIDE || fp_op == Variant::OP_MODULE) {
									const MIR_label_t div_ok_label = MIR_new_label(ctx);
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, div_ok_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(INT64_MIN))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, -1)));
									append_insn(div_ok_label);
									append_insn(MIR_new_insn(ctx, fp_op == Variant::OP_DIVIDE ? MIR_DIV : MIR_MOD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
								} else {
									const MIR_insn_code_t arith = fp_op == Variant::OP_ADD ? MIR_ADDO : fp_op == Variant::OP_SUBTRACT ? MIR_SUBO
																																	  : MIR_MULO;
									append_insn(MIR_new_insn(ctx, arith, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
									append_insn(MIR_new_insn(ctx, MIR_BO, MIR_new_label_op(ctx, helper_label)));
								}
								if (preg_dst) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, preg_dst), MIR_new_reg_op(ctx, build->ia_reg)));
								} else {
									const MIR_label_t dst_ok_label = MIR_new_label(ctx);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
									emit_jmp(helper_label);
									append_insn(dst_ok_label);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dst_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
								}
							} else {
								if (preg_a) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, preg_a)));
								} else if (a_is_const) {
									if (!const_base_loaded) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded = true;
									}
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									if (!is_typed_temp(a_slot)) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(fp_ret))));
									}
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
								if (preg_b) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, preg_b)));
								} else if (b_is_const) {
									if (!const_base_loaded) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded = true;
									}
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									if (!is_typed_temp(b_slot)) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(fp_ret))));
									}
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
								const MIR_insn_code_t arith = fp_op == Variant::OP_ADD ? MIR_DADD : fp_op == Variant::OP_SUBTRACT ? MIR_DSUB
										: fp_op == Variant::OP_DIVIDE															  ? MIR_DDIV
																																  : MIR_DMUL;
								append_insn(MIR_new_insn(ctx, arith, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
								if (preg_dst) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, preg_dst), MIR_new_reg_op(ctx, build->da_reg)));
								} else {
									const MIR_label_t dst_ok_label = MIR_new_label(ctx);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
									emit_jmp(helper_label);
									append_insn(dst_ok_label);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(dst_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
								}
							}
							emit_jmp(after_label);
							append_insn(helper_label);
							promo_sync_loop(*active_info, true);
							const int pfargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, pfargs_id, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_bf(fail_for(cur_ip));
							promo_reload_loop(*active_info);
							append_insn(after_label);
							continue;
						}
					}
					if (cmp_ok) {
						const MIR_label_t int_label = MIR_new_label(ctx);
						const MIR_label_t store_label = MIR_new_label(ctx);
						const MIR_insn_code_t icmp = cmp_op == Variant::OP_LESS ? MIR_LT : cmp_op == Variant::OP_LESS_EQUAL ? MIR_LE
								: cmp_op == Variant::OP_GREATER																? MIR_GT
								: cmp_op == Variant::OP_GREATER_EQUAL														? MIR_GE
								: cmp_op == Variant::OP_EQUAL																? MIR_EQ
																															: MIR_NE;
						const MIR_insn_code_t dcmp = cmp_op == Variant::OP_LESS ? MIR_DLT : cmp_op == Variant::OP_LESS_EQUAL ? MIR_DLE
								: cmp_op == Variant::OP_GREATER																 ? MIR_DGT
								: cmp_op == Variant::OP_GREATER_EQUAL														 ? MIR_DGE
								: cmp_op == Variant::OP_EQUAL																 ? MIR_DEQ
																															 : MIR_DNE;
						int ctype_a = 0;
						int ctype_b = 0;
						int ctype_dst = 0;
						const MIR_reg_t preg_a = a_is_const ? MIR_reg_t(0) : promo_reg_for(a_slot, ctype_a);
						const MIR_reg_t preg_b = b_is_const ? MIR_reg_t(0) : promo_reg_for(b_slot, ctype_b);
						const MIR_reg_t preg_dst = promo_reg_for(dst_slot, ctype_dst);
						(void)preg_dst;
						int a_type_k = 0;
						int b_type_k = 0;
						if (preg_a) {
							a_type_k = ctype_a;
						} else if (a_is_const) {
							a_type_k = body.fn->_constants_ptr[a_slot].get_type() == Variant::INT ? 1 : 2;
						}
						if (preg_b) {
							b_type_k = ctype_b;
						} else if (b_is_const) {
							b_type_k = body.fn->_constants_ptr[b_slot].get_type() == Variant::INT ? 1 : 2;
						}
						if (a_type_k && b_type_k && a_type_k != b_type_k) {
							emit_jmp(helper_label);
						} else if (a_type_k || b_type_k) {
							const int known_type = a_type_k ? a_type_k : b_type_k;
							bool const_base_loaded = false;
							if (known_type == 1) {
								if (preg_a) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, preg_a)));
								} else if (a_is_const) {
									if (!const_base_loaded) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded = true;
									}
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
								if (preg_b) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, preg_b)));
								} else if (b_is_const) {
									if (!const_base_loaded) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded = true;
									}
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
								append_insn(MIR_new_insn(ctx, icmp, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
							} else {
								if (preg_a) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, preg_a)));
								} else if (a_is_const) {
									if (!const_base_loaded) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded = true;
									}
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
								if (preg_b) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, preg_b)));
								} else if (b_is_const) {
									if (!const_base_loaded) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded = true;
									}
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
								append_insn(MIR_new_insn(ctx, dcmp, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
							}
							emit_jmp(store_label);
						} else {
							const bool promo_touch = body.promo && body.promo->active && body.promo->active_loop && (preg_a || preg_b || preg_dst);
							if (promo_touch) {
								promo_sync_loop(*body.promo->active_loop, true);
							}
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, int_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, dcmp, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
							emit_jmp(store_label);
							append_insn(int_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, icmp, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
						}
						append_insn(store_label);
						{
							const MIR_label_t dst_ok_label = MIR_new_label(ctx);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
							emit_jmp(helper_label);
							append_insn(dst_ok_label);
						}
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->tag_reg)));
						emit_jmp(after_label);
						append_insn(helper_label);
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_sync_loop(*body.promo->active_loop, true);
						}
						const int cargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
						emit_dispatch_imm(body.ctx_reg, opcode, cargs_id, cur_ip, 0, 0);
						emit_beq_imm(body.err3_label, 3, build->res_reg);
						emit_bf(fail_for(cur_ip));
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_reload_loop(*body.promo->active_loop);
						}
						append_insn(after_label);
						continue;
					}
					int dst_unbox_ty = 0;
					const MIR_reg_t dst_unbox = promo_reg_for(dst_slot, dst_unbox_ty);
					if (!a_is_const && !is_typed_temp(a_slot)) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(fp_ret))));
					}
					if (!b_is_const && !is_typed_temp(b_slot)) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(fp_ret))));
					}
					if (fp_ret == Variant::INT) {
						if (a_is_const || b_is_const) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
						}
						if (a_is_const) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
						}
						if (b_is_const) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
						}
						if (fp_op == Variant::OP_DIVIDE || fp_op == Variant::OP_MODULE) {
							const MIR_label_t div_ok_label = MIR_new_label(ctx);
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, div_ok_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(INT64_MIN))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, -1)));
							append_insn(div_ok_label);
							append_insn(MIR_new_insn(ctx, fp_op == Variant::OP_DIVIDE ? MIR_DIV : MIR_MOD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
						} else {
							const MIR_insn_code_t arith = fp_op == Variant::OP_ADD ? MIR_ADDO : fp_op == Variant::OP_SUBTRACT ? MIR_SUBO
																															  : MIR_MULO;
							append_insn(MIR_new_insn(ctx, arith, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BO, MIR_new_label_op(ctx, helper_label)));
						}
						if (dst_unbox && dst_unbox_ty == 1) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, dst_unbox), MIR_new_reg_op(ctx, build->ia_reg)));
						} else {
							{
								const MIR_label_t dst_ok_label = MIR_new_label(ctx);
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
								emit_jmp(helper_label);
								append_insn(dst_ok_label);
							}
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dst_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
						}
					} else {
						if (a_is_const || b_is_const) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
						}
						if (a_is_const) {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
						}
						if (b_is_const) {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
						}
						const MIR_insn_code_t arith = fp_op == Variant::OP_ADD ? MIR_DADD : fp_op == Variant::OP_SUBTRACT ? MIR_DSUB
								: fp_op == Variant::OP_DIVIDE															  ? MIR_DDIV
																														  : MIR_DMUL;
						append_insn(MIR_new_insn(ctx, arith, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
						if (dst_unbox && dst_unbox_ty == 2) {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, dst_unbox), MIR_new_reg_op(ctx, build->da_reg)));
						} else {
							{
								const MIR_label_t dst_ok_label = MIR_new_label(ctx);
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
								emit_jmp(helper_label);
								append_insn(dst_ok_label);
							}
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(dst_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
						}
					}
					emit_jmp(after_label);
					append_insn(helper_label);
					promo_sync_typed();
					const int fargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
					emit_dispatch_imm(body.ctx_reg, opcode, fargs_id, cur_ip, 0, 0);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_bf(fail_for(cur_ip));
					promo_reload_typed_word(dst_word);
					append_insn(after_label);
					continue;
				}
			}
			if (opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE || opcode == GDScriptFunction::OPCODE_ITERATE_RANGE || opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT || opcode == GDScriptFunction::OPCODE_ITERATE_INT) {
				{
					const PromotedLoopInfo *pinfo = nullptr;
					if (body.promo) {
						if (opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE || opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT) {
							auto pit = body.promo_loops.find(cur_ip);
							if (pit) {
								pinfo = &pit->value;
							}
						} else {
							for (const KeyValue<int, PromotedLoopInfo> &kv : body.promo_loops) {
								if (kv.value.iterate_ip == cur_ip) {
									pinfo = &kv.value;
									break;
								}
							}
						}
					}
					// Unroll-by-4 duplication of this loop body was evaluated
					// and skipped: the ops bench is latency bound, but body
					// duplication interacts with promo sync, stub, and
					// materialization machinery in emit_body, making the
					// change invasive relative to its expected gain.
					if (pinfo) {
						ensure_promo_regs(*pinfo);
						body.promo->active_loop = pinfo;
						body.promo->active = true;
						if (body.tier == GDScriptMIRJIT::TierMode::Tier1 && body.is_top && pinfo->iterate_ip >= 0 && (opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE || opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT)) {
							const String oren = "osrcnt_" + itos(build->reg_name_counter++);
							const MIR_reg_t oreg = MIR_new_func_reg(ctx, func, MIR_T_I64, oren.utf8().get_data());
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, oreg), MIR_new_int_op(ctx, 0)));
							body.osr_counter_regs.insert(pinfo->iterate_ip, oreg);
						}
						PromotedState *pr = body.promo;
						const MIR_label_t cache_init_label = MIR_new_label(ctx);
						Vector<int> cache_init_slots;
						if (opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE || opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT) {
							cache_init_slots = setup_container_caches(*pinfo);
						}
						if (!cache_init_slots.is_empty()) {
							body.osr_cache_skip.insert(pinfo->loop_id);
						}
						const FastProbe &pprobe = fast_probe();
						const int64_t pvs = int64_t(sizeof(Variant));
						const MIR_reg_t pstack = ensure_stack();
						if (opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE || opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT) {
							const bool is_range = opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE;
							const MIR_label_t helper_label = MIR_new_label(ctx);
							const MIR_label_t exit_label = MIR_new_label(ctx);
							const MIR_label_t after_label = MIR_new_label(ctx);
							const MIR_label_t end_label = get_label_for(body, bcode[cur_ip + (is_range ? 6 : 4)]);
							const MIR_label_t fail_label = fail_for(cur_ip);
							const auto emit_pcheck = [&append_insn, &build, ctx, &pprobe, pvs, pstack](int p_slot, int64_t p_want, MIR_label_t p_on_fail) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(p_slot) * pvs + int64_t(pprobe.type_off), pstack, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, p_on_fail), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, p_want)));
							};
							if (is_range) {
								if (!promo_is_temp(pinfo->from_slot, Variant::INT)) {
									emit_pcheck(pinfo->from_slot, int64_t(Variant::INT), helper_label);
								}
								if (!promo_is_temp(pinfo->to_slot, Variant::INT)) {
									emit_pcheck(pinfo->to_slot, int64_t(Variant::INT), helper_label);
								}
								if (!promo_is_temp(pinfo->step_slot, Variant::INT)) {
									emit_pcheck(pinfo->step_slot, int64_t(Variant::INT), helper_label);
								}
							} else if (!promo_is_temp(pinfo->cont_slot, Variant::INT)) {
								emit_pcheck(pinfo->cont_slot, int64_t(Variant::INT), helper_label);
							}
							for (int ai = 0; pinfo->accumulators.size() > ai; ai++) {
								const Variant::Type at = pinfo->accumulators[ai].second == 1 ? Variant::INT : Variant::FLOAT;
								if (!promo_is_temp(pinfo->accumulators[ai].first, at)) {
									emit_pcheck(pinfo->accumulators[ai].first, int64_t(at), fail_label);
								}
							}
							if (is_range) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->counter_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(pinfo->from_slot) * pvs + int64_t(pprobe.int_data_off), pstack, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->iter_reg), MIR_new_reg_op(ctx, pr->counter_reg)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->to_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(pinfo->to_slot) * pvs + int64_t(pprobe.int_data_off), pstack, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->step_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(pinfo->step_slot) * pvs + int64_t(pprobe.int_data_off), pstack, 0, MIR_scale_t(1))));
							} else {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->counter_reg), MIR_new_int_op(ctx, 0)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->iter_reg), MIR_new_int_op(ctx, 0)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->cont_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(pinfo->cont_slot) * pvs + int64_t(pprobe.int_data_off), pstack, 0, MIR_scale_t(1))));
							}
							for (int ai = 0; pinfo->accumulators.size() > ai; ai++) {
								auto ait = pr->slot_regs.find(pinfo->accumulators[ai].first);
								if (ait) {
									emit_promo_load(pinfo->accumulators[ai].first, ait->value, pinfo->accumulators[ai].second, pstack);
								}
							}
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->flag_reg), MIR_new_int_op(ctx, int64_t(pinfo->loop_id + 1))));
							if (is_range) {
								const MIR_label_t less_label = MIR_new_label(ctx);
								const MIR_label_t cont_label = MIR_new_label(ctx);
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, exit_label), MIR_new_reg_op(ctx, pr->counter_reg), MIR_new_reg_op(ctx, pr->to_reg)));
								append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, less_label), MIR_new_reg_op(ctx, pr->counter_reg), MIR_new_reg_op(ctx, pr->to_reg)));
								append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, cont_label), MIR_new_reg_op(ctx, pr->step_reg), MIR_new_int_op(ctx, 0)));
								emit_jmp(exit_label);
								append_insn(less_label);
								append_insn(MIR_new_insn(ctx, MIR_BGT, MIR_new_label_op(ctx, cont_label), MIR_new_reg_op(ctx, pr->step_reg), MIR_new_int_op(ctx, 0)));
								emit_jmp(exit_label);
								append_insn(cont_label);
								emit_jmp(cache_init_label);
							} else {
								append_insn(MIR_new_insn(ctx, MIR_BLE, MIR_new_label_op(ctx, exit_label), MIR_new_reg_op(ctx, pr->cont_reg), MIR_new_int_op(ctx, 0)));
								emit_jmp(cache_init_label);
							}
							append_insn(helper_label);
							const int phargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, phargs_id, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_beq_imm(fail_label, 0, build->res_reg);
							emit_beq_imm(end_label, 2, build->res_reg);
							promo_reload_loop(*pinfo);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->flag_reg), MIR_new_int_op(ctx, int64_t(pinfo->loop_id + 1))));
							emit_jmp(cache_init_label);
							append_insn(exit_label);
							// VM BEGIN writes counter always but the
							// iterator only when the loop is non-empty:
							// sync counter/accumulators, not iterator.
							promo_sync_loop(*pinfo, false);
							emit_jmp(end_label);
							append_insn(cache_init_label);
							emit_cache_init_section(cache_init_slots);
							append_insn(after_label);
						} else if (opcode == GDScriptFunction::OPCODE_ITERATE_RANGE) {
							const MIR_label_t helper_label = MIR_new_label(ctx);
							const MIR_label_t after_label = MIR_new_label(ctx);
							const MIR_label_t exit_label = MIR_new_label(ctx);
							const MIR_label_t assign_label = MIR_new_label(ctx);
							const MIR_label_t neg_label = MIR_new_label(ctx);
							const MIR_label_t end_label = get_label_for(body, bcode[cur_ip + 5]);
							// VM order: counter += step, done check,
							// then iterator = new counter.
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, pr->counter_reg)));
							append_insn(MIR_new_insn(ctx, MIR_ADDO, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, pr->step_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BO, MIR_new_label_op(ctx, helper_label)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->counter_reg), MIR_new_reg_op(ctx, build->ia_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, assign_label), MIR_new_reg_op(ctx, pr->step_reg), MIR_new_int_op(ctx, 0)));
							append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, neg_label), MIR_new_reg_op(ctx, pr->step_reg), MIR_new_int_op(ctx, 0)));
							append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, exit_label), MIR_new_reg_op(ctx, pr->counter_reg), MIR_new_reg_op(ctx, pr->to_reg)));
							emit_jmp(assign_label);
							append_insn(neg_label);
							append_insn(MIR_new_insn(ctx, MIR_BLE, MIR_new_label_op(ctx, exit_label), MIR_new_reg_op(ctx, pr->counter_reg), MIR_new_reg_op(ctx, pr->to_reg)));
							append_insn(assign_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->iter_reg), MIR_new_reg_op(ctx, pr->counter_reg)));
							emit_jmp(after_label);
							append_insn(helper_label);
							promo_sync_loop(*pinfo, true);
							const int phargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, phargs_id, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_beq_imm(fail_for(cur_ip), 0, build->res_reg);
							promo_reload_loop(*pinfo);
							emit_beq_imm(exit_label, 2, build->res_reg);
							emit_jmp(after_label);
							append_insn(exit_label);
							promo_sync_loop(*pinfo, true);
							emit_jmp(end_label);
							append_insn(after_label);
							emit_loop_osr_check(*pinfo, cur_ip, incr);
						} else {
							const MIR_label_t helper_label = MIR_new_label(ctx);
							const MIR_label_t after_label = MIR_new_label(ctx);
							const MIR_label_t exit_label = MIR_new_label(ctx);
							const MIR_label_t end_label = get_label_for(body, bcode[cur_ip + 4]);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, pr->counter_reg)));
							append_insn(MIR_new_insn(ctx, MIR_ADDO, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 1)));
							append_insn(MIR_new_insn(ctx, MIR_BO, MIR_new_label_op(ctx, helper_label)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->counter_reg), MIR_new_reg_op(ctx, build->ia_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, exit_label), MIR_new_reg_op(ctx, pr->counter_reg), MIR_new_reg_op(ctx, pr->cont_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->iter_reg), MIR_new_reg_op(ctx, pr->counter_reg)));
							emit_jmp(after_label);
							append_insn(helper_label);
							promo_sync_loop(*pinfo, true);
							const int phargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, phargs_id, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_beq_imm(fail_for(cur_ip), 0, build->res_reg);
							promo_reload_loop(*pinfo);
							emit_beq_imm(exit_label, 2, build->res_reg);
							emit_jmp(after_label);
							append_insn(exit_label);
							promo_sync_loop(*pinfo, true);
							emit_jmp(end_label);
							append_insn(after_label);
							emit_loop_osr_check(*pinfo, cur_ip, incr);
						}
						continue;
					}
				}
				const FastProbe &probe = fast_probe();
				const int64_t variant_size = int64_t(sizeof(Variant));
				auto slot_of = [](int p_word) { return p_word & GDScriptFunction::ADDR_MASK; };
				auto is_stack_slot = [&](int p_word) {
					return addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK && slot_of(p_word) >= 0 && body.fn->_stack_size > slot_of(p_word);
				};
				bool native_ok = probe.ok;
				int counter_slot = -1, from_slot = -1, to_slot = -1, step_slot = -1, iter_slot = -1, cont_slot = -1;
				if (native_ok && opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE) {
					counter_slot = slot_of(bcode[cur_ip + 1]);
					from_slot = slot_of(bcode[cur_ip + 2]);
					to_slot = slot_of(bcode[cur_ip + 3]);
					step_slot = slot_of(bcode[cur_ip + 4]);
					iter_slot = slot_of(bcode[cur_ip + 5]);
					native_ok = is_stack_slot(bcode[cur_ip + 1]) && is_stack_slot(bcode[cur_ip + 2]) && is_stack_slot(bcode[cur_ip + 3]) && is_stack_slot(bcode[cur_ip + 4]) && is_stack_slot(bcode[cur_ip + 5]);
				} else if (native_ok && opcode == GDScriptFunction::OPCODE_ITERATE_RANGE) {
					counter_slot = slot_of(bcode[cur_ip + 1]);
					to_slot = slot_of(bcode[cur_ip + 2]);
					step_slot = slot_of(bcode[cur_ip + 3]);
					iter_slot = slot_of(bcode[cur_ip + 4]);
					native_ok = is_stack_slot(bcode[cur_ip + 1]) && is_stack_slot(bcode[cur_ip + 2]) && is_stack_slot(bcode[cur_ip + 3]) && is_stack_slot(bcode[cur_ip + 4]);
				} else if (native_ok && opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT) {
					counter_slot = slot_of(bcode[cur_ip + 1]);
					cont_slot = slot_of(bcode[cur_ip + 2]);
					iter_slot = slot_of(bcode[cur_ip + 3]);
					native_ok = is_stack_slot(bcode[cur_ip + 1]) && is_stack_slot(bcode[cur_ip + 2]) && is_stack_slot(bcode[cur_ip + 3]);
				} else if (native_ok && opcode == GDScriptFunction::OPCODE_ITERATE_INT) {
					counter_slot = slot_of(bcode[cur_ip + 1]);
					cont_slot = slot_of(bcode[cur_ip + 2]);
					iter_slot = slot_of(bcode[cur_ip + 3]);
					native_ok = is_stack_slot(bcode[cur_ip + 1]) && is_stack_slot(bcode[cur_ip + 2]) && is_stack_slot(bcode[cur_ip + 3]);
				} else {
					native_ok = false;
				}
				if (native_ok) {
					const MIR_label_t helper_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					const MIR_reg_t idx_reg = build->t0_reg;
					const MIR_reg_t idx_reg2 = build->t1_reg;
					const MIR_reg_t stack_reg = ensure_stack();
					const auto emit_load_stack = [&]() {};
					const auto is_int_temp = [&](int p_slot) {
						for (int ti = 0; body.fn->temporary_slots.size() > ti; ti++) {
							if (body.fn->temporary_slots[ti].first == p_slot && body.fn->temporary_slots[ti].second == Variant::INT) {
								return true;
							}
						}
						return false;
					};
					const auto emit_check_int = [&](MIR_reg_t p_idx_reg, int p_slot) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(p_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
					};
					const auto emit_load_int = [&](MIR_reg_t p_dst, MIR_reg_t p_idx_reg, int p_slot) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(p_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
					};
					const auto emit_store_int_reg = [&](int p_slot, MIR_reg_t p_src) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(p_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(p_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, p_src)));
					};
					emit_load_stack();
					if (opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE) {
						const MIR_label_t end_label = get_label_for(body, bcode[cur_ip + 6]);
						const MIR_label_t cont_label = MIR_new_label(ctx);
						const MIR_label_t less_label = MIR_new_label(ctx);
						if (!is_int_temp(from_slot)) {
							emit_check_int(idx_reg, from_slot);
						}
						if (!is_int_temp(to_slot)) {
							emit_check_int(idx_reg, to_slot);
						}
						if (!is_int_temp(step_slot)) {
							emit_check_int(idx_reg, step_slot);
						}
						emit_load_int(build->ia_reg, idx_reg, from_slot);
						emit_load_int(build->ib_reg, idx_reg, to_slot);
						emit_load_int(build->tag_reg, idx_reg, step_slot);
						emit_store_int_reg(counter_slot, build->ia_reg);
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, end_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
						append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, less_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
						append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, cont_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
						emit_jmp(end_label);
						append_insn(less_label);
						append_insn(MIR_new_insn(ctx, MIR_BGT, MIR_new_label_op(ctx, cont_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
						emit_jmp(end_label);
						append_insn(cont_label);
						emit_store_int_reg(iter_slot, build->ia_reg);
						emit_jmp(after_label);
					} else if (opcode == GDScriptFunction::OPCODE_ITERATE_RANGE) {
						const MIR_label_t end_label = get_label_for(body, bcode[cur_ip + 5]);
						const MIR_label_t assign_label = MIR_new_label(ctx);
						const MIR_label_t neg_label = MIR_new_label(ctx);
						if (!is_int_temp(to_slot)) {
							emit_check_int(idx_reg, to_slot);
						}
						if (!is_int_temp(step_slot)) {
							emit_check_int(idx_reg, step_slot);
						}
						emit_load_int(build->ib_reg, idx_reg, to_slot);
						emit_load_int(build->tag_reg, idx_reg, step_slot);
						emit_load_int(build->ia_reg, idx_reg, counter_slot);
						append_insn(MIR_new_insn(ctx, MIR_ADDO, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->tag_reg)));
						append_insn(MIR_new_insn(ctx, MIR_BO, MIR_new_label_op(ctx, helper_label)));
						emit_store_int_reg(counter_slot, build->ia_reg);
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, assign_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
						append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, neg_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
						append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, end_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
						emit_jmp(assign_label);
						append_insn(neg_label);
						append_insn(MIR_new_insn(ctx, MIR_BLE, MIR_new_label_op(ctx, end_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
						append_insn(assign_label);
						emit_store_int_reg(iter_slot, build->ia_reg);
						emit_jmp(after_label);
					} else if (opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT) {
						const MIR_label_t end_label = get_label_for(body, bcode[cur_ip + 4]);
						if (!is_int_temp(cont_slot)) {
							emit_check_int(idx_reg, cont_slot);
						}
						emit_load_int(build->ib_reg, idx_reg, cont_slot);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(counter_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(counter_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
						append_insn(MIR_new_insn(ctx, MIR_BLE, MIR_new_label_op(ctx, end_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(iter_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(iter_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
						emit_jmp(after_label);
					} else {
						const MIR_label_t end_label = get_label_for(body, bcode[cur_ip + 4]);
						if (!is_int_temp(cont_slot)) {
							emit_check_int(idx_reg, cont_slot);
						}
						emit_load_int(build->ib_reg, idx_reg, cont_slot);
						emit_load_int(build->ia_reg, idx_reg, counter_slot);
						append_insn(MIR_new_insn(ctx, MIR_ADDO, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 1)));
						append_insn(MIR_new_insn(ctx, MIR_BO, MIR_new_label_op(ctx, helper_label)));
						emit_store_int_reg(counter_slot, build->ia_reg);
						append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, end_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
						emit_store_int_reg(iter_slot, build->ia_reg);
						emit_jmp(after_label);
					}
					append_insn(helper_label);
					const int hargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
					emit_dispatch_imm(body.ctx_reg, opcode, hargs_id, cur_ip, 0, 0);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_beq_imm(fail_for(cur_ip), 0, build->res_reg);
					const int toff = jump_target_offset(opcode);
					emit_beq_imm(get_label_for(body, bcode[cur_ip + toff]), 2, build->res_reg);
					append_insn(after_label);
					continue;
				}
			}
			if (opcode == GDScriptFunction::OPCODE_LINE) {
				// Native line store; poll helper only when a debugger was
				// active at JIT entry / last dispatch (flag in helpers).
				const MIR_label_t after_label = MIR_new_label(ctx);
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, line_ptr)), body.ctx_reg, 0, MIR_scale_t(1))));
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, 0, build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(bcode[cur_ip + 1]))));
				append_insn(MIR_new_insn(ctx, MIR_BF, MIR_new_label_op(ctx, after_label), MIR_new_reg_op(ctx, ensure_flag())));
				if (has_virtual_temps()) {
					store_virtual_temps();
				}
				const int largs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
				emit_dispatch_imm(body.ctx_reg, opcode, largs_id, cur_ip, 0, 0);
				emit_beq_imm(body.err3_label, 3, build->res_reg);
				emit_bf(fail_for(cur_ip));
				append_insn(after_label);
				continue;
			}
			if (is_return_op(opcode)) {
				promo_sync_typed();
			}
			if (opcode == GDScriptFunction::OPCODE_RETURN && body.fn->return_type.kind == GDScriptDataType::BUILTIN && (body.fn->return_type.builtin_type == Variant::INT || body.fn->return_type.builtin_type == Variant::FLOAT)) {
				const int src_word = bcode[cur_ip + 1];
				if (addr_type_of(src_word) == GDScriptFunction::ADDR_TYPE_STACK && (src_word & GDScriptFunction::ADDR_MASK) >= 0 && body.fn->_stack_size > (src_word & GDScriptFunction::ADDR_MASK)) {
					const FastProbe &probe = fast_probe();
					if (probe.ok) {
						const int64_t variant_size = int64_t(sizeof(Variant));
						const int src_slot = src_word & GDScriptFunction::ADDR_MASK;
						const Variant::Type ret_type = body.fn->return_type.builtin_type;
						const MIR_label_t helper_label = MIR_new_label(ctx);
						const MIR_reg_t stack_reg = ensure_stack();
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, retvalue)), body.ctx_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(src_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(ret_type))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(ret_type))));
						if (ret_type == Variant::INT) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(src_slot) * variant_size + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(probe.int_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ib_reg)));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(src_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(probe.float_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
						}
						emit_jmp(body.err3_label);
						append_insn(helper_label);
						const int rargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
						emit_dispatch_imm(body.ctx_reg, opcode, rargs_id, cur_ip, 0, 0);
						emit_beq_imm(body.err3_label, 3, build->res_reg);
						emit_bf(fail_for(cur_ip));
						emit_jmp(body.err3_label);
						continue;
					}
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_ASSIGN || (opcode == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN && bcode[cur_ip + 3] == int(Variant::INT))) && body.promo && body.promo->active && body.promo->active_loop) {
				const PromotedLoopInfo *active_info = body.promo->active_loop;
				const int dst_word = bcode[cur_ip + 1];
				const int src_word = bcode[cur_ip + 2];
				const int dst_slot = addr_type_of(dst_word) == GDScriptFunction::ADDR_TYPE_STACK && (dst_word & GDScriptFunction::ADDR_MASK) >= 0 && body.fn->_stack_size > (dst_word & GDScriptFunction::ADDR_MASK) ? (dst_word & GDScriptFunction::ADDR_MASK) : -1;
				const int src_slot = addr_type_of(src_word) == GDScriptFunction::ADDR_TYPE_STACK && (src_word & GDScriptFunction::ADDR_MASK) >= 0 && body.fn->_stack_size > (src_word & GDScriptFunction::ADDR_MASK) ? (src_word & GDScriptFunction::ADDR_MASK) : -1;
				int dtype = 0;
				int stype = 0;
				const MIR_reg_t dreg = dst_slot >= 0 ? promo_reg_for(dst_slot, dtype) : MIR_reg_t(0);
				const MIR_reg_t sreg = src_slot >= 0 ? promo_reg_for(src_slot, stype) : MIR_reg_t(0);
				const bool reset_flag = active_info->is_while && dst_slot == active_info->counter_slot && cur_ip != active_info->incr_ip;
				if (dreg || sreg) {
					if (dreg && sreg && dtype == stype) {
						if (dtype == 1) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, sreg)));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, sreg)));
						}
						if (reset_flag) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.promo->flag_reg), MIR_new_int_op(ctx, 0)));
						}
						continue;
					}
					const FastProbe &probe = fast_probe();
					const int64_t variant_size = int64_t(sizeof(Variant));
					const MIR_label_t helper_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					if (dreg && src_slot >= 0) {
						const MIR_reg_t stack_reg2 = ensure_stack();
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(src_slot) * variant_size + int64_t(probe.type_off), stack_reg2, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(dtype == 1 ? int(Variant::INT) : int(Variant::FLOAT)))));
						emit_promo_load(src_slot, dreg, dtype, stack_reg2);
						if (reset_flag) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.promo->flag_reg), MIR_new_int_op(ctx, 0)));
						}
						emit_jmp(after_label);
					}
					append_insn(helper_label);
					promo_sync_loop(*active_info, true);
					const int aargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
					emit_dispatch_imm(body.ctx_reg, opcode, aargs_id, cur_ip, 0, 0);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_bf(fail_for(cur_ip));
					promo_reload_loop(*active_info);
					if (reset_flag) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, body.promo->flag_reg), MIR_new_int_op(ctx, 0)));
					}
					append_insn(after_label);
					continue;
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_JUMP_IF || opcode == GDScriptFunction::OPCODE_JUMP_IF_NOT) && fast_probe().ok) {
				const int cond_word = bcode[cur_ip + 1];
				const int cond_slot = cond_word & GDScriptFunction::ADDR_MASK;
				if (addr_type_of(cond_word) == GDScriptFunction::ADDR_TYPE_STACK && cond_slot >= 0 && body.fn->_stack_size > cond_slot) {
					const FastProbe &probe = fast_probe();
					const int64_t variant_size = int64_t(sizeof(Variant));
					const MIR_label_t helper_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					const MIR_label_t bool_label = MIR_new_label(ctx);
					const MIR_label_t int_label = MIR_new_label(ctx);
					const MIR_label_t target_label = get_label_for(body, bcode[cur_ip + 2]);
					const bool while_exit_sync = body.promo && body.promo->active && body.promo->active_loop && body.promo->active_loop->is_while && bcode[cur_ip + 2] == body.promo->active_loop->end_ip;
					MIR_label_t while_sync_label = target_label;
					MIR_label_t exit_branch_label = target_label;
					if (while_exit_sync) {
						while_sync_label = MIR_new_label(ctx);
						exit_branch_label = while_sync_label;
					}
					const MIR_reg_t stack_reg3 = ensure_stack();
					const bool jump_if_not = opcode == GDScriptFunction::OPCODE_JUMP_IF_NOT;
					int ptype = 0;
					const MIR_reg_t preg = promo_reg_for(cond_slot, ptype);
					const auto emit_exit_sync = [&]() {
						if (body.promo && body.promo->active && body.promo->active_loop && !body.promo->active_loop->is_while && bcode[cur_ip + 2] == body.promo->active_loop->end_ip) {
							promo_sync_loop(*body.promo->active_loop, true);
						}
					};
					const auto emit_branch_nonzero = [&](MIR_reg_t p_reg) {
						emit_exit_sync();
						append_insn(MIR_new_insn(ctx, jump_if_not ? MIR_BEQ : MIR_BNE, MIR_new_label_op(ctx, exit_branch_label), MIR_new_reg_op(ctx, p_reg), MIR_new_int_op(ctx, 0)));
					};
					const auto emit_branch_zeroflag = [&](MIR_reg_t p_reg) {
						emit_exit_sync();
						append_insn(MIR_new_insn(ctx, jump_if_not ? MIR_BT : MIR_BF, MIR_new_label_op(ctx, exit_branch_label), MIR_new_reg_op(ctx, p_reg)));
					};
					if (preg && ptype == 1) {
						emit_branch_nonzero(preg);
						emit_jmp(after_label);
					} else {
						if (preg) {
							promo_sync_loop(*body.promo->active_loop, true);
						}
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(cond_slot) * variant_size + int64_t(probe.type_off), stack_reg3, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, bool_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, int_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
						append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(cond_slot) * variant_size + int64_t(probe.float_data_off), stack_reg3, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_double_op(ctx, 0.0)));
						append_insn(MIR_new_insn(ctx, MIR_DEQ, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
						emit_branch_zeroflag(build->tag_reg);
						emit_jmp(after_label);
						append_insn(bool_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(cond_slot) * variant_size + int64_t(probe.int_data_off), stack_reg3, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_AND, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 1)));
						emit_branch_nonzero(build->ia_reg);
						emit_jmp(after_label);
						append_insn(int_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(cond_slot) * variant_size + int64_t(probe.int_data_off), stack_reg3, 0, MIR_scale_t(1))));
						emit_branch_nonzero(build->ia_reg);
						emit_jmp(after_label);
					}
					if (while_exit_sync) {
						append_insn(while_sync_label);
						promo_sync_loop(*body.promo->active_loop, true);
						emit_jmp(target_label);
					}
					append_insn(helper_label);
					if (body.promo && body.promo->active && body.promo->active_loop) {
						promo_sync_loop(*body.promo->active_loop, true);
					}
					const int jargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
					emit_dispatch_imm(body.ctx_reg, opcode, jargs_id, cur_ip, 0, 0);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_beq_imm(fail_for(cur_ip), -1, build->res_reg);
					emit_exit_sync();
					append_insn(MIR_new_insn(ctx, jump_if_not ? MIR_BF : MIR_BT, MIR_new_label_op(ctx, exit_branch_label), MIR_new_reg_op(ctx, build->res_reg)));
					append_insn(after_label);
					continue;
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_ASSIGN || opcode == GDScriptFunction::OPCODE_ASSIGN_NULL || opcode == GDScriptFunction::OPCODE_ASSIGN_TRUE || opcode == GDScriptFunction::OPCODE_ASSIGN_FALSE || opcode == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN) && fast_probe().ok) {
				const int dst_word = bcode[cur_ip + 1];
				const int dst_slot = addr_type_of(dst_word) == GDScriptFunction::ADDR_TYPE_STACK ? (dst_word & GDScriptFunction::ADDR_MASK) : -1;
				const bool is_value_assign = opcode == GDScriptFunction::OPCODE_ASSIGN || opcode == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN;
				const int src_word = is_value_assign ? bcode[cur_ip + 2] : -1;
				const int src_slot = is_value_assign && addr_type_of(src_word) == GDScriptFunction::ADDR_TYPE_STACK ? (src_word & GDScriptFunction::ADDR_MASK) : -1;
				const int var_type = opcode == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN ? bcode[cur_ip + 3] : -1;
				const bool dst_ok = dst_slot >= 0 && body.fn->_stack_size > dst_slot;
				const bool src_ok = !is_value_assign || (src_slot >= 0 && body.fn->_stack_size > src_slot);
				const bool type_ok = opcode != GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN || (var_type >= 0 && var_type < Variant::VARIANT_MAX && jit_tag_is_trivial(var_type));
				if (dst_ok && src_ok && type_ok) {
					const FastProbe &probe = fast_probe();
					const int64_t variant_size = int64_t(sizeof(Variant));
					const MIR_reg_t stack_reg4 = ensure_stack();
					const auto slot_is_typed_vec = [&body](int p_slot) {
						if (!body.typed_active) {
							return false;
						}
						auto it = body.typed_slots.find(p_slot);
						return it && slot_type_is_struct(it->value);
					};
					if (!slot_is_typed_vec(dst_slot) && (src_slot < 0 || !slot_is_typed_vec(src_slot))) {
						int dtype = 0;
						int stype = 0;
						const MIR_reg_t dreg = promo_reg_for(dst_slot, dtype);
						const MIR_reg_t sreg = src_slot >= 0 ? promo_reg_for(src_slot, stype) : MIR_reg_t(0);
						bool emit_fast = true;
						if (!is_value_assign) {
							// ASSIGN_NULL/TRUE/FALSE to a promoted slot: let the
							// generic path handle sync/reload.
							if (dreg) {
								emit_fast = false;
							}
						} else {
							if (dreg) {
								if (dtype != 1 && dtype != 2) {
									emit_fast = false;
								} else if (opcode == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN && var_type != (dtype == 1 ? int(Variant::INT) : int(Variant::FLOAT))) {
									emit_fast = false;
								} else if (sreg && stype != dtype) {
									emit_fast = false;
								}
							} else if (sreg) {
								if (opcode == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN && var_type != (stype == 1 ? int(Variant::INT) : int(Variant::FLOAT))) {
									emit_fast = false;
								}
							}
						}
						if (emit_fast) {
							const uint64_t trivial_mask = jit_trivial_tag_mask();
							const int64_t payload_words = (int64_t(sizeof(Variant)) - int64_t(probe.int_data_off)) / 8;
							const MIR_label_t helper_label = MIR_new_label(ctx);
							const MIR_label_t after_label = MIR_new_label(ctx);
							const auto emit_trivial_check = [&](MIR_reg_t p_tag_reg, MIR_label_t p_fail_label) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 1)));
								append_insn(MIR_new_insn(ctx, MIR_LSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, p_tag_reg)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(trivial_mask))));
								append_insn(MIR_new_insn(ctx, MIR_AND, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->ia_reg)));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, p_fail_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
							};
							const auto emit_assign_helper = [&]() {
								append_insn(helper_label);
								if (opcode == GDScriptFunction::OPCODE_ASSIGN && !dreg && !sreg && src_slot >= 0) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, stack_reg4)));
									if (int64_t(dst_slot) * variant_size != 0) {
										append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(dst_slot) * variant_size)));
									}
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, stack_reg4)));
									if (int64_t(src_slot) * variant_size != 0) {
										append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, int64_t(src_slot) * variant_size)));
									}
									append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, build->vassign_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
									emit_jmp(after_label);
								} else {
									if (body.promo && body.promo->active && body.promo->active_loop) {
										promo_sync_loop(*body.promo->active_loop, true);
									}
									promo_sync_typed();
									const int aargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
									emit_dispatch_imm(body.ctx_reg, opcode, aargs_id, cur_ip, 0, 0);
									emit_beq_imm(body.err3_label, 3, build->res_reg);
									emit_bf(fail_for(cur_ip));
									if (body.promo && body.promo->active && body.promo->active_loop) {
										promo_reload_loop(*body.promo->active_loop);
									}
									promo_reload_typed();
								}
								append_insn(after_label);
							};
							if (!is_value_assign) {
								// Non-promoted dst: overwrite a trivial value.
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), stack_mem_op(MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg4, dst_slot)));
								emit_trivial_check(build->tag_reg, helper_label);
								const int64_t new_type = (opcode == GDScriptFunction::OPCODE_ASSIGN_NULL) ? int64_t(Variant::NIL) : int64_t(Variant::BOOL);
								int64_t new_val = 0;
								if (opcode == GDScriptFunction::OPCODE_ASSIGN_TRUE) {
									new_val = 1;
								}
								append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg4, dst_slot), MIR_new_int_op(ctx, new_type)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, new_val)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I64, int64_t(dst_slot) * variant_size + int64_t(probe.int_data_off), stack_reg4, dst_slot), MIR_new_reg_op(ctx, build->ia_reg)));
								emit_jmp(after_label);
								emit_assign_helper();
							} else if (dreg) {
								// Promoted scalar dst.
								const int expected_tag = dtype == 1 ? int(Variant::INT) : int(Variant::FLOAT);
								if (sreg) {
									if (dtype == 1) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, sreg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, sreg)));
									}
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), stack_mem_op(MIR_T_I32, int64_t(src_slot) * variant_size + int64_t(probe.type_off), stack_reg4, src_slot)));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, expected_tag)));
									if (dtype == 1) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, dreg), stack_mem_op(MIR_T_I64, int64_t(src_slot) * variant_size + int64_t(probe.int_data_off), stack_reg4, src_slot)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, dreg), stack_mem_op(MIR_T_D, int64_t(src_slot) * variant_size + int64_t(probe.float_data_off), stack_reg4, src_slot)));
									}
								}
								emit_jmp(after_label);
								emit_assign_helper();
							} else if (sreg) {
								// Promoted scalar src, non-promoted dst.
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), stack_mem_op(MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg4, dst_slot)));
								emit_trivial_check(build->tag_reg, helper_label);
								const int src_tag = stype == 1 ? int(Variant::INT) : int(Variant::FLOAT);
								append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg4, dst_slot), MIR_new_int_op(ctx, src_tag)));
								if (stype == 1) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I64, int64_t(dst_slot) * variant_size + int64_t(probe.int_data_off), stack_reg4, dst_slot), MIR_new_reg_op(ctx, sreg)));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, stack_mem_op(MIR_T_D, int64_t(dst_slot) * variant_size + int64_t(probe.float_data_off), stack_reg4, dst_slot), MIR_new_reg_op(ctx, sreg)));
								}
								emit_jmp(after_label);
								emit_assign_helper();
							} else {
								// Both stack slots: guard both trivial tags (no deinit /
								// no refcount), then copy tag + full payload.
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), stack_mem_op(MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg4, dst_slot)));
								emit_trivial_check(build->tag_reg, helper_label);
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), stack_mem_op(MIR_T_I32, int64_t(src_slot) * variant_size + int64_t(probe.type_off), stack_reg4, src_slot)));
								emit_trivial_check(build->tag_reg, helper_label);
								if (opcode == GDScriptFunction::OPCODE_ASSIGN_TYPED_BUILTIN) {
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(var_type))));
								}
								append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg4, dst_slot), MIR_new_reg_op(ctx, build->tag_reg)));
								for (int64_t pw = 0; payload_words > pw; pw++) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), stack_mem_op(MIR_T_I64, int64_t(src_slot) * variant_size + int64_t(probe.int_data_off) + pw * 8, stack_reg4, src_slot)));
									append_insn(MIR_new_insn(ctx, MIR_MOV, stack_mem_op(MIR_T_I64, int64_t(dst_slot) * variant_size + int64_t(probe.int_data_off) + pw * 8, stack_reg4, dst_slot), MIR_new_reg_op(ctx, build->t0_reg)));
								}
								emit_jmp(after_label);
								emit_assign_helper();
							}
							continue;
						}
					}
				}
			}
			if (opcode == GDScriptFunction::OPCODE_CALL || opcode == GDScriptFunction::OPCODE_CALL_RETURN || opcode == GDScriptFunction::OPCODE_CALL_ASYNC) {
				int dsite_idx = -1;
				for (int si = 0; build->sites.size() > si; si++) {
					if (build->sites.write[si].caller == body.fn && build->sites.write[si].ip == cur_ip && build->sites.write[si].guard_kind == JIT_KIND_DYNAMIC_INLINE_GUARD && build->sites.write[si].depth == body.self_depth) {
						dsite_idx = si;
						break;
					}
				}
				if (dsite_idx >= 0) {
					const InlineSiteDesc desc = build->sites.write[dsite_idx];
					const MIR_label_t normal_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					const MIR_label_t finish_label = MIR_new_label(ctx);
					pending_after_label = after_label;
					const int callsite_args_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
					if (body.promo && body.promo->active && body.promo->active_loop) {
						const int icount = bcode[cur_ip + 1];
						const int parc = icount >= 0 && incr > icount + 2 ? bcode[cur_ip + 2 + icount] : -1;
						if (parc >= 0 && icount >= parc) {
							for (int ai = 0; parc > ai; ai++) {
								const int w = bcode[cur_ip + 2 + ai];
								if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
									const int slot = w & GDScriptFunction::ADDR_MASK;
									if (slot >= 0 && body.fn->_stack_size > slot) {
										int stype = 0;
										const MIR_reg_t sreg = promo_reg_for(slot, stype);
										if (sreg) {
											emit_promo_store(slot, sreg, stype, ensure_stack());
										}
									}
								}
							}
						}
					}
					promo_sync_typed_call_args(opcode, cur_ip, incr);
					emit_inline_ctx_dynamic(desc.block_reg, false);
					const int icount = bcode[cur_ip + 1];
					const int argc = bcode[cur_ip + 2 + icount];
					const int base_word = bcode[cur_ip + 2 + argc];
					emit_ptr_compute(base_word, build->walk_reg, normal_label);
					const StringName &cname = body.fn->_global_names_ptr[desc.name_idx];
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(uintptr_t(&cname)))));
					const bool dyn_native_prep = native_prep_eligible(desc.target, desc.argc);
					if (dyn_native_prep) {
						MIR_item_t dgip = get_direct_import("gdjit_inline_prepare_dynamic_guard");
						append_insn(MIR_new_call_insn(ctx, size_t(7),
								MIR_new_ref_op(ctx, build->inline_dynamic_guard_proto_item),
								MIR_new_ref_op(ctx, dgip),
								MIR_new_reg_op(ctx, build->res_reg),
								MIR_new_reg_op(ctx, desc.block_reg),
								MIR_new_reg_op(ctx, build->walk_reg),
								MIR_new_int_op(ctx, int64_t(uintptr_t(desc.target))),
								MIR_new_reg_op(ctx, build->t0_reg)));
						emit_beq_imm(normal_label, 0, build->res_reg);
						emit_native_prep(desc.target, desc.target_entry, desc.block_reg, callsite_args_id, cur_ip, normal_label, desc.argc, build->res_reg);
					} else {
						MIR_item_t dip = get_direct_import("gdjit_inline_prepare_dynamic");
						append_insn(MIR_new_call_insn(ctx, size_t(9),
								MIR_new_ref_op(ctx, build->inline_dynamic_proto_item),
								MIR_new_ref_op(ctx, dip),
								MIR_new_reg_op(ctx, build->res_reg),
								MIR_new_reg_op(ctx, body.ctx_reg),
								MIR_new_int_op(ctx, int64_t(callsite_args_id)),
								MIR_new_int_op(ctx, int64_t(uintptr_t(desc.target))),
								MIR_new_reg_op(ctx, desc.block_reg),
								MIR_new_reg_op(ctx, build->walk_reg),
								MIR_new_reg_op(ctx, build->t0_reg)));
						emit_beq_imm(normal_label, 0, build->res_reg);
					}
					emit_inline_child(desc.target, desc.target_entry, desc.block_reg, desc.dst_word, callsite_args_id, finish_label, after_label, cur_ip);
					append_insn(finish_label);
					emit_native_finish(desc.target, desc.block_reg, desc.dst_word, cur_ip, fail_for(cur_ip), after_label, false, desc.result_type);
					promo_reload_typed_word(desc.dst_word);
					append_insn(normal_label);
					body.stack_ready = false;
					body.flag_ready = false;
				}
				int fsite_idx = -1;
				for (int si = 0; build->sites.size() > si; si++) {
					if (build->sites.write[si].caller == body.fn && build->sites.write[si].ip == cur_ip && build->sites.write[si].guard_kind == JIT_KIND_OUTLINED_GUARD && build->sites.write[si].depth == body.self_depth) {
						fsite_idx = si;
						break;
					}
				}
				if (fsite_idx >= 0) {
					const InlineSiteDesc desc = build->sites.write[fsite_idx];
					const MIR_label_t normal_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					const MIR_label_t finish_label = MIR_new_label(ctx);
					pending_after_label = after_label;
					const int callsite_args_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
					emit_native_script_guard(body.ctx_reg, normal_label, int64_t(uintptr_t(static_cast<Object *>(body.fn->get_script()))));
					if (body.promo && body.promo->active && body.promo->active_loop) {
						const int icount = bcode[cur_ip + 1];
						const int parc = icount >= 0 && incr > icount + 2 ? bcode[cur_ip + 2 + icount] : -1;
						if (parc >= 0 && icount >= parc) {
							for (int ai = 0; parc > ai; ai++) {
								const int w = bcode[cur_ip + 2 + ai];
								if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
									const int slot = w & GDScriptFunction::ADDR_MASK;
									if (slot >= 0 && body.fn->_stack_size > slot) {
										int stype = 0;
										const MIR_reg_t sreg = promo_reg_for(slot, stype);
										if (sreg) {
											emit_promo_store(slot, sreg, stype, ensure_stack());
										}
									}
								}
							}
						}
					}
					promo_sync_typed_call_args(opcode, cur_ip, incr);
					emit_inline_ctx_dynamic(desc.block_reg, true);
					emit_native_prep(desc.target, desc.target_entry, desc.block_reg, callsite_args_id, cur_ip, fail_for(cur_ip), desc.argc);
					emit_inline_child(desc.target, desc.target_entry, desc.block_reg, desc.dst_word, callsite_args_id, finish_label, after_label, cur_ip);
					append_insn(finish_label);
					emit_native_finish(desc.target, desc.block_reg, desc.dst_word, cur_ip, fail_for(cur_ip), after_label, false, desc.result_type);
					promo_reload_typed_word(desc.dst_word);
					append_insn(normal_label);
					body.stack_ready = false;
					body.flag_ready = false;
				}
			}
			if (opcode == GDScriptFunction::OPCODE_CALL || opcode == GDScriptFunction::OPCODE_CALL_RETURN || opcode == GDScriptFunction::OPCODE_CALL_ASYNC) {
				int out_idx = -1;
				for (int oi = 0; build->outlined_sites.size() > oi; oi++) {
					if (build->outlined_sites.write[oi].caller == body.fn && build->outlined_sites.write[oi].ip == cur_ip) {
						out_idx = oi;
						break;
					}
				}
				if (out_idx >= 0) {
					const OutlinedSiteDesc desc = build->outlined_sites.write[out_idx];
					const MIR_label_t normal_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					const MIR_label_t resume_label = MIR_new_label(ctx);
					pending_after_label = after_label;
					const int64_t target_imm = int64_t(uintptr_t(desc.target));
					const int callsite_args_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
					emit_native_script_guard(body.ctx_reg, normal_label, int64_t(uintptr_t(static_cast<Object *>(body.fn->get_script()))));
					if (desc.per_invocation) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->outlined_depth_ptr_reg), MIR_new_int_op(ctx, int64_t((intptr_t)&gdjit_outlined_depth))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, 0, build->outlined_depth_ptr_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, normal_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 512)));
					}
					if (body.promo && body.promo->active && body.promo->active_loop) {
						const int icount = bcode[cur_ip + 1];
						const int parc = icount >= 0 && incr > icount + 2 ? bcode[cur_ip + 2 + icount] : -1;
						if (parc >= 0 && icount >= parc) {
							for (int ai = 0; parc > ai; ai++) {
								const int w = bcode[cur_ip + 2 + ai];
								if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
									const int slot = w & GDScriptFunction::ADDR_MASK;
									if (slot >= 0 && body.fn->_stack_size > slot) {
										int stype = 0;
										const MIR_reg_t sreg = promo_reg_for(slot, stype);
										if (sreg) {
											emit_promo_store(slot, sreg, stype, ensure_stack());
										}
									}
								}
							}
						}
					}
					promo_sync_typed_call_args(opcode, cur_ip, incr);
					emit_ctx_stores(desc.target, desc.target_entry, desc.block_reg);
					emit_native_prep(desc.target, desc.target_entry, desc.block_reg, callsite_args_id, cur_ip, fail_for(cur_ip), desc.argc);
					if (desc.per_invocation) {
						emit_depth_delta(1);
					}
					const MIR_label_t call_fail_label = desc.per_invocation ? MIR_new_label(ctx) : fail_for(cur_ip);
					append_insn(MIR_new_call_insn(ctx, size_t(4), MIR_new_ref_op(ctx, build->callee_proto_item), MIR_new_ref_op(ctx, desc.import_item), MIR_new_reg_op(ctx, build->res_reg), MIR_new_reg_op(ctx, desc.block_reg)));
					emit_beq_imm(resume_label, 1, build->res_reg);
					emit_native_finish(desc.target, desc.block_reg, desc.dst_word, cur_ip, call_fail_label, after_label, desc.per_invocation, desc.result_type);
					promo_reload_typed_word(desc.dst_word);
					append_insn(resume_label);
					const int32_t resume_vals[3] = { -1, int32_t(desc.dst_word), int32_t(callsite_args_id) };
					const int resume_args_id = append_custom_args(body.tier_data, resume_vals, 3);
					emit_dispatch_block(body.ctx_reg, JIT_KIND_INLINE_DEOPT_RESUME, resume_args_id, cur_ip, target_imm, desc.block_reg);
					emit_bf(call_fail_label);
					promo_reload_typed_word(desc.dst_word);
					if (desc.per_invocation) {
						emit_depth_delta(-1);
					}
					emit_jmp(after_label);
					if (desc.per_invocation) {
						append_insn(call_fail_label);
						emit_depth_delta(-1);
						emit_jmp(fail_for(cur_ip));
					}
					append_insn(normal_label);
					// Guard-fail path skips the outlined block entirely: any
					// stack/flag loads emitted inside it did not execute.
					body.stack_ready = false;
					body.flag_ready = false;
				}
			}
			if (opcode == GDScriptFunction::OPCODE_OPERATOR && fast_probe().ok) {
				const int bit_op = bcode[cur_ip + 4];
				const bool is_shift_op = bit_op == Variant::OP_SHIFT_LEFT || bit_op == Variant::OP_SHIFT_RIGHT;
				const bool is_bit_op = bit_op == Variant::OP_BIT_AND || bit_op == Variant::OP_BIT_OR || bit_op == Variant::OP_BIT_XOR || is_shift_op;
				if (is_bit_op) {
					const FastProbe &probe = fast_probe();
					const int64_t variant_size = int64_t(sizeof(Variant));
					const int ba_word = bcode[cur_ip + 1];
					const int bb_word = bcode[cur_ip + 2];
					const int bd_word = bcode[cur_ip + 3];
					const int ba_slot = ba_word & GDScriptFunction::ADDR_MASK;
					const int bb_slot = bb_word & GDScriptFunction::ADDR_MASK;
					const int bd_slot = bd_word & GDScriptFunction::ADDR_MASK;
					const bool ba_const = addr_type_of(ba_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
					const bool bb_const = addr_type_of(bb_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
					bool bshape_ok = addr_type_of(bd_word) == GDScriptFunction::ADDR_TYPE_STACK && bd_slot >= 0 && body.fn->_stack_size > bd_slot;
					if (bshape_ok) {
						bshape_ok = ba_const ? (body.fn->_constants_ptr && ba_slot >= 0 && body.fn->_constant_count > ba_slot && body.fn->_constants_ptr[ba_slot].get_type() == Variant::INT)
											 : (addr_type_of(ba_word) == GDScriptFunction::ADDR_TYPE_STACK && ba_slot >= 0 && body.fn->_stack_size > ba_slot);
					}
					if (bshape_ok) {
						bshape_ok = bb_const ? (body.fn->_constants_ptr && bb_slot >= 0 && body.fn->_constant_count > bb_slot && body.fn->_constants_ptr[bb_slot].get_type() == Variant::INT)
											 : (addr_type_of(bb_word) == GDScriptFunction::ADDR_TYPE_STACK && bb_slot >= 0 && body.fn->_stack_size > bb_slot);
					}
					int bta = 0, btb = 0, btd = 0;
					const MIR_reg_t bpreg_a = (!ba_const && bshape_ok) ? promo_reg_for(ba_slot, bta) : MIR_reg_t(0);
					const MIR_reg_t bpreg_b = (!bb_const && bshape_ok) ? promo_reg_for(bb_slot, btb) : MIR_reg_t(0);
					const MIR_reg_t bpreg_d = bshape_ok ? promo_reg_for(bd_slot, btd) : MIR_reg_t(0);
					if ((bpreg_a && bta != 1) || (bpreg_b && btb != 1) || (bpreg_d && btd != 1)) {
						bshape_ok = false;
					}
					if (bshape_ok) {
						const MIR_label_t helper_label = MIR_new_label(ctx);
						const MIR_label_t after_label = MIR_new_label(ctx);
						const MIR_reg_t bstack = ensure_stack();
						const auto emit_load_int_word = [&](int p_word, bool p_const, int p_slot, MIR_reg_t p_preg, MIR_reg_t p_dst) {
							if (p_const) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_int_op(ctx, int64_t(body.fn->_constants_ptr[p_slot]))));
							} else if (p_preg) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, p_preg)));
							} else {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(p_slot) * variant_size + int64_t(probe.type_off), bstack, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(p_slot) * variant_size + int64_t(probe.int_data_off), bstack, 0, MIR_scale_t(1))));
							}
							(void)p_word;
						};
						emit_load_int_word(ba_word, ba_const, ba_slot, bpreg_a, build->ia_reg);
						emit_load_int_word(bb_word, bb_const, bb_slot, bpreg_b, build->ib_reg);
						if (is_shift_op) {
							// Match DEBUG evaluator error path and avoid C++ UB:
							// negative operands or shift counts >= 64 go to dispatch.
							append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 0)));
							append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
							append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 64)));
						}
						const MIR_insn_code_t bit_code = bit_op == Variant::OP_BIT_AND ? MIR_AND : bit_op == Variant::OP_BIT_OR ? MIR_OR
								: bit_op == Variant::OP_BIT_XOR																	? MIR_XOR
								: bit_op == Variant::OP_SHIFT_LEFT																? MIR_LSH
																																: MIR_RSH;
						append_insn(MIR_new_insn(ctx, bit_code, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
						if (bpreg_d) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, bpreg_d), MIR_new_reg_op(ctx, build->ia_reg)));
						} else {
							if (!promo_slot_safe_at(cur_ip, bd_slot)) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(bd_slot) * variant_size + int64_t(probe.type_off), bstack, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 1)));
								append_insn(MIR_new_insn(ctx, MIR_LSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(jit_trivial_tag_mask()))));
								append_insn(MIR_new_insn(ctx, MIR_AND, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t1_reg)));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
							}
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(bd_slot) * variant_size + int64_t(probe.type_off), bstack, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(bd_slot) * variant_size + int64_t(probe.int_data_off), bstack, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
						}
						emit_jmp(after_label);
						append_insn(helper_label);
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_sync_loop(*body.promo->active_loop, true);
						}
						promo_sync_typed();
						const int bitargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
						emit_dispatch_imm(body.ctx_reg, opcode, bitargs_id, cur_ip, 0, 0);
						emit_beq_imm(body.err3_label, 3, build->res_reg);
						emit_bf(fail_for(cur_ip));
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_reload_loop(*body.promo->active_loop);
						}
						promo_reload_typed();
						append_insn(after_label);
						continue;
					}
				}
			}
			if (opcode == GDScriptFunction::OPCODE_OPERATOR && fast_probe().ok) {
				const int op_word = bcode[cur_ip + 4];
				const bool is_negate = op_word == Variant::OP_NEGATE;
				const bool is_compare = op_word == Variant::OP_EQUAL || op_word == Variant::OP_NOT_EQUAL || op_word == Variant::OP_LESS || op_word == Variant::OP_LESS_EQUAL || op_word == Variant::OP_GREATER || op_word == Variant::OP_GREATER_EQUAL;
				if (is_negate || is_compare || op_word == Variant::OP_ADD || op_word == Variant::OP_SUBTRACT || op_word == Variant::OP_MULTIPLY || op_word == Variant::OP_DIVIDE || op_word == Variant::OP_MODULE) {
					const int a_word = bcode[cur_ip + 1];
					const int b_word = bcode[cur_ip + 2];
					const int dst_word = bcode[cur_ip + 3];
					const int a_slot = a_word & GDScriptFunction::ADDR_MASK;
					const int b_slot = b_word & GDScriptFunction::ADDR_MASK;
					const int dst_slot = dst_word & GDScriptFunction::ADDR_MASK;
					const bool a_is_const_op = addr_type_of(a_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
					const bool b_is_const_op = addr_type_of(b_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
					const auto src_ok_op = [&](int p_word, bool p_is_const, int p_idx) {
						if (p_is_const) {
							return body.fn->_constants_ptr && p_idx >= 0 && body.fn->_constant_count > p_idx && body.fn->_constants_ptr[p_idx].get_type() == Variant::INT;
						}
						return addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK && p_idx >= 0 && body.fn->_stack_size > p_idx;
					};
					const auto src_ok_num = [&](int p_word, bool p_is_const, int p_idx) {
						if (p_is_const) {
							return body.fn->_constants_ptr && p_idx >= 0 && body.fn->_constant_count > p_idx && (body.fn->_constants_ptr[p_idx].get_type() == Variant::INT || body.fn->_constants_ptr[p_idx].get_type() == Variant::FLOAT);
						}
						return addr_type_of(p_word) == GDScriptFunction::ADDR_TYPE_STACK && p_idx >= 0 && body.fn->_stack_size > p_idx;
					};
					const Variant::Type a_const_type = a_is_const_op && body.fn->_constants_ptr && a_slot >= 0 && body.fn->_constant_count > a_slot ? body.fn->_constants_ptr[a_slot].get_type() : Variant::NIL;
					const Variant::Type b_const_type = b_is_const_op && body.fn->_constants_ptr && b_slot >= 0 && body.fn->_constant_count > b_slot ? body.fn->_constants_ptr[b_slot].get_type() : Variant::NIL;
					const bool is_arith_op = op_word == Variant::OP_ADD || op_word == Variant::OP_SUBTRACT || op_word == Variant::OP_MULTIPLY || op_word == Variant::OP_DIVIDE || op_word == Variant::OP_MODULE;
					const bool op_struct_operand = body.typed_active && ((!a_is_const_op && body.typed_slots.has(a_slot)) || (!b_is_const_op && body.typed_slots.has(b_slot)) || body.typed_slots.has(dst_slot));
					const bool slots_ok = !op_struct_operand && addr_type_of(dst_word) == GDScriptFunction::ADDR_TYPE_STACK && dst_slot >= 0 && body.fn->_stack_size > dst_slot && (is_negate ? src_ok_op(a_word, a_is_const_op, a_slot) : is_compare ? (src_ok_op(a_word, a_is_const_op, a_slot) && src_ok_op(b_word, b_is_const_op, b_slot))
																																																   : is_arith_op									  ? (src_ok_num(a_word, a_is_const_op, a_slot) && src_ok_num(b_word, b_is_const_op, b_slot) && !(op_word == Variant::OP_MODULE && (a_const_type == Variant::FLOAT || b_const_type == Variant::FLOAT)))
																																																													  : false);
					if (slots_ok) {
						const FastProbe &probe = fast_probe();
						const int64_t variant_size = int64_t(sizeof(Variant));
						const MIR_label_t helper_label = MIR_new_label(ctx);
						const MIR_label_t after_label = MIR_new_label(ctx);
						const MIR_reg_t stack_reg5 = ensure_stack();
						const MIR_label_t fb_miss_label = MIR_new_label(ctx);
						bool fb_miss_needed = false;
						const int fb_dom = feedback_dominant(body.entry, cur_ip);
						int ptype_a = 0;
						int ptype_b = 0;
						int ptype_dst = 0;
						bool const_base_loaded_op = false;
						const bool promo_touch = body.promo && body.promo->active && body.promo->active_loop && ((!a_is_const_op && promo_reg_for(a_slot, ptype_a)) || promo_reg_for(dst_slot, ptype_dst) || (!is_negate && !b_is_const_op && promo_reg_for(b_slot, ptype_b)));
						(void)ptype_a;
						(void)ptype_b;
						(void)ptype_dst;
						const bool dst_promoted = ptype_dst != 0;
						int typed_spec_a = 0;
						int typed_spec_b = 0;
						int typed_spec_ret = 0;
						int typed_spec_dst_type = 0;
						MIR_reg_t typed_spec_dst_reg = 0;
						bool typed_spec_ok = false;
						if (!body.unbox_active && is_arith_op && op_word != Variant::OP_DIVIDE && op_word != Variant::OP_MODULE && body.promo && body.promo->active && body.promo->active_loop) {
							typed_spec_a = a_is_const_op ? (a_const_type == Variant::INT ? 1 : a_const_type == Variant::FLOAT ? 2
																															  : 0)
														 : promo_slot_type_at(cur_ip, a_slot);
							typed_spec_b = b_is_const_op ? (b_const_type == Variant::INT ? 1 : b_const_type == Variant::FLOAT ? 2
																															  : 0)
														 : promo_slot_type_at(cur_ip, b_slot);
							if ((typed_spec_a == 1 || typed_spec_a == 2) && (typed_spec_b == 1 || typed_spec_b == 2)) {
								typed_spec_ret = typed_spec_a == 1 && typed_spec_b == 1 ? 1 : 2;
								typed_spec_dst_reg = promo_reg_for(dst_slot, typed_spec_dst_type);
								const auto typed_src_ok = [&](bool p_const, int p_slot, int p_type) {
									if (p_const) {
										return true;
									}
									int pt = 0;
									const MIR_reg_t pr = promo_reg_for(p_slot, pt);
									return !pr || pt == p_type;
								};
								typed_spec_ok = (!typed_spec_dst_reg || typed_spec_dst_type == typed_spec_ret) && typed_src_ok(a_is_const_op, a_slot, typed_spec_a) && typed_src_ok(b_is_const_op, b_slot, typed_spec_b);
							}
						}
						{
							const MIR_reg_t preg_a2 = a_is_const_op ? MIR_reg_t(0) : promo_reg_for(a_slot, ptype_a);
							const MIR_reg_t preg_b2 = (!is_negate && !b_is_const_op) ? promo_reg_for(b_slot, ptype_b) : MIR_reg_t(0);
							const MIR_reg_t preg_dst2 = promo_reg_for(dst_slot, ptype_dst);
							if (preg_a2 && preg_b2 && preg_dst2 && ptype_a == ptype_b && ptype_b == ptype_dst && is_arith_op && !(op_word == Variant::OP_MODULE && ptype_a == 2)) {
								if (ptype_a == 1) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, preg_a2)));
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, preg_b2)));
									if (op_word == Variant::OP_DIVIDE || op_word == Variant::OP_MODULE) {
										const MIR_label_t div_ok_label = MIR_new_label(ctx);
										append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, div_ok_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(INT64_MIN))));
										append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, -1)));
										append_insn(div_ok_label);
										append_insn(MIR_new_insn(ctx, op_word == Variant::OP_DIVIDE ? MIR_DIV : MIR_MOD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
									} else {
										const MIR_insn_code_t arith = op_word == Variant::OP_ADD ? MIR_ADDO : op_word == Variant::OP_SUBTRACT ? MIR_SUBO
																																			  : MIR_MULO;
										append_insn(MIR_new_insn(ctx, arith, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
										append_insn(MIR_new_insn(ctx, MIR_BO, MIR_new_label_op(ctx, helper_label)));
									}
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, preg_dst2), MIR_new_reg_op(ctx, build->ia_reg)));
								} else if (ptype_a == 2) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, preg_a2)));
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, preg_b2)));
									const MIR_insn_code_t arith = op_word == Variant::OP_ADD ? MIR_DADD : op_word == Variant::OP_SUBTRACT ? MIR_DSUB
											: op_word == Variant::OP_DIVIDE																  ? MIR_DDIV
																																		  : MIR_DMUL;
									append_insn(MIR_new_insn(ctx, arith, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, preg_dst2), MIR_new_reg_op(ctx, build->da_reg)));
								}
								emit_jmp(after_label);
							}
						}
						if (promo_touch && !typed_spec_ok) {
							promo_sync_loop(*body.promo->active_loop, true);
						}
						promo_sync_typed();
						const auto emit_dst_guard = [&](MIR_reg_t p_guard_reg) {
							if (promo_slot_safe_at(cur_ip, dst_slot)) {
								return;
							}
							const MIR_label_t dst_ok_label = MIR_new_label(ctx);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_guard_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, p_guard_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, p_guard_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, p_guard_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, p_guard_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
							emit_jmp(helper_label);
							append_insn(dst_ok_label);
						};
						if (typed_spec_ok) {
							{
								const int typed_a = typed_spec_a;
								const int typed_b = typed_spec_b;
								const int typed_ret = typed_spec_ret;
								const MIR_reg_t typed_dst_reg = typed_spec_dst_reg;
								{
									const auto typed_load_int = [&](bool p_const, int p_slot, MIR_reg_t p_dst) {
										if (p_const) {
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(p_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
										} else {
											int pt = 0;
											const MIR_reg_t pr = promo_reg_for(p_slot, pt);
											if (pr) {
												append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, pr)));
											} else {
												append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_dst), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(p_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1))));
											}
										}
									};
									const auto typed_load_double = [&](bool p_const, int p_slot, int p_type, MIR_reg_t p_dst) {
										if (p_type == 1) {
											typed_load_int(p_const, p_slot, build->ia_reg);
											append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, build->ia_reg)));
										} else if (p_const) {
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
											append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_mem_op(ctx, MIR_T_D, int64_t(p_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
										} else {
											int pt = 0;
											const MIR_reg_t pr = promo_reg_for(p_slot, pt);
											if (pr) {
												append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_reg_op(ctx, pr)));
											} else {
												append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dst), MIR_new_mem_op(ctx, MIR_T_D, int64_t(p_slot) * variant_size + int64_t(probe.float_data_off), stack_reg5, 0, MIR_scale_t(1))));
											}
										}
									};
									if (typed_ret == 1) {
										typed_load_int(a_is_const_op, a_slot, build->ia_reg);
										typed_load_int(b_is_const_op, b_slot, build->ib_reg);
										const MIR_insn_code_t typed_op = op_word == Variant::OP_ADD ? MIR_ADDO : op_word == Variant::OP_SUBTRACT ? MIR_SUBO
																																				 : MIR_MULO;
										append_insn(MIR_new_insn(ctx, typed_op, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
										append_insn(MIR_new_insn(ctx, MIR_BO, MIR_new_label_op(ctx, helper_label)));
										if (typed_dst_reg) {
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, typed_dst_reg), MIR_new_reg_op(ctx, build->ia_reg)));
										} else {
											emit_dst_guard(build->tag_reg);
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dst_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
										}
									} else {
										typed_load_double(a_is_const_op, a_slot, typed_a, build->da_reg);
										typed_load_double(b_is_const_op, b_slot, typed_b, build->db_reg);
										const MIR_insn_code_t typed_op = op_word == Variant::OP_ADD ? MIR_DADD : op_word == Variant::OP_SUBTRACT ? MIR_DSUB
																																				 : MIR_DMUL;
										append_insn(MIR_new_insn(ctx, typed_op, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
										if (typed_dst_reg) {
											append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, typed_dst_reg), MIR_new_reg_op(ctx, build->da_reg)));
										} else {
											emit_dst_guard(build->tag_reg);
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
											append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(dst_slot) * variant_size + int64_t(probe.float_data_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
										}
									}
									emit_jmp(after_label);
								}
							}
						}
						if (!dst_promoted) {
							if ((op_word == Variant::OP_ADD || op_word == Variant::OP_SUBTRACT || op_word == Variant::OP_MULTIPLY || op_word == Variant::OP_DIVIDE) && (fb_dom == int(Variant::VECTOR2) || fb_dom == int(Variant::VECTOR3))) {
								fb_miss_needed = true;
								const Variant::Type spec_type = Variant::Type(fb_dom);
								const bool a_scalar = a_is_const_op && a_const_type == Variant::FLOAT;
								const bool b_scalar = b_is_const_op && b_const_type == Variant::FLOAT;
								if (!a_scalar) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fb_miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(spec_type))));
								}
								if (!b_scalar) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fb_miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(spec_type))));
								}
								{
									const MIR_label_t dst_ok_label = MIR_new_label(ctx);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
									emit_jmp(fb_miss_label);
									append_insn(dst_ok_label);
								}
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(spec_type))));
								if (a_is_const_op || b_is_const_op) {
									if (!const_base_loaded_op) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded_op = true;
									}
								}
								const MIR_insn_code_t darith = op_word == Variant::OP_ADD ? MIR_DADD : op_word == Variant::OP_SUBTRACT ? MIR_DSUB
										: op_word == Variant::OP_MULTIPLY															   ? MIR_DMUL
																																	   : MIR_DDIV;
								const int ncomp = spec_type == Variant::VECTOR2 ? 2 : 3;
								if (b_scalar) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								}
								for (int ci2 = 0; ncomp > ci2; ci2++) {
									const int64_t coff = int64_t(probe.int_data_off) + int64_t(ci2) * 8;
									if (a_scalar) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
									} else if (a_is_const_op) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + coff, build->t0_reg, 0, MIR_scale_t(1))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + coff, stack_reg5, 0, MIR_scale_t(1))));
									}
									if (b_scalar) {
									} else if (b_is_const_op) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + coff, build->t0_reg, 0, MIR_scale_t(1))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + coff, stack_reg5, 0, MIR_scale_t(1))));
									}
									append_insn(MIR_new_insn(ctx, darith, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(dst_slot) * variant_size + coff, stack_reg5, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
								}
								emit_jmp(after_label);
							} else if ((op_word == Variant::OP_ADD || op_word == Variant::OP_MODULE) && fb_dom == int(Variant::STRING)) {
								fb_miss_needed = true;
								if (op_word == Variant::OP_MODULE) {
									if (!a_is_const_op) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fb_miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::STRING))));
									}
									emit_ptr_compute(dst_word, build->ia_reg, helper_label);
									emit_ptr_compute(a_word, build->ib_reg, helper_label);
									emit_ptr_compute(b_word, build->t1_reg, helper_label);
									append_insn(MIR_new_call_insn(ctx, size_t(6), MIR_new_ref_op(ctx, build->tri_proto_item), MIR_new_ref_op(ctx, build->string_format_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->t1_reg)));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, fb_miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
									emit_jmp(after_label);
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fb_miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::STRING))));
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fb_miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::STRING))));
									emit_ptr_compute(dst_word, build->ia_reg, helper_label);
									emit_ptr_compute(a_word, build->ib_reg, helper_label);
									emit_ptr_compute(b_word, build->t1_reg, helper_label);
									emit_string_add_call(build->ia_reg, build->ib_reg, build->t1_reg);
									append_insn(MIR_new_insn(ctx, MIR_BF, MIR_new_label_op(ctx, fb_miss_label), MIR_new_reg_op(ctx, build->tag_reg)));
									emit_jmp(after_label);
								}
							} else if (is_negate) {
								if (!a_is_const_op) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
									const_base_loaded_op = true;
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								}
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(INT64_MIN))));
								append_insn(MIR_new_insn(ctx, MIR_NEG, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg)));
								emit_dst_guard(build->tag_reg);
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dst_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
							} else if (is_compare) {
								const MIR_insn_code_t icmp = op_word == Variant::OP_LESS ? MIR_LT : op_word == Variant::OP_LESS_EQUAL ? MIR_LE
										: op_word == Variant::OP_GREATER															  ? MIR_GT
										: op_word == Variant::OP_GREATER_EQUAL														  ? MIR_GE
										: op_word == Variant::OP_EQUAL																  ? MIR_EQ
																																	  : MIR_NE;
								if (!a_is_const_op) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								}
								if (!b_is_const_op) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								}
								if (a_is_const_op || b_is_const_op) {
									if (!const_base_loaded_op) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded_op = true;
									}
								}
								if (a_is_const_op) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1))));
								}
								if (b_is_const_op) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1))));
								}
								append_insn(MIR_new_insn(ctx, icmp, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
								emit_dst_guard(build->t0_reg);
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->tag_reg)));
							} else {
								const bool a_const_int = a_const_type == Variant::INT;
								const bool b_const_int = b_const_type == Variant::INT;
								const bool a_const_float = a_const_type == Variant::FLOAT;
								const bool b_const_float = b_const_type == Variant::FLOAT;
								const MIR_label_t int_label = MIR_new_label(ctx);
								const auto emit_load_const_base = [&]() {
									if (!const_base_loaded_op) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
										const_base_loaded_op = true;
									}
								};
								const auto emit_int_arith = [&]() {
									if (!a_is_const_op) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									}
									if (!b_is_const_op) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									}
									if (a_const_int) {
										emit_load_const_base();
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1))));
									}
									if (b_const_int) {
										emit_load_const_base();
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1))));
									}
									if (op_word == Variant::OP_DIVIDE || op_word == Variant::OP_MODULE) {
										const MIR_label_t div_ok_label = MIR_new_label(ctx);
										append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, div_ok_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(INT64_MIN))));
										append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, -1)));
										append_insn(div_ok_label);
										append_insn(MIR_new_insn(ctx, op_word == Variant::OP_DIVIDE ? MIR_DIV : MIR_MOD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
									} else {
										const MIR_insn_code_t arith = op_word == Variant::OP_ADD ? MIR_ADDO : op_word == Variant::OP_SUBTRACT ? MIR_SUBO
																																			  : MIR_MULO;
										append_insn(MIR_new_insn(ctx, arith, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
										append_insn(MIR_new_insn(ctx, MIR_BO, MIR_new_label_op(ctx, helper_label)));
									}
									emit_dst_guard(build->tag_reg);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dst_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
								};
								const auto emit_float_arith = [&]() {
									if (op_word == Variant::OP_MODULE) {
										emit_jmp(helper_label);
										return;
									}
									if (!a_is_const_op) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									}
									if (!b_is_const_op) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									}
									if (a_const_float) {
										emit_load_const_base();
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), stack_reg5, 0, MIR_scale_t(1))));
									}
									if (b_const_float) {
										emit_load_const_base();
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), stack_reg5, 0, MIR_scale_t(1))));
									}
									const MIR_insn_code_t arith = op_word == Variant::OP_ADD ? MIR_DADD : op_word == Variant::OP_SUBTRACT ? MIR_DSUB
											: op_word == Variant::OP_DIVIDE																  ? MIR_DDIV
																																		  : MIR_DMUL;
									append_insn(MIR_new_insn(ctx, arith, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
									emit_dst_guard(build->tag_reg);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(dst_slot) * variant_size + int64_t(probe.float_data_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
								};
								const auto emit_mixed_pair = [&](bool p_a_int, bool p_b_int) {
									if (op_word == Variant::OP_MODULE) {
										emit_jmp(helper_label);
										return;
									}
									if (a_is_const_op || b_is_const_op) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
									}
									if (a_is_const_op) {
										if (p_a_int) {
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
											append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->ia_reg)));
										} else {
											append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
										}
									} else if (p_a_int) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(a_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->ia_reg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(a_slot) * variant_size + int64_t(probe.float_data_off), stack_reg5, 0, MIR_scale_t(1))));
									}
									if (b_is_const_op) {
										if (p_b_int) {
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
											append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, build->ib_reg)));
										} else {
											append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
										}
									} else if (p_b_int) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(b_slot) * variant_size + int64_t(probe.int_data_off), stack_reg5, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->db_reg), MIR_new_reg_op(ctx, build->ib_reg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_slot) * variant_size + int64_t(probe.float_data_off), stack_reg5, 0, MIR_scale_t(1))));
									}
									const MIR_insn_code_t arith = op_word == Variant::OP_ADD ? MIR_DADD : op_word == Variant::OP_SUBTRACT ? MIR_DSUB
											: op_word == Variant::OP_DIVIDE																  ? MIR_DDIV
																																		  : MIR_DMUL;
									append_insn(MIR_new_insn(ctx, arith, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->db_reg)));
									emit_dst_guard(build->tag_reg);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dst_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(dst_slot) * variant_size + int64_t(probe.float_data_off), stack_reg5, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
								};
								if (a_is_const_op && b_is_const_op) {
									if (a_const_type == b_const_type && (a_const_type == Variant::INT || a_const_type == Variant::FLOAT)) {
										if (a_const_type == Variant::INT) {
											emit_int_arith();
										} else {
											emit_float_arith();
										}
									} else if ((a_const_type == Variant::INT || a_const_type == Variant::FLOAT) && (b_const_type == Variant::INT || b_const_type == Variant::FLOAT)) {
										emit_mixed_pair(a_const_type == Variant::INT, b_const_type == Variant::INT);
									} else {
										emit_jmp(helper_label);
									}
								} else if (a_const_int || b_const_int) {
									const int other_slot = a_const_int ? b_slot : a_slot;
									const MIR_label_t int_fast_label = MIR_new_label(ctx);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(other_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, int_fast_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									emit_mixed_pair(a_const_int, b_const_int);
									emit_jmp(after_label);
									append_insn(int_fast_label);
									emit_int_arith();
								} else if (a_const_float || b_const_float) {
									const int other_slot = a_const_float ? b_slot : a_slot;
									const MIR_label_t float_fast_label = MIR_new_label(ctx);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(other_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, float_fast_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									emit_mixed_pair(!a_const_float, a_const_float);
									emit_jmp(after_label);
									append_insn(float_fast_label);
									emit_float_arith();
								} else {
									const MIR_label_t a_int_label = MIR_new_label(ctx);
									const MIR_label_t a_float_b_int_label = MIR_new_label(ctx);
									const MIR_label_t both_int_label = MIR_new_label(ctx);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(a_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, a_int_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, a_float_b_int_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									emit_float_arith();
									emit_jmp(after_label);
									append_insn(a_int_label);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_slot) * variant_size + int64_t(probe.type_off), stack_reg5, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, both_int_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									emit_mixed_pair(true, false);
									emit_jmp(after_label);
									append_insn(a_float_b_int_label);
									emit_mixed_pair(false, true);
									emit_jmp(after_label);
									append_insn(both_int_label);
									emit_int_arith();
								}
							}
							emit_jmp(after_label);
						} else {
							emit_jmp(helper_label);
						}
						if (fb_miss_needed) {
							append_insn(fb_miss_label);
							emit_feedback_miss(cur_ip);
							emit_jmp(helper_label);
						}
						append_insn(helper_label);
						if (!dst_promoted) {
							const MIR_label_t op_dispatch = MIR_new_label(ctx);
							emit_ptr_compute(dst_word, build->t1_reg, op_dispatch);
							emit_ptr_compute(a_word, build->ia_reg, op_dispatch);
							emit_ptr_compute(b_word, build->ib_reg, op_dispatch);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_kind_reg), MIR_new_int_op(ctx, int64_t(op_word))));
							append_insn(MIR_new_call_insn(ctx, size_t(7), MIR_new_ref_op(ctx, build->op_proto_item), MIR_new_ref_op(ctx, build->op_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->dict_kind_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, after_label), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
							append_insn(op_dispatch);
						}
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_sync_loop(*body.promo->active_loop, true);
						}
						const int oargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
						emit_dispatch_imm(body.ctx_reg, opcode, oargs_id, cur_ip, 0, 0);
						emit_beq_imm(body.err3_label, 3, build->res_reg);
						emit_bf(fail_for(cur_ip));
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_reload_loop(*body.promo->active_loop);
						}
						append_insn(after_label);
						continue;
					}
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_ARRAY || opcode == GDScriptFunction::OPCODE_ITERATE_ARRAY) && array_probe().ok && fast_probe().ok) {
				const int counter_word = bcode[cur_ip + 1];
				const int container_word = bcode[cur_ip + 2];
				const int iter_word = bcode[cur_ip + 3];
				const int counter_slot = counter_word & GDScriptFunction::ADDR_MASK;
				const int container_slot = container_word & GDScriptFunction::ADDR_MASK;
				const int iter_slot = iter_word & GDScriptFunction::ADDR_MASK;
				const bool slots_ok = addr_type_of(counter_word) == GDScriptFunction::ADDR_TYPE_STACK && counter_slot >= 0 && body.fn->_stack_size > counter_slot && addr_type_of(container_word) == GDScriptFunction::ADDR_TYPE_STACK && container_slot >= 0 && body.fn->_stack_size > container_slot && addr_type_of(iter_word) == GDScriptFunction::ADDR_TYPE_STACK && iter_slot >= 0 && body.fn->_stack_size > iter_slot;
				if (slots_ok) {
					const ArrayProbe &aprobe = array_probe();
					const FastProbe &probe = fast_probe();
					const int64_t variant_size = int64_t(sizeof(Variant));
					const MIR_label_t helper_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					const MIR_label_t end_label = get_label_for(body, bcode[cur_ip + 4]);
					const MIR_reg_t stack_reg6 = ensure_stack();
					const auto emit_elem_copy = [&](MIR_reg_t p_elem_reg) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), p_elem_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(iter_slot) * variant_size + int64_t(probe.type_off), stack_reg6, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->tag_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(probe.int_data_off), p_elem_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(iter_slot) * variant_size + int64_t(probe.int_data_off), stack_reg6, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(probe.int_data_off) + 8, p_elem_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(iter_slot) * variant_size + int64_t(probe.int_data_off) + 8, stack_reg6, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
					};
					const auto emit_elem_tag_branches = [&](MIR_reg_t p_elem_reg, MIR_label_t p_copy_label) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), p_elem_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, p_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, p_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, p_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, p_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
						emit_jmp(helper_label);
					};
					if (opcode == GDScriptFunction::OPCODE_ITERATE_BEGIN_ARRAY) {
						const MIR_label_t copy_label = MIR_new_label(ctx);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(container_slot) * variant_size + int64_t(probe.type_off), stack_reg6, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::ARRAY))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(counter_slot) * variant_size + int64_t(probe.type_off), stack_reg6, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(counter_slot) * variant_size + int64_t(probe.int_data_off), stack_reg6, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, 0)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, stack_reg6)));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(container_slot) * variant_size + int64_t(probe.int_data_off))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(aprobe.p_off), build->ia_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(aprobe.cow_off), build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, -int64_t(aprobe.size_back), build->ia_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, end_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
						emit_elem_tag_branches(build->ia_reg, copy_label);
						append_insn(copy_label);
						emit_elem_copy(build->ia_reg);
					} else {
						const MIR_label_t copy_label = MIR_new_label(ctx);
						const MIR_label_t done_label = MIR_new_label(ctx);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(counter_slot) * variant_size + int64_t(probe.type_off), stack_reg6, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(counter_slot) * variant_size + int64_t(probe.int_data_off), stack_reg6, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 1)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(container_slot) * variant_size + int64_t(probe.type_off), stack_reg6, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, helper_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::ARRAY))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, stack_reg6)));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, int64_t(container_slot) * variant_size + int64_t(probe.int_data_off))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(aprobe.p_off), build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(aprobe.cow_off), build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_mem_op(ctx, MIR_T_I32, -int64_t(aprobe.size_back), build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, done_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->ia_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MUL, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, variant_size)));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->t0_reg)));
						emit_elem_tag_branches(build->ib_reg, copy_label);
						append_insn(copy_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(counter_slot) * variant_size + int64_t(probe.type_off), stack_reg6, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(counter_slot) * variant_size + int64_t(probe.int_data_off), stack_reg6, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
						emit_elem_copy(build->ib_reg);
						emit_jmp(after_label);
						append_insn(done_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(counter_slot) * variant_size + int64_t(probe.type_off), stack_reg6, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(counter_slot) * variant_size + int64_t(probe.int_data_off), stack_reg6, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
						emit_jmp(end_label);
					}
					emit_jmp(after_label);
					append_insn(helper_label);
					const int aargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
					emit_dispatch_imm(body.ctx_reg, opcode, aargs_id, cur_ip, 0, 0);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_bf(fail_for(cur_ip));
					emit_beq_imm(end_label, 2, build->res_reg);
					append_insn(after_label);
					continue;
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_GET_NAMED || opcode == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED || opcode == GDScriptFunction::OPCODE_SET_NAMED || opcode == GDScriptFunction::OPCODE_SET_NAMED_VALIDATED) && fast_probe().ok && body.typed_active && body.promo) {
				const int mn_w0 = bcode[cur_ip + 1];
				const int mn_w1 = bcode[cur_ip + 2];
				const int mn_aux = bcode[cur_ip + 3];
				const bool mn_get = opcode == GDScriptFunction::OPCODE_GET_NAMED || opcode == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED;
				const bool mn_validated = opcode == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED || opcode == GDScriptFunction::OPCODE_SET_NAMED_VALIDATED;
				const int base_slot = addr_type_of(mn_w0) == GDScriptFunction::ADDR_TYPE_STACK ? (mn_w0 & GDScriptFunction::ADDR_MASK) : -1;
				int base_ty = 0;
				if (base_slot >= 0) {
					auto btit = body.typed_slots.find(base_slot);
					if (btit) {
						base_ty = btit->value;
					} else if (temp_struct_regs.has(base_slot)) {
						base_ty = temp_slot_type(base_slot);
					}
				}
				const bool base_is_struct = slot_type_is_struct(base_ty);
				const void *aux_ptr = nullptr;
				if (mn_validated) {
					if (mn_get) {
						if (body.fn->_getters_ptr && mn_aux >= 0 && body.fn->_getters_count > mn_aux) {
							aux_ptr = (const void *)body.fn->_getters_ptr[mn_aux];
						}
					} else if (body.fn->_setters_ptr && mn_aux >= 0 && body.fn->_setters_count > mn_aux) {
						aux_ptr = (const void *)body.fn->_setters_ptr[mn_aux];
					}
				} else if (body.fn->_global_names_ptr && mn_aux >= 0 && body.fn->_global_names_count > mn_aux) {
					aux_ptr = (const void *)&body.fn->_global_names_ptr[mn_aux];
				}
				const InlineMemberSpec *im = base_is_struct ? inline_member_spec_for(mn_get, mn_validated, aux_ptr) : nullptr;
				const bool direct_ok = base_is_struct && im && slot_type_from_variant(im->type) == base_ty;
				if (direct_ok) {
					const FastProbe &probe = fast_probe();
					const bool f32 = slot_type_component_f32(base_ty);
					const bool c_int = slot_type_component_int(base_ty);
					const auto struct_base_comp = [&](int p_comp) -> MIR_reg_t {
						if (auto *tv = temp_struct_regs.getptr(base_slot)) {
							if (p_comp >= 0 && p_comp < tv->size()) {
								return (*tv)[p_comp];
							}
						}
						return promo_vec_reg(base_slot, p_comp);
					};
					if (mn_get) {
						const int dst_at = addr_type_of(mn_w1);
						const int dst_slot = mn_w1 & GDScriptFunction::ADDR_MASK;
						if (dst_at == GDScriptFunction::ADDR_TYPE_STACK && is_temp_float_slot(dst_slot)) {
							const MIR_reg_t comp = struct_base_comp(im->comp);
							const MIR_reg_t vreg = new_temp_float_reg();
							if (c_int) {
								append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, vreg), MIR_new_reg_op(ctx, comp)));
							} else if (f32) {
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, comp)));
								append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, vreg), MIR_new_reg_op(ctx, build->fa_reg)));
							} else {
								append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, vreg), MIR_new_reg_op(ctx, comp)));
							}
							temp_float_regs[dst_slot] = vreg;
							continue;
						}
						if (dst_at == GDScriptFunction::ADDR_TYPE_STACK && is_temp_scalar_slot(dst_slot, 1)) {
							const MIR_reg_t comp = struct_base_comp(im->comp);
							const MIR_reg_t vreg = new_temp_int_reg();
							if (c_int) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, vreg), MIR_new_reg_op(ctx, comp)));
							} else if (f32) {
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, comp)));
								append_insn(MIR_new_insn(ctx, MIR_F2I, MIR_new_reg_op(ctx, vreg), MIR_new_reg_op(ctx, build->fa_reg)));
							} else {
								append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, comp)));
								append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, vreg), MIR_new_reg_op(ctx, build->da_reg)));
							}
							temp_int_regs[dst_slot] = vreg;
							continue;
						}
					}
					const int64_t vs = int64_t(sizeof(Variant));
					const MIR_label_t mn_fb = MIR_new_label(ctx);
					const MIR_label_t mn_after = MIR_new_label(ctx);
					const MIR_reg_t stack_reg = ensure_stack();
					bool emit_direct = true;
					if (mn_get) {
						const int dst_at = addr_type_of(mn_w1);
						const int dst_slot = mn_w1 & GDScriptFunction::ADDR_MASK;
						if (dst_at == GDScriptFunction::ADDR_TYPE_STACK) {
							int tmp_ty = 0;
							if (dst_slot < 0 || dst_slot >= body.fn->_stack_size || body.typed_slots.has(dst_slot) || promo_reg_for(dst_slot, tmp_ty)) {
								emit_direct = false;
							}
						} else if (dst_at != GDScriptFunction::ADDR_TYPE_MEMBER) {
							emit_direct = false;
						}
					} else {
						const int src_at = addr_type_of(mn_w1);
						const int src_slot = mn_w1 & GDScriptFunction::ADDR_MASK;
						if (src_at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
							if (!body.fn->_constants_ptr || src_slot < 0 || src_slot >= body.fn->_constant_count) {
								emit_direct = false;
							} else {
								const Variant::Type st = body.fn->_constants_ptr[src_slot].get_type();
								if (st != Variant::INT && st != Variant::FLOAT) {
									emit_direct = false;
								}
							}
						} else if (src_at == GDScriptFunction::ADDR_TYPE_STACK) {
							int tmp_ty = 0;
							if (src_slot < 0 || src_slot >= body.fn->_stack_size) {
								emit_direct = false;
							} else if (temp_float_regs.find(src_slot) || temp_int_regs.find(src_slot)) {
								// Virtual scalar source: no Variant materialization.
							} else if (promo_reg_for(src_slot, tmp_ty)) {
								if (tmp_ty != 1 && tmp_ty != 2) {
									emit_direct = false;
								}
							} else if (body.typed_slots.has(src_slot)) {
								emit_direct = false;
							}
						} else {
							emit_direct = false;
						}
					}
					bool keep_virtual = false;
					if (!mn_get && emit_direct) {
						const int src_at = addr_type_of(mn_w1);
						const int src_slot = mn_w1 & GDScriptFunction::ADDR_MASK;
						keep_virtual = src_at == GDScriptFunction::ADDR_TYPE_STACK && (temp_float_regs.has(src_slot) || temp_int_regs.has(src_slot));
					}
					if (!keep_virtual && has_virtual_temps()) {
						flush_temp_float_regs();
					}
					if (emit_direct) {
						if (mn_get) {
							emit_ptr_compute(mn_w1, build->ia_reg, mn_fb);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 1)));
							append_insn(MIR_new_insn(ctx, MIR_LSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, int64_t(jit_trivial_tag_mask()))));
							append_insn(MIR_new_insn(ctx, MIR_AND, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->walk_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, mn_fb), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
							const MIR_reg_t comp = struct_base_comp(im->comp);
							if (c_int) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, comp)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(probe.int_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->walk_reg)));
							} else {
								if (f32) {
									append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, comp)));
									append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->fa_reg)));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, comp)));
								}
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
								append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(probe.float_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
							}
						} else {
							const int src_at = addr_type_of(mn_w1);
							const int src_slot = mn_w1 & GDScriptFunction::ADDR_MASK;
							const MIR_reg_t comp = struct_base_comp(im->comp);
							if (c_int) {
								if (src_at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
									const Variant &cv = body.fn->_constants_ptr[src_slot];
									const double dv = cv.get_type() == Variant::FLOAT ? double(cv) : double(int64_t(cv));
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, int64_t(dv))));
								} else {
									auto vit = temp_float_regs.find(src_slot);
									auto iit = temp_int_regs.find(src_slot);
									int stype = 0;
									const MIR_reg_t sreg = promo_reg_for(src_slot, stype);
									if (iit) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, iit->value)));
									} else if (vit) {
										append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, vit->value)));
									} else if (sreg) {
										if (stype == 1) {
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, sreg)));
										} else {
											append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, sreg)));
										}
									} else if (mn_validated) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(src_slot) * vs + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
									} else {
										const MIR_label_t ii_label = MIR_new_label(ctx);
										const MIR_label_t id_label = MIR_new_label(ctx);
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(src_slot) * vs + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, ii_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, mn_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(src_slot) * vs + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->da_reg)));
										emit_jmp(id_label);
										append_insn(ii_label);
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(src_slot) * vs + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
										append_insn(id_label);
									}
								}
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, comp), MIR_new_reg_op(ctx, build->walk_reg)));
								append_insn(MIR_new_insn(ctx, MIR_EXT32, MIR_new_reg_op(ctx, comp), MIR_new_reg_op(ctx, comp)));
							} else {
								if (src_at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
									const Variant &cv = body.fn->_constants_ptr[src_slot];
									if (cv.get_type() == Variant::FLOAT) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_double_op(ctx, double(cv))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(int64_t(cv)))));
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->ia_reg)));
									}
								} else {
									auto vit = temp_float_regs.find(src_slot);
									auto iit = temp_int_regs.find(src_slot);
									int stype = 0;
									const MIR_reg_t sreg = promo_reg_for(src_slot, stype);
									if (vit) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, vit->value)));
									} else if (iit) {
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, iit->value)));
									} else if (sreg) {
										if (stype == 1) {
											append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, sreg)));
										} else {
											append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, sreg)));
										}
									} else if (mn_validated) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(src_slot) * vs + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
									} else {
										const MIR_label_t sf_label = MIR_new_label(ctx);
										const MIR_label_t si_label = MIR_new_label(ctx);
										const MIR_label_t sd_label = MIR_new_label(ctx);
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(src_slot) * vs + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, sf_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, si_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(src_slot) * vs + int64_t(probe.int_data_off), stack_reg, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->ia_reg)));
										emit_jmp(sd_label);
										append_insn(si_label);
										emit_jmp(mn_fb);
										append_insn(sf_label);
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(src_slot) * vs + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
										append_insn(sd_label);
									}
								}
								if (f32) {
									append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->da_reg)));
									append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, comp), MIR_new_reg_op(ctx, build->fa_reg)));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, comp), MIR_new_reg_op(ctx, build->da_reg)));
								}
							}
							promo_mark_dirty(body.promo, base_slot, im->comp);
						}
						emit_jmp(mn_after);
						append_insn(mn_fb);
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_sync_loop(*body.promo->active_loop, true);
						}
						promo_sync_typed();
						const int mn_args = append_args_for(body.tier_data, bcode, cur_ip, incr);
						emit_dispatch_imm(body.ctx_reg, opcode, mn_args, cur_ip, 0, 0);
						emit_beq_imm(body.err3_label, 3, build->res_reg);
						emit_bf(fail_for(cur_ip));
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_reload_loop(*body.promo->active_loop);
						}
						promo_reload_typed();
						append_insn(mn_after);
						continue;
					}
				}
				if (has_virtual_temps()) {
					flush_temp_float_regs();
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_GET_NAMED || opcode == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED || opcode == GDScriptFunction::OPCODE_SET_NAMED || opcode == GDScriptFunction::OPCODE_SET_NAMED_VALIDATED) && fast_probe().ok && !body.unbox_active) {
				const int mn_w0 = bcode[cur_ip + 1];
				const int mn_w1 = bcode[cur_ip + 2];
				const int mn_aux = bcode[cur_ip + 3];
				const bool mn_get = opcode == GDScriptFunction::OPCODE_GET_NAMED || opcode == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED;
				const bool mn_validated = opcode == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED || opcode == GDScriptFunction::OPCODE_SET_NAMED_VALIDATED;
				bool mn_ok = true;
				int64_t mn_aux_ptr = 0;
				if (mn_validated) {
					if (opcode == GDScriptFunction::OPCODE_GET_NAMED_VALIDATED) {
						if (!body.fn->_getters_ptr || mn_aux < 0 || body.fn->_getters_count <= mn_aux) {
							mn_ok = false;
						} else {
							mn_aux_ptr = int64_t(uintptr_t(body.fn->_getters_ptr[mn_aux]));
						}
					} else {
						if (!body.fn->_setters_ptr || mn_aux < 0 || body.fn->_setters_count <= mn_aux) {
							mn_ok = false;
						} else {
							mn_aux_ptr = int64_t(uintptr_t(body.fn->_setters_ptr[mn_aux]));
						}
					}
				} else {
					if (!body.fn->_global_names_ptr || mn_aux < 0 || body.fn->_global_names_count <= mn_aux) {
						mn_ok = false;
					} else {
						mn_aux_ptr = int64_t(uintptr_t(&body.fn->_global_names_ptr[mn_aux]));
					}
				}
				const auto mn_addr_ok = [&](int p_w, bool p_allow_const, bool p_allow_promo) {
					const int at = addr_type_of(p_w);
					const int idx = p_w & GDScriptFunction::ADDR_MASK;
					if (at == GDScriptFunction::ADDR_TYPE_STACK) {
						if (idx < 0 || body.fn->_stack_size <= idx) {
							return false;
						}
						if (body.typed_active && body.typed_slots.has(idx)) {
							return false;
						}
						int tmp = 0;
						if (promo_reg_for(idx, tmp) && !p_allow_promo) {
							return false;
						}
						return true;
					}
					if (at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
						return p_allow_const && body.fn->_constants_ptr && idx >= 0 && body.fn->_constant_count > idx;
					}
					if (at == GDScriptFunction::ADDR_TYPE_MEMBER) {
						return idx >= 0;
					}
					return false;
				};
				if (mn_ok) {
					if (mn_get) {
						mn_ok = mn_addr_ok(mn_w0, true, false) && mn_addr_ok(mn_w1, false, false);
					} else {
						mn_ok = mn_addr_ok(mn_w0, false, false) && mn_addr_ok(mn_w1, true, true);
					}
				}
				if (mn_ok) {
					const MIR_label_t mn_fb = MIR_new_label(ctx);
					const MIR_label_t mn_after = MIR_new_label(ctx);
					const MIR_reg_t mn_stack = ensure_stack();
					if (!mn_get && addr_type_of(mn_w1) == GDScriptFunction::ADDR_TYPE_STACK) {
						const int vslot = mn_w1 & GDScriptFunction::ADDR_MASK;
						int vtype = 0;
						const MIR_reg_t vreg = promo_reg_for(vslot, vtype);
						if (vreg) {
							emit_promo_store(vslot, vreg, vtype, mn_stack);
						}
					}
					if (mn_get) {
						emit_ptr_compute(mn_w0, build->ib_reg, mn_fb);
						emit_ptr_compute(mn_w1, build->ia_reg, mn_fb);
					} else {
						emit_ptr_compute(mn_w0, build->ia_reg, mn_fb);
						emit_ptr_compute(mn_w1, build->ib_reg, mn_fb);
					}
					const InlineMemberSpec *im = nullptr;
					if (mn_validated) {
						im = mn_get ? find_inline_member_getter(body.fn->_getters_ptr[mn_aux]) : find_inline_member_setter(body.fn->_setters_ptr[mn_aux]);
					} else if (body.fn->_global_names_ptr) {
						im = find_inline_member_by_name(body.fn->_global_names_ptr[mn_aux]);
					}
					if (im && im->type != Variant::VECTOR2 && im->type != Variant::VECTOR3 && im->type != Variant::VECTOR4 && im->type != Variant::COLOR) {
						im = nullptr;
					}
					if (im) {
						const FastProbe &mprobe = fast_probe();
						const bool mf32 = im->type == Variant::COLOR || sizeof(real_t) == 4;
						const int64_t mcsize = mf32 ? 4 : 8;
						const int64_t mcoff = int64_t(mprobe.int_data_off) + int64_t(im->comp) * mcsize;
						if (!mn_validated) {
							const MIR_label_t mt_ok = MIR_new_label(ctx);
							if (mn_get) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(mprobe.type_off), build->ib_reg, 0, MIR_scale_t(1))));
							} else {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(mprobe.type_off), build->ia_reg, 0, MIR_scale_t(1))));
							}
							if (im->type == Variant::COLOR) {
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, mt_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::COLOR))));
							} else {
								if (im->comp < 2) {
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, mt_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR2))));
								}
								if (im->comp < 3) {
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, mt_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR3))));
								}
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, mt_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR4))));
							}
							emit_jmp(mn_fb);
							append_insn(mt_ok);
							if (!mn_get) {
								const MIR_label_t mv_ok = MIR_new_label(ctx);
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(mprobe.type_off), build->ib_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, mv_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
								emit_jmp(mn_fb);
								append_insn(mv_ok);
							}
						}
						if (mn_get) {
							const MIR_label_t md_ok = MIR_new_label(ctx);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(mprobe.type_off), build->ia_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, md_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, md_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, md_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, md_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
							emit_jmp(mn_fb);
							append_insn(md_ok);
							if (mf32) {
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_mem_op(ctx, MIR_T_F, mcoff, build->ib_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->fa_reg)));
							} else {
								append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, mcoff, build->ib_reg, 0, MIR_scale_t(1))));
							}
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(mprobe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(mprobe.float_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(mprobe.float_data_off), build->ib_reg, 0, MIR_scale_t(1))));
							if (mf32) {
								append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->da_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_mem_op(ctx, MIR_T_F, mcoff, build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->fa_reg)));
							} else {
								append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, mcoff, build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->da_reg)));
							}
						}
					} else {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, mn_aux_ptr)));
						MIR_item_t mn_import = nullptr;
						if (mn_get) {
							mn_import = mn_validated ? build->named_get_validated_import_item : build->named_get_import_item;
						} else {
							mn_import = mn_validated ? build->named_set_validated_import_item : build->named_set_import_item;
						}
						if (!mn_validated) {
							build->prop_cache_used = true;
							append_insn(MIR_new_call_insn(ctx, size_t(8), MIR_new_ref_op(ctx, build->named_proto_item), MIR_new_ref_op(ctx, mn_import), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, body.ctx_reg), MIR_new_int_op(ctx, int64_t(cur_ip))));
							if (!mn_get) {
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, body.err3_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 3)));
							}
						} else {
							append_insn(MIR_new_call_insn(ctx, size_t(6), MIR_new_ref_op(ctx, build->tri_proto_item), MIR_new_ref_op(ctx, mn_import), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->t0_reg)));
						}
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, mn_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
					}
					emit_jmp(mn_after);
					append_insn(mn_fb);
					if (body.promo && body.promo->active && body.promo->active_loop) {
						promo_sync_loop(*body.promo->active_loop, true);
					}
					promo_sync_typed();
					const int mn_args = append_args_for(body.tier_data, bcode, cur_ip, incr);
					emit_dispatch_imm(body.ctx_reg, opcode, mn_args, cur_ip, 0, 0);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_bf(fail_for(cur_ip));
					if (body.promo && body.promo->active && body.promo->active_loop) {
						promo_reload_loop(*body.promo->active_loop);
					}
					promo_reload_typed();
					append_insn(mn_after);
					continue;
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_GET_MEMBER || opcode == GDScriptFunction::OPCODE_SET_MEMBER) && fast_probe().ok && !body.unbox_active) {
				const int gm_w = bcode[cur_ip + 1];
				const int gm_name = bcode[cur_ip + 2];
				const bool gm_get = opcode == GDScriptFunction::OPCODE_GET_MEMBER;
				bool gm_ok = body.fn->_global_names_ptr && gm_name >= 0 && body.fn->_global_names_count > gm_name;
				const int gm_at = addr_type_of(gm_w);
				const int gm_slot = gm_w & GDScriptFunction::ADDR_MASK;
				if (gm_ok) {
					if (gm_at == GDScriptFunction::ADDR_TYPE_STACK) {
						if (gm_slot < 0 || body.fn->_stack_size <= gm_slot) {
							gm_ok = false;
						} else if (body.typed_active && body.typed_slots.has(gm_slot)) {
							gm_ok = false;
						} else {
							int tmp = 0;
							if (promo_reg_for(gm_slot, tmp) && gm_get) {
								gm_ok = false;
							}
						}
					} else if (gm_at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
						gm_ok = !gm_get && body.fn->_constants_ptr && gm_slot >= 0 && body.fn->_constant_count > gm_slot;
					} else if (gm_at == GDScriptFunction::ADDR_TYPE_MEMBER) {
						gm_ok = gm_slot >= 0;
					} else {
						gm_ok = false;
					}
				}
				if (gm_ok) {
					const MIR_label_t gm_fb = MIR_new_label(ctx);
					const MIR_label_t gm_after = MIR_new_label(ctx);
					const MIR_reg_t gm_stack = ensure_stack();
					if (!gm_get && gm_at == GDScriptFunction::ADDR_TYPE_STACK) {
						int vt = 0;
						const MIR_reg_t vr = promo_reg_for(gm_slot, vt);
						if (vr) {
							emit_promo_store(gm_slot, vr, vt, gm_stack);
						}
					}
					emit_ptr_compute(gm_w, build->ia_reg, gm_fb);
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(uintptr_t(&body.fn->_global_names_ptr[gm_name])))));
					append_insn(MIR_new_call_insn(ctx, size_t(6), MIR_new_ref_op(ctx, build->tri_proto_item), MIR_new_ref_op(ctx, gm_get ? build->get_member_import_item : build->set_member_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, body.ctx_reg), MIR_new_reg_op(ctx, build->t0_reg)));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, gm_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
					emit_jmp(gm_after);
					append_insn(gm_fb);
					if (body.promo && body.promo->active && body.promo->active_loop) {
						promo_sync_loop(*body.promo->active_loop, true);
					}
					promo_sync_typed();
					const int gm_args = append_args_for(body.tier_data, bcode, cur_ip, incr);
					emit_dispatch_imm(body.ctx_reg, opcode, gm_args, cur_ip, 0, 0);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_bf(fail_for(cur_ip));
					if (body.promo && body.promo->active && body.promo->active_loop) {
						promo_reload_loop(*body.promo->active_loop);
					}
					promo_reload_typed();
					append_insn(gm_after);
					continue;
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED || opcode == GDScriptFunction::OPCODE_SET_INDEXED_VALIDATED) && fast_probe().ok && body.typed_active && body.promo) {
				const int ix_base_word = bcode[cur_ip + 1];
				const int ix_index_word = bcode[cur_ip + 2];
				const int ix_other_word = bcode[cur_ip + 3];
				const bool ix_get = opcode == GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED;
				const int ix_base_slot = addr_type_of(ix_base_word) == GDScriptFunction::ADDR_TYPE_STACK ? (ix_base_word & GDScriptFunction::ADDR_MASK) : -1;
				int ix_base_ty = 0;
				if (ix_base_slot >= 0) {
					auto btit = body.typed_slots.find(ix_base_slot);
					if (btit) {
						ix_base_ty = btit->value;
					}
				}
				int ix_comp = -1;
				if (slot_type_is_struct(ix_base_ty)) {
					if (addr_type_of(ix_index_word) == GDScriptFunction::ADDR_TYPE_CONSTANT && body.fn->_constants_ptr) {
						const int ci = ix_index_word & GDScriptFunction::ADDR_MASK;
						if (ci >= 0 && ci < body.fn->_constant_count && body.fn->_constants_ptr[ci].get_type() == Variant::INT) {
							const int64_t idx = int64_t(body.fn->_constants_ptr[ci]);
							if (idx >= 0 && idx < slot_type_component_count(ix_base_ty)) {
								ix_comp = int(idx);
							}
						}
					}
				}
				if (ix_comp >= 0) {
					const bool ix_f32 = slot_type_component_f32(ix_base_ty);
					const bool ix_int = slot_type_component_int(ix_base_ty);
					const MIR_reg_t ix_comp_reg = promo_vec_reg(ix_base_slot, ix_comp);
					bool ix_handled = false;
					if (ix_get) {
						if (addr_type_of(ix_other_word) == GDScriptFunction::ADDR_TYPE_STACK) {
							const int dst_slot = ix_other_word & GDScriptFunction::ADDR_MASK;
							if (dst_slot >= 0 && dst_slot < body.fn->_stack_size) {
								if (is_temp_scalar_slot(dst_slot, 2)) {
									const MIR_reg_t vr = new_temp_float_reg();
									if (ix_int) {
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, vr), MIR_new_reg_op(ctx, ix_comp_reg)));
									} else if (ix_f32) {
										append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, ix_comp_reg)));
										append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, vr), MIR_new_reg_op(ctx, build->fa_reg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, vr), MIR_new_reg_op(ctx, ix_comp_reg)));
									}
									temp_float_regs[dst_slot] = vr;
									ix_handled = true;
								} else if (is_temp_scalar_slot(dst_slot, 1)) {
									const MIR_reg_t vr = new_temp_int_reg();
									if (ix_int) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, vr), MIR_new_reg_op(ctx, ix_comp_reg)));
									} else {
										if (ix_f32) {
											append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, ix_comp_reg)));
											append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->fa_reg)));
										} else {
											append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, ix_comp_reg)));
										}
										append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, vr), MIR_new_reg_op(ctx, build->da_reg)));
									}
									temp_int_regs[dst_slot] = vr;
									ix_handled = true;
								} else {
									int dty = 0;
									const MIR_reg_t dreg = promo_reg_for(dst_slot, dty);
									if (dreg && dty == 1 && ix_int) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, ix_comp_reg)));
										ix_handled = true;
									} else if (dreg && dty == 2) {
										if (ix_int) {
											append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, ix_comp_reg)));
										} else if (ix_f32) {
											append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, ix_comp_reg)));
											append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, build->fa_reg)));
										} else {
											append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, dreg), MIR_new_reg_op(ctx, ix_comp_reg)));
										}
										ix_handled = true;
									}
								}
							}
						}
					} else if (addr_type_of(ix_other_word) == GDScriptFunction::ADDR_TYPE_STACK || addr_type_of(ix_other_word) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
						const int src_at = addr_type_of(ix_other_word);
						const int src_slot = ix_other_word & GDScriptFunction::ADDR_MASK;
						if (src_at == GDScriptFunction::ADDR_TYPE_CONSTANT) {
							if (body.fn->_constants_ptr && src_slot >= 0 && src_slot < body.fn->_constant_count) {
								const Variant &cv = body.fn->_constants_ptr[src_slot];
								if (cv.get_type() == Variant::FLOAT || cv.get_type() == Variant::INT) {
									const double dval = cv.get_type() == Variant::FLOAT ? double(cv) : double(int64_t(cv));
									if (ix_int) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_int_op(ctx, int64_t(dval))));
									} else if (ix_f32) {
										append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_float_op(ctx, float(dval))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_double_op(ctx, dval)));
									}
									ix_handled = true;
								}
							}
						} else if (src_slot >= 0 && src_slot < body.fn->_stack_size) {
							auto fit = temp_float_regs.find(src_slot);
							auto iit = temp_int_regs.find(src_slot);
							int stype = 0;
							const MIR_reg_t sreg = promo_reg_for(src_slot, stype);
							if (fit || iit || sreg) {
								if (ix_int) {
									if (fit) {
										append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, fit->value)));
									} else if (iit) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, iit->value)));
									} else if (stype == 1) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, sreg)));
									} else if (stype == 2) {
										append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, sreg)));
									}
								} else if (fit) {
									if (ix_f32) {
										append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, fit->value)));
										append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, build->fa_reg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, fit->value)));
									}
								} else if (iit) {
									if (ix_f32) {
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, iit->value)));
										append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->da_reg)));
										append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, build->fa_reg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, iit->value)));
									}
								} else if (stype == 1) {
									if (ix_f32) {
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, sreg)));
										append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, build->da_reg)));
										append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, build->fa_reg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, sreg)));
									}
								} else if (stype == 2) {
									if (ix_f32) {
										append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, sreg)));
										append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, build->fa_reg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, sreg)));
									}
								}
								ix_handled = true;
							}
						}
					}
					if (ix_handled) {
						if (!ix_get) {
							if (ix_int) {
								append_insn(MIR_new_insn(ctx, MIR_EXT32, MIR_new_reg_op(ctx, ix_comp_reg), MIR_new_reg_op(ctx, ix_comp_reg)));
							}
							promo_mark_dirty(body.promo, ix_base_slot, ix_comp);
						}
						continue;
					}
				}
				if (has_virtual_temps()) {
					flush_temp_float_regs();
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED || opcode == GDScriptFunction::OPCODE_SET_INDEXED_VALIDATED) && fast_probe().ok && !body.unbox_active) {
				const int pk_index = bcode[cur_ip + 4];
				bool pk_is_get = opcode == GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED;
				bool pk_supported = false;
				int64_t pk_fn_ptr = 0;
				if (pk_is_get && body.fn->_indexed_getters_ptr && pk_index >= 0 && body.fn->_indexed_getters_count > pk_index) {
					const Variant::ValidatedIndexedGetter getter = body.fn->_indexed_getters_ptr[pk_index];
					for (int pt = int(Variant::PACKED_BYTE_ARRAY); pt <= int(Variant::PACKED_VECTOR4_ARRAY); pt++) {
						if (getter == Variant::get_member_validated_indexed_getter(Variant::Type(pt))) {
							pk_supported = true;
							pk_fn_ptr = int64_t(uintptr_t(getter));
							break;
						}
					}
				} else if (!pk_is_get && body.fn->_indexed_setters_ptr && pk_index >= 0 && body.fn->_indexed_setters_count > pk_index) {
					const Variant::ValidatedIndexedSetter setter = body.fn->_indexed_setters_ptr[pk_index];
					for (int pt = int(Variant::PACKED_BYTE_ARRAY); pt <= int(Variant::PACKED_VECTOR4_ARRAY); pt++) {
						if (setter == Variant::get_member_validated_indexed_setter(Variant::Type(pt))) {
							pk_supported = true;
							pk_fn_ptr = int64_t(uintptr_t(setter));
							break;
						}
					}
				}
				if (pk_supported) {
					const int pk_base_word = bcode[cur_ip + 1];
					const int pk_index_word = bcode[cur_ip + 2];
					const int pk_other_word = bcode[cur_ip + 3];
					const int pk_base_slot = pk_base_word & GDScriptFunction::ADDR_MASK;
					const int pk_index_slot = pk_index_word & GDScriptFunction::ADDR_MASK;
					const int pk_other_slot = pk_other_word & GDScriptFunction::ADDR_MASK;
					bool pk_ok = addr_type_of(pk_base_word) == GDScriptFunction::ADDR_TYPE_STACK && pk_base_slot >= 0 && body.fn->_stack_size > pk_base_slot && addr_type_of(pk_other_word) == GDScriptFunction::ADDR_TYPE_STACK && pk_other_slot >= 0 && body.fn->_stack_size > pk_other_slot;
					if (pk_ok && body.typed_active && (body.typed_slots.has(pk_base_slot) || body.typed_slots.has(pk_other_slot) || (addr_type_of(pk_index_word) == GDScriptFunction::ADDR_TYPE_STACK && body.typed_slots.has(pk_index_slot)))) {
						pk_ok = false;
					}
					if (pk_ok) {
						int pktmp = 0;
						if (promo_reg_for(pk_base_slot, pktmp) || (pk_is_get && promo_reg_for(pk_other_slot, pktmp))) {
							pk_ok = false;
						}
					}
					if (pk_ok) {
						if (addr_type_of(pk_index_word) == GDScriptFunction::ADDR_TYPE_STACK) {
							pk_ok = pk_index_slot >= 0 && body.fn->_stack_size > pk_index_slot;
						} else if (addr_type_of(pk_index_word) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
							pk_ok = body.fn->_constants_ptr && pk_index_slot >= 0 && body.fn->_constant_count > pk_index_slot;
						} else {
							pk_ok = false;
						}
					}
					if (pk_ok) {
						const MIR_label_t pk_fb = MIR_new_label(ctx);
						const MIR_label_t pk_after = MIR_new_label(ctx);
						const MIR_reg_t pk_stack = ensure_stack();
						if (addr_type_of(pk_index_word) == GDScriptFunction::ADDR_TYPE_STACK) {
							int pkit = 0;
							const MIR_reg_t pkir = promo_reg_for(pk_index_slot, pkit);
							if (pkir) {
								emit_promo_store(pk_index_slot, pkir, pkit, pk_stack);
							}
						}
						if (!pk_is_get) {
							int pkot = 0;
							const MIR_reg_t pkor = promo_reg_for(pk_other_slot, pkot);
							if (pkor) {
								emit_promo_store(pk_other_slot, pkor, pkot, pk_stack);
							}
						}
						emit_ptr_compute(pk_other_word, build->ia_reg, pk_fb);
						emit_ptr_compute(pk_base_word, build->ib_reg, pk_fb);
						emit_ptr_compute(pk_index_word, build->walk_reg, pk_fb);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, pk_fn_ptr)));
						if (pk_is_get) {
							append_insn(MIR_new_call_insn(ctx, size_t(7), MIR_new_ref_op(ctx, build->op_proto_item), MIR_new_ref_op(ctx, build->indexed_get_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->t0_reg)));
						} else {
							append_insn(MIR_new_call_insn(ctx, size_t(7), MIR_new_ref_op(ctx, build->op_proto_item), MIR_new_ref_op(ctx, build->indexed_set_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t0_reg)));
						}
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, pk_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
						emit_jmp(pk_after);
						append_insn(pk_fb);
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_sync_loop(*body.promo->active_loop, true);
						}
						promo_sync_typed();
						const int pk_args = append_args_for(body.tier_data, bcode, cur_ip, incr);
						emit_dispatch_imm(body.ctx_reg, opcode, pk_args, cur_ip, 0, 0);
						emit_beq_imm(body.err3_label, 3, build->res_reg);
						emit_bf(fail_for(cur_ip));
						if (body.promo && body.promo->active && body.promo->active_loop) {
							promo_reload_loop(*body.promo->active_loop);
						}
						promo_reload_typed();
						append_insn(pk_after);
						continue;
					}
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_GET_KEYED || opcode == GDScriptFunction::OPCODE_SET_KEYED || opcode == GDScriptFunction::OPCODE_GET_KEYED_VALIDATED || opcode == GDScriptFunction::OPCODE_SET_KEYED_VALIDATED || opcode == GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED || opcode == GDScriptFunction::OPCODE_SET_INDEXED_VALIDATED) && (array_probe().ok || dict_probe().ok) && fast_probe().ok) {
				// Fuse arr[idx].length() into one array element read: the
				// String element is never copied into the temporary slot.
				if ((opcode == GDScriptFunction::OPCODE_GET_KEYED || opcode == GDScriptFunction::OPCODE_GET_KEYED_VALIDATED || opcode == GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED) && array_probe().ok && !body.unbox_active) {
					const int fl_base_word = bcode[cur_ip + 1];
					const int fl_index_word = bcode[cur_ip + 2];
					const int fl_other_word = bcode[cur_ip + 3];
					const int fl_base_slot = addr_type_of(fl_base_word) == GDScriptFunction::ADDR_TYPE_STACK ? (fl_base_word & GDScriptFunction::ADDR_MASK) : -1;
					const int fl_other_slot = addr_type_of(fl_other_word) == GDScriptFunction::ADDR_TYPE_STACK ? (fl_other_word & GDScriptFunction::ADDR_MASK) : -1;
					const int fl_index_slot = fl_index_word & GDScriptFunction::ADDR_MASK;
					const bool fl_index_const_int = addr_type_of(fl_index_word) == GDScriptFunction::ADDR_TYPE_CONSTANT && body.fn->_constants_ptr && fl_index_slot >= 0 && body.fn->_constant_count > fl_index_slot && body.fn->_constants_ptr[fl_index_slot].get_type() == Variant::INT;
					const bool fl_index_stack = addr_type_of(fl_index_word) == GDScriptFunction::ADDR_TYPE_STACK && fl_index_slot >= 0 && body.fn->_stack_size > fl_index_slot;
					const LiftInsn *fl_next = nullptr;
					for (int j = i + 1; pre->insn_count > j; j++) {
						if (pre->insns[j].opcode != GDScriptFunction::OPCODE_LINE) {
							fl_next = &pre->insns[j];
							break;
						}
					}
					if (fl_next && fl_next->opcode == GDScriptFunction::OPCODE_CALL_RETURN && (fl_index_const_int || fl_index_stack) && fl_base_slot >= 0 && fl_other_slot >= 0 && body.fn->_stack_size > fl_base_slot && body.fn->_stack_size > fl_other_slot && !(body.typed_active && (body.typed_slots.has(fl_base_slot) || body.typed_slots.has(fl_other_slot) || (fl_index_stack && body.typed_slots.has(fl_index_slot))))) {
						const int fl_next_ip = fl_next->ip;
						const int fl_next_incr = fl_next->incr;
						const int fl_next_count = fl_next_ip + 5 < body.fn->_code_size ? bcode[fl_next_ip + 1] : -1;
						const int fl_next_argc = fl_next_ip + 2 + fl_next_count < body.fn->_code_size ? bcode[fl_next_ip + 2 + fl_next_count] : -1;
						const int fl_name_idx = fl_next_ip + 3 + fl_next_count < body.fn->_code_size ? bcode[fl_next_ip + 3 + fl_next_count] : -1;
						const int fl_call_base_word = fl_next_ip + 2 < body.fn->_code_size ? bcode[fl_next_ip + 2] : 0;
						const int fl_call_ret_word = fl_next_ip + 3 < body.fn->_code_size ? bcode[fl_next_ip + 3] : 0;
						const int fl_ret_slot = fl_call_ret_word & GDScriptFunction::ADDR_MASK;
						const bool fl_ret_stack = addr_type_of(fl_call_ret_word) == GDScriptFunction::ADDR_TYPE_STACK && fl_ret_slot >= 0 && body.fn->_stack_size > fl_ret_slot;
						bool fl_is_leader = false;
						{
							int lo = 0;
							int hi = pre->leader_count - 1;
							while (hi >= lo) {
								const int mid = lo + (hi - lo) / 2;
								if (pre->leaders[mid] == fl_next_ip) {
									fl_is_leader = true;
									break;
								}
								if (fl_next_ip > pre->leaders[mid]) {
									lo = mid + 1;
								} else {
									hi = mid - 1;
								}
							}
						}
						bool fl_reserved = false;
						if (body.promo && body.promo->active && body.promo->active_loop) {
							const PromotedLoopInfo &linfo = *body.promo->active_loop;
							const int lslots[5] = { linfo.counter_slot, linfo.iter_slot, linfo.to_slot, linfo.step_slot, linfo.cont_slot };
							for (int li = 0; li < 5; li++) {
								if (lslots[li] >= 0 && (lslots[li] == fl_other_slot || lslots[li] == fl_ret_slot)) {
									fl_reserved = true;
								}
							}
							for (int ai = 0; linfo.accumulators.size() > ai; ai++) {
								if (linfo.accumulators[ai].first == fl_other_slot || linfo.accumulators[ai].first == fl_ret_slot) {
									fl_reserved = true;
								}
							}
						}
						if (fl_next_count == 2 && fl_next_argc == 0 && fl_name_idx >= 0 && body.fn->_global_names_count > fl_name_idx && body.fn->_global_names_ptr && body.fn->_global_names_ptr[fl_name_idx] == StringName("length") && fl_call_base_word == fl_other_word && fl_ret_stack && !fl_is_leader && !fl_reserved) {
							const FastProbe &fl_probe = fast_probe();
							const ArrayProbe &fl_aprobe = array_probe();
							const int64_t fl_vs = int64_t(sizeof(Variant));
							const MIR_reg_t fl_stack_reg = ensure_stack();
							const MIR_label_t fl_fallback = MIR_new_label(ctx);
							const MIR_label_t fl_done = MIR_new_label(ctx);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(fl_base_slot) * fl_vs + int64_t(fl_probe.type_off), fl_stack_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fl_fallback), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::ARRAY))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, fl_stack_reg)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(fl_base_slot) * fl_vs + int64_t(fl_probe.int_data_off))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(fl_aprobe.p_off), build->ia_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(fl_aprobe.cow_off), build->ib_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_mem_op(ctx, MIR_T_I32, -int64_t(fl_aprobe.size_back), build->ia_reg, 0, MIR_scale_t(1))));
							if (fl_index_const_int) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(body.fn->_constants_ptr[fl_index_slot]))));
							} else {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(fl_index_slot) * fl_vs + int64_t(fl_probe.type_off), fl_stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fl_fallback), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(fl_index_slot) * fl_vs + int64_t(fl_probe.int_data_off), fl_stack_reg, 0, MIR_scale_t(1))));
							}
							append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, fl_fallback), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
							append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, fl_fallback), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t1_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t0_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MUL, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, fl_vs)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(fl_probe.type_off), build->ia_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fl_fallback), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::STRING))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, fl_stack_reg)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(fl_ret_slot) * fl_vs)));
							append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, build->string_length_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->ia_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, fl_fallback), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
							emit_jmp(fl_done);
							append_insn(fl_fallback);
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_sync_loop(*body.promo->active_loop, true);
							}
							const int fl_get_args = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, fl_get_args, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_bf(fail_for(cur_ip));
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_reload_loop(*body.promo->active_loop);
								promo_sync_loop(*body.promo->active_loop, true);
							}
							const int fl_call_args = append_args_for(body.tier_data, bcode, fl_next_ip, fl_next_incr);
							emit_dispatch_imm(body.ctx_reg, GDScriptFunction::OPCODE_CALL_RETURN, fl_call_args, fl_next_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_bf(fail_for(fl_next_ip));
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_reload_loop(*body.promo->active_loop);
							}
							fused_skip_ips.insert(fl_next_ip);
							append_insn(fl_done);
							continue;
						}
					}
				}
				// Dictionary bases use the probed robin-hood walk below when
				// the dict probe verified a unique layout tuple; otherwise
				// they fall through to dispatch.
				const bool is_get_keyed = opcode == GDScriptFunction::OPCODE_GET_KEYED || opcode == GDScriptFunction::OPCODE_GET_KEYED_VALIDATED || opcode == GDScriptFunction::OPCODE_GET_INDEXED_VALIDATED;
				const int base_word = bcode[cur_ip + 1];
				const int index_word = bcode[cur_ip + 2];
				const int other_word = bcode[cur_ip + 3];
				const int base_slot = addr_type_of(base_word) == GDScriptFunction::ADDR_TYPE_STACK ? (base_word & GDScriptFunction::ADDR_MASK) : -1;
				const int other_slot = addr_type_of(other_word) == GDScriptFunction::ADDR_TYPE_STACK ? (other_word & GDScriptFunction::ADDR_MASK) : -1;
				const int index_slot = index_word & GDScriptFunction::ADDR_MASK;
				const bool index_is_const = addr_type_of(index_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
				const bool index_const_int = index_is_const && body.fn->_constants_ptr && index_slot >= 0 && body.fn->_constant_count > index_slot && body.fn->_constants_ptr[index_slot].get_type() == Variant::INT;
				const bool index_const_string = index_is_const && body.fn->_constants_ptr && index_slot >= 0 && body.fn->_constant_count > index_slot && body.fn->_constants_ptr[index_slot].get_type() == Variant::STRING;
				const bool index_stack_ok = addr_type_of(index_word) == GDScriptFunction::ADDR_TYPE_STACK && index_slot >= 0 && body.fn->_stack_size > index_slot;
				int otype_other = 0;
				const MIR_reg_t preg_other = other_slot >= 0 ? promo_reg_for(other_slot, otype_other) : MIR_reg_t(0);
				int ptype_idx = 0;
				const MIR_reg_t preg_idx = index_stack_ok ? promo_reg_for(index_slot, ptype_idx) : MIR_reg_t(0);
				const bool shapes_ok = base_slot >= 0 && body.fn->_stack_size > base_slot && other_slot >= 0 && body.fn->_stack_size > other_slot && (index_const_int || index_const_string || index_stack_ok) && !(is_get_keyed && preg_other) && !(preg_idx && ptype_idx != 1);
				if (shapes_ok) {
					const ArrayProbe &aprobe = array_probe();
					const FastProbe &probe = fast_probe();
					const ContainerCache *base_cache = nullptr;
					if (body.promo && body.promo->active && body.promo->active_loop && !body.container_caches.is_empty()) {
						auto ccit = body.container_caches.find(base_slot);
						if (ccit) {
							base_cache = &ccit->value;
						}
					}
					MIR_reg_t key_slot_reg = 0;
					if (is_get_keyed && base_cache && index_is_const) {
						auto kcit = base_cache->key_slot_regs.find(index_word);
						if (kcit) {
							key_slot_reg = kcit->value;
						}
					}
					const int64_t variant_size = int64_t(sizeof(Variant));
					const MIR_label_t helper_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					const MIR_label_t miss_label = MIR_new_label(ctx);
					const MIR_label_t copy_label = MIR_new_label(ctx);
					const MIR_label_t get_copy_label = MIR_new_label(ctx);
					const MIR_label_t array_branch_label = MIR_new_label(ctx);
					const MIR_label_t dict_branch_label = MIR_new_label(ctx);
					const MIR_label_t src_copy_label = MIR_new_label(ctx);
					const MIR_label_t array_ref_get_label = MIR_new_label(ctx);
					const MIR_label_t array_ref_set_label = MIR_new_label(ctx);
					const MIR_reg_t stack_reg7 = ensure_stack();
					if (!is_get_keyed && preg_other) {
						emit_promo_store(other_slot, preg_other, otype_other, stack_reg7);
					}
					if (base_cache) {
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, base_cache->valid_reg), MIR_new_int_op(ctx, 0)));
						if (array_probe().ok) {
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, array_branch_label), MIR_new_reg_op(ctx, base_cache->kind_reg), MIR_new_int_op(ctx, 1)));
						}
						if (dict_probe().ok) {
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_branch_label), MIR_new_reg_op(ctx, base_cache->kind_reg), MIR_new_int_op(ctx, 2)));
						}
						emit_jmp(miss_label);
					} else {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(base_slot) * variant_size + int64_t(probe.type_off), stack_reg7, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, array_probe().ok ? array_branch_label : miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::ARRAY))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_probe().ok ? dict_branch_label : miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::DICTIONARY))));
						emit_jmp(miss_label);
					}
					append_insn(array_branch_label);
					if (index_const_string) {
						emit_jmp(miss_label);
					}
					if (!is_get_keyed) {
						if (preg_idx) {
							emit_promo_store(index_slot, preg_idx, ptype_idx, stack_reg7);
						}
						const MIR_label_t set_guard_skip = MIR_new_label(ctx);
						const bool set_guard_usable = base_cache && base_cache->set_guard_reg != 0;
						if (set_guard_usable) {
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, set_guard_skip), MIR_new_reg_op(ctx, base_cache->set_guard_reg), MIR_new_int_op(ctx, 1)));
						}
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_reg_op(ctx, stack_reg7)));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_int_op(ctx, int64_t(base_slot) * variant_size)));
						emit_ptr_compute(index_word, build->ia_reg, miss_label);
						emit_ptr_compute(other_word, build->ib_reg, miss_label);
						append_insn(MIR_new_call_insn(ctx, size_t(6), MIR_new_ref_op(ctx, build->set_try_proto_item), MIR_new_ref_op(ctx, build->array_try_set_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, after_label), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 1)));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
						if (set_guard_usable) {
							append_insn(set_guard_skip);
						}
					}
					if (base_cache) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, base_cache->a_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, base_cache->b_reg)));
					} else {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, stack_reg7)));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(base_slot) * variant_size + int64_t(probe.int_data_off))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(aprobe.p_off), build->ia_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(aprobe.cow_off), build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_mem_op(ctx, MIR_T_I32, -int64_t(aprobe.size_back), build->ia_reg, 0, MIR_scale_t(1))));
					}
					if (index_const_int) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(body.fn->_constants_ptr[index_slot]))));
					} else if (preg_idx) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, preg_idx)));
					} else {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(index_slot) * variant_size + int64_t(probe.type_off), stack_reg7, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(index_slot) * variant_size + int64_t(probe.int_data_off), stack_reg7, 0, MIR_scale_t(1))));
					}
					append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
					append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t1_reg)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t0_reg)));
					append_insn(MIR_new_insn(ctx, MIR_MUL, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, variant_size)));
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
					append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
					emit_jmp(is_get_keyed ? array_ref_get_label : array_ref_set_label);
					append_insn(copy_label);
					if (is_get_keyed) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(other_slot) * variant_size + int64_t(probe.type_off), stack_reg7, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, get_copy_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, get_copy_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, get_copy_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, get_copy_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
						emit_jmp(array_ref_get_label);
						append_insn(get_copy_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(other_slot) * variant_size + int64_t(probe.type_off), stack_reg7, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->tag_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(probe.int_data_off), build->ia_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(other_slot) * variant_size + int64_t(probe.int_data_off), stack_reg7, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(probe.int_data_off) + 8, build->ia_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(other_slot) * variant_size + int64_t(probe.int_data_off) + 8, stack_reg7, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
					} else {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(other_slot) * variant_size + int64_t(probe.type_off), stack_reg7, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, src_copy_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, src_copy_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, src_copy_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, src_copy_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
						emit_jmp(array_ref_set_label);
						append_insn(src_copy_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, stack_reg7)));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, int64_t(other_slot) * variant_size)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(probe.int_data_off), build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(probe.int_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(probe.int_data_off) + 8, build->ib_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(probe.int_data_off) + 8, build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t0_reg)));
					}
					emit_jmp(after_label);
					append_insn(array_ref_get_label);
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, stack_reg7)));
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(other_slot) * variant_size)));
					append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, build->vassign_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->ia_reg)));
					emit_jmp(after_label);
					append_insn(array_ref_set_label);
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, stack_reg7)));
					append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(other_slot) * variant_size)));
					append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, build->vassign_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
					emit_jmp(after_label);
					if (dict_probe().ok) {
						const DictProbe &dprobe = dict_probe();
						const MIR_label_t dict_loop_label = MIR_new_label(ctx);
						const MIR_label_t dict_next_label = MIR_new_label(ctx);
						const MIR_label_t dict_wrap_label = MIR_new_label(ctx);
						const MIR_label_t dict_match_label = MIR_new_label(ctx);
						const MIR_label_t dict_hash_label = MIR_new_label(ctx);
						const MIR_label_t dict_mod_ok_label = MIR_new_label(ctx);
						const MIR_label_t dict_int_key_label = MIR_new_label(ctx);
						const MIR_label_t dict_string_key_label = MIR_new_label(ctx);
						const MIR_label_t dict_hash_done_label = MIR_new_label(ctx);
						const MIR_label_t dict_key_int_label = MIR_new_label(ctx);
						const MIR_label_t dict_get_copy_label = MIR_new_label(ctx);
						const MIR_label_t dict_get_copy2_label = MIR_new_label(ctx);
						const MIR_label_t dict_get_ref_label = MIR_new_label(ctx);
						const MIR_label_t dict_set_copy_label = MIR_new_label(ctx);
						const MIR_label_t dict_set_copy2_label = MIR_new_label(ctx);
						const MIR_label_t dict_set_ref_label = MIR_new_label(ctx);
						const MIR_label_t dict_empty_label = MIR_new_label(ctx);
						const int64_t payload_words = (int64_t(sizeof(Variant)) - int64_t(probe.int_data_off)) / 8;
						const auto dict_call2 = [&](MIR_item_t p_import, MIR_reg_t p_result, MIR_reg_t p_a, MIR_reg_t p_b) {
							append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, p_result), MIR_new_reg_op(ctx, p_a), MIR_new_reg_op(ctx, p_b)));
						};
						const auto dict_call3 = [&](MIR_item_t p_import, MIR_reg_t p_result, MIR_reg_t p_a, MIR_reg_t p_b, MIR_reg_t p_c) {
							append_insn(MIR_new_call_insn(ctx, size_t(6), MIR_new_ref_op(ctx, build->string_add_proto_item), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, p_result), MIR_new_reg_op(ctx, p_a), MIR_new_reg_op(ctx, p_b), MIR_new_reg_op(ctx, p_c)));
						};
						const auto emit_inline_int_hash = [&]() {
							// hash_one_uint64((uint64_t)key) == Variant::hash() for INT keys.
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->walk_key_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, 18)));
							append_insn(MIR_new_insn(ctx, MIR_LSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->bind_arg_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, -1)));
							append_insn(MIR_new_insn(ctx, MIR_XOR, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->bind_arg_reg)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->t0_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, 31)));
							append_insn(MIR_new_insn(ctx, MIR_URSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->bind_arg_reg)));
							append_insn(MIR_new_insn(ctx, MIR_XOR, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->t0_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, 21)));
							append_insn(MIR_new_insn(ctx, MIR_MUL, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->bind_arg_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, 11)));
							append_insn(MIR_new_insn(ctx, MIR_URSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->bind_arg_reg)));
							append_insn(MIR_new_insn(ctx, MIR_XOR, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->t0_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, 6)));
							append_insn(MIR_new_insn(ctx, MIR_LSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->bind_arg_reg)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->t0_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, 22)));
							append_insn(MIR_new_insn(ctx, MIR_URSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->bind_arg_reg)));
							append_insn(MIR_new_insn(ctx, MIR_XOR, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->t0_reg)));
							append_insn(MIR_new_insn(ctx, MIR_UEXT32, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->tag_reg)));
						};
						append_insn(dict_branch_label);
						if (!is_get_keyed) {
							if (preg_idx) {
								emit_promo_store(index_slot, preg_idx, ptype_idx, stack_reg7);
							}
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_reg_op(ctx, stack_reg7)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_int_op(ctx, int64_t(base_slot) * variant_size)));
							emit_ptr_compute(index_word, build->ia_reg, miss_label);
							emit_ptr_compute(other_word, build->ib_reg, miss_label);
							append_insn(MIR_new_call_insn(ctx, size_t(6), MIR_new_ref_op(ctx, build->set_try_proto_item), MIR_new_ref_op(ctx, build->dict_try_set_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, after_label), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 1)));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
						}
						if (base_cache) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, base_cache->a_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->res_reg), MIR_new_reg_op(ctx, base_cache->b_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, base_cache->c_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_magic_reg), MIR_new_reg_op(ctx, base_cache->d_reg)));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(base_slot) * variant_size + int64_t(probe.int_data_off), stack_reg7, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 0)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dprobe.map_off), build->ia_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->res_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dprobe.map_off) + 8, build->ia_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dprobe.capidx_off), build->ia_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
							append_insn(MIR_new_call_insn(ctx, size_t(4), MIR_new_ref_op(ctx, build->callee_proto_item), MIR_new_ref_op(ctx, build->dict_capacity_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg)));
							// Unpack packed { magic(hi32), capacity(lo32) }.
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_magic_reg), MIR_new_reg_op(ctx, build->tag_reg)));
							append_insn(MIR_new_insn(ctx, MIR_URSH, MIR_new_reg_op(ctx, build->dict_magic_reg), MIR_new_reg_op(ctx, build->dict_magic_reg), MIR_new_int_op(ctx, 32)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, int64_t(0xffffffffULL))));
							append_insn(MIR_new_insn(ctx, MIR_AND, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->t0_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, 0)));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->res_reg), MIR_new_int_op(ctx, 0)));
						}
						if (key_slot_reg) {
							const MIR_label_t dict_cache_miss_label = MIR_new_label(ctx);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, key_slot_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, dict_cache_miss_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 0)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->ia_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MUL, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 8)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->ib_reg)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, 0, build->t0_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_cache_miss_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
							emit_jmp(dict_match_label);
							append_insn(dict_cache_miss_label);
						}
						if (index_const_int) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_kind_reg), MIR_new_int_op(ctx, 1)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_int_op(ctx, int64_t(body.fn->_constants_ptr[index_slot]))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(uint64_t(body.fn->_constants_ptr[index_slot].hash())))));
						} else if (index_const_string) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_kind_reg), MIR_new_int_op(ctx, 2)));
							emit_ptr_compute(index_word, build->walk_key_reg, miss_label);
						} else if (preg_idx) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_kind_reg), MIR_new_int_op(ctx, 1)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_reg_op(ctx, preg_idx)));
							emit_inline_int_hash();
						} else {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(index_slot) * variant_size + int64_t(probe.type_off), stack_reg7, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_int_key_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_string_key_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::STRING))));
							emit_jmp(miss_label);
							append_insn(dict_int_key_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_kind_reg), MIR_new_int_op(ctx, 1)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(index_slot) * variant_size + int64_t(probe.int_data_off), stack_reg7, 0, MIR_scale_t(1))));
							emit_inline_int_hash();
							emit_jmp(dict_hash_done_label);
							append_insn(dict_string_key_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_kind_reg), MIR_new_int_op(ctx, 2)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_reg_op(ctx, stack_reg7)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_int_op(ctx, int64_t(index_slot) * variant_size)));
							append_insn(MIR_new_call_insn(ctx, size_t(4), MIR_new_ref_op(ctx, build->callee_proto_item), MIR_new_ref_op(ctx, build->variant_hash_import_item), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->walk_key_reg)));
							append_insn(MIR_new_insn(ctx, MIR_UEXT32, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->tag_reg)));
							append_insn(dict_hash_done_label);
						}
						if (index_const_string) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(uint64_t(body.fn->_constants_ptr[index_slot].hash())))));
						}
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, dict_hash_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 1)));
						append_insn(dict_hash_label);
						// fastmod: ia = hash % capacity (correcting at most once).
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->tag_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MUL, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->dict_magic_reg)));
						append_insn(MIR_new_insn(ctx, MIR_URSH, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 32)));
						append_insn(MIR_new_insn(ctx, MIR_MUL, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
						append_insn(MIR_new_insn(ctx, MIR_SUB, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->t0_reg)));
						append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, dict_mod_ok_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
						append_insn(MIR_new_insn(ctx, MIR_SUB, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
						append_insn(dict_mod_ok_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
						append_insn(dict_loop_label);
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 1)));
						append_insn(MIR_new_insn(ctx, MIR_BGT, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->t1_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->ia_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MUL, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 4)));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->res_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I32, 0, build->t0_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_UEXT32, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg)));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_empty_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, dict_next_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->ia_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MUL, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 8)));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->ib_reg)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, 0, build->t0_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
						// Key comparison by key kind.
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_key_int_label), MIR_new_reg_op(ctx, build->dict_kind_reg), MIR_new_int_op(ctx, 1)));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dprobe.key_off) + int64_t(probe.type_off), build->t0_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, dict_next_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::STRING))));
						if (string_probe().ok) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dprobe.key_off) + int64_t(string_probe().ptr_off), build->t0_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->str_ptr_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(string_probe().ptr_off), build->walk_key_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_match_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_reg_op(ctx, build->str_ptr_reg)));
						}
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_reg_op(ctx, build->t0_reg)));
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(dprobe.key_off))));
						dict_call2(build->string_equal_import_item, build->dict_tmp_reg, build->walk_key_reg, build->bind_arg_reg);
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_next_label), MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_int_op(ctx, 0)));
						emit_jmp(dict_match_label);
						append_insn(dict_key_int_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dprobe.key_off) + int64_t(probe.type_off), build->t0_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, dict_next_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dprobe.key_off) + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, dict_next_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_reg_op(ctx, build->walk_key_reg)));
						emit_jmp(dict_match_label);
						append_insn(dict_next_label);
						append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 1)));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_wrap_label), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
						emit_jmp(dict_loop_label);
						append_insn(dict_wrap_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 0)));
						emit_jmp(dict_loop_label);
						append_insn(dict_empty_label);
						if (is_get_keyed) {
							// Missing-key dictionary get is an error/invalid access in
							// the validated getter path; let dispatch reproduce it.
							emit_jmp(miss_label);
						} else {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, stack_reg7)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(base_slot) * variant_size)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, stack_reg7)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(other_slot) * variant_size)));
							emit_ptr_compute(index_word, build->bind_arg_reg, miss_label);
							dict_call3(build->dict_set_missing_import_item, build->tag_reg, build->ia_reg, build->bind_arg_reg, build->t1_reg);
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, miss_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
							emit_jmp(after_label);
						}
						append_insn(dict_match_label);
						if (key_slot_reg) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, key_slot_reg), MIR_new_reg_op(ctx, build->ia_reg)));
						}
						if (is_get_keyed) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dprobe.val_off) + int64_t(probe.type_off), build->t0_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR2))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR3))));
							emit_jmp(dict_get_ref_label);
							append_insn(dict_get_copy_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(other_slot) * variant_size + int64_t(probe.type_off), stack_reg7, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR2))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_get_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR3))));
							emit_jmp(dict_get_ref_label);
							append_insn(dict_get_copy2_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(other_slot) * variant_size + int64_t(probe.type_off), stack_reg7, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->tag_reg)));
							for (int64_t pw = 0; pw < payload_words; pw++) {
								const int64_t poff = int64_t(probe.int_data_off) + pw * 8;
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dprobe.val_off) + poff, build->t0_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(other_slot) * variant_size + poff, stack_reg7, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t1_reg)));
							}
							emit_jmp(after_label);
							append_insn(dict_get_ref_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, stack_reg7)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(other_slot) * variant_size)));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t0_reg)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(dprobe.val_off))));
							append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, build->vassign_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->ia_reg)));
							emit_jmp(after_label);
						} else {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dprobe.val_off) + int64_t(probe.type_off), build->t0_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR2))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR3))));
							emit_jmp(dict_set_ref_label);
							append_insn(dict_set_copy_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(other_slot) * variant_size + int64_t(probe.type_off), stack_reg7, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR2))));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dict_set_copy2_label), MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR3))));
							emit_jmp(dict_set_ref_label);
							append_insn(dict_set_copy2_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(dprobe.val_off) + int64_t(probe.type_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->bind_arg_reg)));
							for (int64_t pw = 0; pw < payload_words; pw++) {
								const int64_t poff = int64_t(probe.int_data_off) + pw * 8;
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(other_slot) * variant_size + poff, stack_reg7, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(dprobe.val_off) + poff, build->t0_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->t1_reg)));
							}
							emit_jmp(after_label);
							append_insn(dict_set_ref_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t0_reg)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(dprobe.val_off))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, stack_reg7)));
							append_insn(MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(other_slot) * variant_size)));
							append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, build->vassign_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->t1_reg)));
							emit_jmp(after_label);
						}
					}
					append_insn(miss_label);
					emit_feedback_miss(cur_ip);
					emit_jmp(helper_label);
					append_insn(helper_label);
					if (body.promo && body.promo->active && body.promo->active_loop) {
						promo_sync_loop(*body.promo->active_loop, true);
					}
					const int kargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
					emit_dispatch_imm(body.ctx_reg, opcode, kargs_id, cur_ip, 0, 0);
					emit_beq_imm(body.err3_label, 3, build->res_reg);
					emit_bf(fail_for(cur_ip));
					if (body.promo && body.promo->active && body.promo->active_loop) {
						promo_reload_loop(*body.promo->active_loop);
					}
					append_insn(after_label);
					continue;
				}
			}
			if (opcode == GDScriptFunction::OPCODE_CALL_BUILTIN_TYPE_VALIDATED && fast_probe().ok && !body.unbox_active) {
				const int bcount = bcode[cur_ip + 1];
				if (bcount >= 2) {
					const int b_argc = bcount - 2;
					const int b_method_idx = bcode[cur_ip + 3 + bcount];
					const int b_argc_word = bcode[cur_ip + 2 + bcount];
					if (b_argc == 0 && b_argc_word == 0 && b_method_idx >= 0 && body.fn->_builtin_methods_count > b_method_idx && body.fn->_builtin_methods_ptr) {
						const int b_base_word = bcode[cur_ip + 2];
						const int b_ret_word = bcode[cur_ip + 3];
						const int b_base_slot = b_base_word & GDScriptFunction::ADDR_MASK;
						const int b_ret_slot = b_ret_word & GDScriptFunction::ADDR_MASK;
						MIR_item_t noarg_import = nullptr;
						if (body.fn->_builtin_methods_ptr[b_method_idx] == Variant::get_validated_builtin_method(Variant::STRING, StringName("length"))) {
							noarg_import = build->string_length_import_item;
						} else if (body.fn->_builtin_methods_ptr[b_method_idx] == Variant::get_validated_builtin_method(Variant::ARRAY, StringName("size"))) {
							noarg_import = build->array_size_import_item;
						} else if (body.fn->_builtin_methods_ptr[b_method_idx] == Variant::get_validated_builtin_method(Variant::DICTIONARY, StringName("size"))) {
							noarg_import = build->dict_size_import_item;
						} else {
							const BuiltinMethodSpec *nsp = find_builtin_method_spec(body.fn->_builtin_methods_ptr[b_method_idx]);
							if (nsp && nsp->type >= Variant::PACKED_BYTE_ARRAY && nsp->type <= Variant::PACKED_VECTOR4_ARRAY && StringName(nsp->name) == StringName("size")) {
								noarg_import = build->array_or_dict_size_import_item;
							}
						}
						if (noarg_import) {
							bool noarg_shape = addr_type_of(b_ret_word) == GDScriptFunction::ADDR_TYPE_STACK && b_ret_slot >= 0 && body.fn->_stack_size > b_ret_slot;
							const bool b_base_stack = addr_type_of(b_base_word) == GDScriptFunction::ADDR_TYPE_STACK && b_base_slot >= 0 && body.fn->_stack_size > b_base_slot;
							if (noarg_shape && b_base_stack) {
								int ntmp = 0;
								if (promo_reg_for(b_base_slot, ntmp) || promo_reg_for(b_ret_slot, ntmp)) {
									noarg_shape = false;
								}
								if (body.typed_active && (body.typed_slots.has(b_base_slot) || body.typed_slots.has(b_ret_slot))) {
									noarg_shape = false;
								}
							}
							if (noarg_shape) {
								const MIR_label_t noarg_ft = MIR_new_label(ctx);
								const MIR_label_t noarg_after = MIR_new_label(ctx);
								emit_ptr_compute(b_ret_word, build->ia_reg, noarg_ft);
								emit_ptr_compute(b_base_word, build->ib_reg, noarg_ft);
								append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, noarg_import), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, noarg_ft), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
								emit_jmp(noarg_after);
								append_insn(noarg_ft);
								if (body.promo && body.promo->active && body.promo->active_loop) {
									promo_sync_loop(*body.promo->active_loop, true);
								}
								promo_sync_typed();
								const int noargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
								emit_dispatch_imm(body.ctx_reg, opcode, noargs_id, cur_ip, 0, 0);
								emit_beq_imm(body.err3_label, 3, build->res_reg);
								emit_bf(fail_for(cur_ip));
								if (body.promo && body.promo->active && body.promo->active_loop) {
									promo_reload_loop(*body.promo->active_loop);
								}
								promo_reload_typed();
								append_insn(noarg_after);
								continue;
							}
						}
					}
					if (b_argc == 1 && b_argc_word == 1 && b_method_idx >= 0 && body.fn->_builtin_methods_count > b_method_idx && body.fn->_builtin_methods_ptr &&
							body.fn->_builtin_methods_ptr[b_method_idx] == Variant::get_validated_builtin_method(Variant::VECTOR2, StringName("rotated"))) {
						const int b_arg_word = bcode[cur_ip + 2];
						const int b_base_word = bcode[cur_ip + 3];
						const int b_ret_word_orig = bcode[cur_ip + 4];
						int b_ret_word = b_ret_word_orig;
						FusedAssignInfo rfuse = check_fused_assign(i, b_ret_word_orig, int(Variant::VECTOR2));
						if (rfuse.ok) {
							int rft = 0;
							if (promo_reg_for(rfuse.final_slot, rft)) {
								rfuse.ok = false;
							} else {
								b_ret_word = rfuse.final_word;
							}
						}
						const int b_arg_slot = b_arg_word & GDScriptFunction::ADDR_MASK;
						const int b_base_slot = b_base_word & GDScriptFunction::ADDR_MASK;
						const int b_ret_slot = b_ret_word & GDScriptFunction::ADDR_MASK;
						const bool b_arg_const = addr_type_of(b_arg_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
						const bool b_arg_stack = addr_type_of(b_arg_word) == GDScriptFunction::ADDR_TYPE_STACK && b_arg_slot >= 0 && body.fn->_stack_size > b_arg_slot;
						const bool b_base_const = addr_type_of(b_base_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
						const bool b_base_stack = addr_type_of(b_base_word) == GDScriptFunction::ADDR_TYPE_STACK && b_base_slot >= 0 && body.fn->_stack_size > b_base_slot;
						const bool b_ret_stack = addr_type_of(b_ret_word) == GDScriptFunction::ADDR_TYPE_STACK && b_ret_slot >= 0 && body.fn->_stack_size > b_ret_slot;
						const bool b_arg_const_float = b_arg_const && body.fn->_constants_ptr && b_arg_slot >= 0 && body.fn->_constant_count > b_arg_slot && body.fn->_constants_ptr[b_arg_slot].get_type() == Variant::FLOAT;
						const bool b_base_const_vec = b_base_const && body.fn->_constants_ptr && b_base_slot >= 0 && body.fn->_constant_count > b_base_slot && body.fn->_constants_ptr[b_base_slot].get_type() == Variant::VECTOR2;
						bool rot_shape_ok = (b_arg_const_float || b_arg_stack) && (b_base_const_vec || b_base_stack) && b_ret_stack;
						if (rot_shape_ok) {
							int rtmp = 0;
							if ((b_arg_stack && promo_reg_for(b_arg_slot, rtmp)) || (b_base_stack && promo_reg_for(b_base_slot, rtmp)) || promo_reg_for(b_ret_slot, rtmp)) {
								rot_shape_ok = false;
							}
							if (body.typed_active && ((b_arg_stack && body.typed_slots.has(b_arg_slot)) || (b_base_stack && body.typed_slots.has(b_base_slot)) || body.typed_slots.has(b_ret_slot))) {
								rot_shape_ok = false;
							}
						}
						if (rot_shape_ok) {
							const FastProbe &probe = fast_probe();
							const int64_t variant_size = int64_t(sizeof(Variant));
							const MIR_label_t fallthrough_label = MIR_new_label(ctx);
							const MIR_label_t after_label = MIR_new_label(ctx);
							const MIR_reg_t stack_reg = ensure_stack();
							if (b_base_stack) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_base_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fallthrough_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR2))));
							}
							if (b_arg_stack) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(b_arg_slot) * variant_size + int64_t(probe.type_off), stack_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fallthrough_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
							}
							if (b_arg_const_float && sizeof(real_t) == 4) {
								// Constant angle: fold sin/cos at lift time and emit the
								// exact float32 rotation (Vector2::rotated order) without
								// calling sin/cos or touching Variant assignment.
								const real_t rot_angle = real_t(double(body.fn->_constants_ptr[b_arg_slot]));
								const real_t rot_sin = Math::sin(rot_angle);
								const real_t rot_cos = Math::cos(rot_angle);
								const int sin_shadow = body.tier_data->shadow_constants.size();
								body.tier_data->shadow_constants.push_back(Variant(double(rot_sin)));
								const int cos_shadow = body.tier_data->shadow_constants.size();
								body.tier_data->shadow_constants.push_back(Variant(double(rot_cos)));
								const int sin_word = sin_shadow | (JIT_ADDR_SHADOW * 16777216);
								const int cos_word = cos_shadow | (JIT_ADDR_SHADOW * 16777216);
								emit_ptr_compute(b_ret_word, build->ia_reg, fallthrough_label);
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 1)));
								append_insn(MIR_new_insn(ctx, MIR_LSH, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->tag_reg)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(jit_trivial_tag_mask()))));
								append_insn(MIR_new_insn(ctx, MIR_AND, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->t1_reg)));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, fallthrough_label), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_int_op(ctx, 0)));
								emit_ptr_compute(b_base_word, build->ib_reg, fallthrough_label);
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off), build->ib_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fb_reg), MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off) + 4, build->ib_reg, 0, MIR_scale_t(1))));
								emit_ptr_compute(sin_word, build->t0_reg, fallthrough_label);
								append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fc_reg), MIR_new_reg_op(ctx, build->db_reg)));
								emit_ptr_compute(cos_word, build->t0_reg, fallthrough_label);
								append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->db_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fd_reg), MIR_new_reg_op(ctx, build->db_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fa_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fd_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->fb_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->fc_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FSUB, MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->fe_reg), MIR_new_reg_op(ctx, build->ff_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fa_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fc_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->fb_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FMUL, MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->ff_reg), MIR_new_reg_op(ctx, build->fd_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FADD, MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->fg_reg), MIR_new_reg_op(ctx, build->ff_reg)));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(probe.type_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::VECTOR2))));
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off), build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->fe_reg)));
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_mem_op(ctx, MIR_T_F, int64_t(probe.int_data_off) + 4, build->ia_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->fg_reg)));
								emit_jmp(after_label);
							} else {
								if (b_arg_const_float) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_double_op(ctx, double(body.fn->_constants_ptr[b_arg_slot]))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(b_arg_slot) * variant_size + int64_t(probe.float_data_off), stack_reg, 0, MIR_scale_t(1))));
								}
								emit_ptr_compute(b_base_word, build->ib_reg, fallthrough_label);
								emit_ptr_compute(b_ret_word, build->ia_reg, fallthrough_label);
								emit_vec2_rotated_call(build->ia_reg, build->ib_reg, build->da_reg);
								append_insn(MIR_new_insn(ctx, MIR_BF, MIR_new_label_op(ctx, fallthrough_label), MIR_new_reg_op(ctx, build->tag_reg)));
								emit_jmp(after_label);
							}
							if (rfuse.ok) {
								fused_skip_ips.insert(rfuse.assign_ip);
							}
							append_insn(fallthrough_label);
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_sync_loop(*body.promo->active_loop, true);
							}
							promo_sync_typed();
							const int rargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, rargs_id, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_bf(fail_for(cur_ip));
							if (rfuse.ok) {
								const int rfargs2 = append_args_for(body.tier_data, bcode, rfuse.assign_ip, rfuse.assign_incr);
								emit_dispatch_imm(body.ctx_reg, rfuse.assign_op, rfargs2, rfuse.assign_ip, 0, 0);
								emit_beq_imm(body.err3_label, 3, build->res_reg);
								emit_bf(fail_for(rfuse.assign_ip));
							}
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_reload_loop(*body.promo->active_loop);
							}
							promo_reload_typed();
							append_insn(after_label);
							continue;
						}
					}
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_CALL_RETURN || opcode == GDScriptFunction::OPCODE_CALL) && fast_probe().ok && !body.unbox_active) {
				const int dcount = bcode[cur_ip + 1];
				if (dcount >= 2 && cur_ip + 3 + dcount < body.fn->_code_size) {
					const int d_nargs = dcount - 2;
					const int d_argc_word = bcode[cur_ip + 2 + dcount];
					const int d_name_idx = bcode[cur_ip + 3 + dcount];
					if (d_nargs >= 0 && d_nargs <= 3 && d_argc_word == d_nargs && d_name_idx >= 0 && d_name_idx < body.fn->_global_names_count && body.fn->_global_names_ptr) {
						const DynamicMethodSpec *dsp = find_dynamic_method_spec(body.fn->_global_names_ptr[d_name_idx]);
						if (dsp && d_nargs >= dsp->min_argc && d_nargs <= dsp->max_argc) {
							const int d_base_word = bcode[cur_ip + 2 + d_nargs];
							const int d_ret_word = bcode[cur_ip + 3 + d_nargs];
							const bool d_call_stmt = opcode == GDScriptFunction::OPCODE_CALL;
							const int d_base_slot = d_base_word & GDScriptFunction::ADDR_MASK;
							bool d_shape_ok = addr_type_of(d_base_word) == GDScriptFunction::ADDR_TYPE_STACK && d_base_slot >= 0 && body.fn->_stack_size > d_base_slot;
							if (d_shape_ok) {
								int dtmp = 0;
								if (promo_reg_for(d_base_slot, dtmp) || (body.typed_active && body.typed_slots.has(d_base_slot))) {
									d_shape_ok = false;
								}
							}
							if (d_shape_ok && !d_call_stmt) {
								const int d_ret_slot = d_ret_word & GDScriptFunction::ADDR_MASK;
								d_shape_ok = addr_type_of(d_ret_word) == GDScriptFunction::ADDR_TYPE_STACK && d_ret_slot >= 0 && body.fn->_stack_size > d_ret_slot;
								if (d_shape_ok) {
									int dtmp = 0;
									if (promo_reg_for(d_ret_slot, dtmp) || (body.typed_active && body.typed_slots.has(d_ret_slot))) {
										d_shape_ok = false;
									}
								}
							}
							for (int di = 0; d_shape_ok && d_nargs > di; di++) {
								const int dw = bcode[cur_ip + 2 + di];
								const int ds = dw & GDScriptFunction::ADDR_MASK;
								if (addr_type_of(dw) == GDScriptFunction::ADDR_TYPE_STACK) {
									if (ds < 0 || body.fn->_stack_size <= ds || (body.typed_active && body.typed_slots.has(ds))) {
										d_shape_ok = false;
									}
								} else if (addr_type_of(dw) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
									if (!body.fn->_constants_ptr || ds < 0 || body.fn->_constant_count <= ds) {
										d_shape_ok = false;
									}
								} else {
									d_shape_ok = false;
								}
							}
							Vector<const BuiltinMethodSpec *> d_cands;
							if (d_shape_ok) {
								const StringName &dname = body.fn->_global_names_ptr[d_name_idx];
								for (const BuiltinMethodSpec &cand : builtin_method_specs) {
									if (cand.is_static || dname != StringName(cand.name)) {
										continue;
									}
									if (d_nargs >= cand.min_argc && d_nargs <= cand.max_argc) {
										d_cands.push_back(&cand);
									}
								}
								if (d_cands.is_empty()) {
									d_shape_ok = false;
								}
							}
							if (d_shape_ok) {
								const MIR_label_t d_fb = MIR_new_label(ctx);
								const MIR_label_t d_after = MIR_new_label(ctx);
								const MIR_reg_t d_stack = ensure_stack();
								for (int di = 0; d_nargs > di; di++) {
									const int dw = bcode[cur_ip + 2 + di];
									if (addr_type_of(dw) == GDScriptFunction::ADDR_TYPE_STACK) {
										const int ds = dw & GDScriptFunction::ADDR_MASK;
										int dt = 0;
										const MIR_reg_t dpr = promo_reg_for(ds, dt);
										if (dpr) {
											emit_promo_store(ds, dpr, dt, d_stack);
										}
									}
								}
								if (d_call_stmt) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 0)));
								} else {
									emit_ptr_compute(d_ret_word, build->ia_reg, d_fb);
								}
								emit_ptr_compute(d_base_word, build->ib_reg, d_fb);
								int d_words[3] = { 0, 0, 0 };
								for (int di = 0; di < d_nargs && di < 3; di++) {
									d_words[di] = bcode[cur_ip + 2 + di];
								}
								bool d_any_scalar = false;
								for (int ci = 0; ci < d_cands.size(); ci++) {
									if (d_cands[ci]->scalar_string) {
										d_any_scalar = true;
										break;
									}
								}
								if (!d_any_scalar) {
									emit_method_args(d_cands[0], d_nargs, d_words, build->walk_reg, build->walk_key_reg, build->dict_tmp_reg, d_stack, d_fb);
								}
								const FastProbe &d_probe = fast_probe();
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(d_probe.type_off), build->ib_reg, 0, MIR_scale_t(1))));
								Vector<MIR_label_t> d_labels;
								for (int ci = 0; ci < d_cands.size(); ci++) {
									MIR_label_t cand_label = MIR_new_label(ctx);
									d_labels.push_back(cand_label);
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, cand_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(d_cands[ci]->type))));
								}
								emit_jmp(d_fb);
								for (int ci = 0; ci < d_cands.size(); ci++) {
									append_insn(d_labels[ci]);
									if (d_any_scalar) {
										emit_method_args(d_cands[ci], d_nargs, d_words, build->walk_reg, build->walk_key_reg, build->dict_tmp_reg, d_stack, d_fb);
									}
									MIR_item_t d_import = get_direct_import(d_cands[ci]->external);
									append_insn(MIR_new_call_insn(ctx, size_t(8), MIR_new_ref_op(ctx, build->method_proto_item), MIR_new_ref_op(ctx, d_import), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_reg_op(ctx, build->dict_tmp_reg)));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, d_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
									emit_jmp(d_after);
								}
								append_insn(d_fb);
								if (body.promo && body.promo->active && body.promo->active_loop) {
									promo_sync_loop(*body.promo->active_loop, true);
								}
								promo_sync_typed();
								const int d_args_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
								emit_dispatch_imm(body.ctx_reg, opcode, d_args_id, cur_ip, 0, 0);
								emit_beq_imm(body.err3_label, 3, build->res_reg);
								emit_bf(fail_for(cur_ip));
								if (body.promo && body.promo->active && body.promo->active_loop) {
									promo_reload_loop(*body.promo->active_loop);
								}
								promo_reload_typed();
								append_insn(d_after);
								continue;
							}
						}
					}
				}
			}
			if (opcode == GDScriptFunction::OPCODE_CALL_RETURN && fast_probe().ok && !body.unbox_active) {
				const int crcount = bcode[cur_ip + 1];
				const int crargc = crcount >= 0 && cur_ip + 2 + crcount < body.fn->_code_size ? bcode[cur_ip + 2 + crcount] : -1;
				const int crname_idx = cur_ip + 3 + crcount < body.fn->_code_size ? bcode[cur_ip + 3 + crcount] : -1;
				if (crcount == 2 && crargc == 0 && crname_idx >= 0 && body.fn->_global_names_count > crname_idx) {
					MIR_item_t cr_import = nullptr;
					if (body.fn->_global_names_ptr[crname_idx] == StringName("length")) {
						cr_import = build->string_length_import_item;
					} else if (body.fn->_global_names_ptr[crname_idx] == StringName("size")) {
						cr_import = build->array_or_dict_size_import_item;
					}
					if (cr_import) {
						const int cr_base_word = bcode[cur_ip + 2];
						const int cr_ret_word = bcode[cur_ip + 3];
						const int cr_base_slot = cr_base_word & GDScriptFunction::ADDR_MASK;
						const int cr_ret_slot = cr_ret_word & GDScriptFunction::ADDR_MASK;
						const bool cr_base_stack = addr_type_of(cr_base_word) == GDScriptFunction::ADDR_TYPE_STACK && cr_base_slot >= 0 && body.fn->_stack_size > cr_base_slot;
						bool cr_shape_ok = addr_type_of(cr_ret_word) == GDScriptFunction::ADDR_TYPE_STACK && cr_ret_slot >= 0 && body.fn->_stack_size > cr_ret_slot;
						if (cr_shape_ok && cr_base_stack) {
							int crtmp = 0;
							if (promo_reg_for(cr_base_slot, crtmp) || promo_reg_for(cr_ret_slot, crtmp)) {
								cr_shape_ok = false;
							}
							if (body.typed_active && (body.typed_slots.has(cr_base_slot) || body.typed_slots.has(cr_ret_slot))) {
								cr_shape_ok = false;
							}
						}
						if (cr_shape_ok) {
							const MIR_label_t cr_ft = MIR_new_label(ctx);
							const MIR_label_t cr_after = MIR_new_label(ctx);
							emit_ptr_compute(cr_ret_word, build->ia_reg, cr_ft);
							emit_ptr_compute(cr_base_word, build->ib_reg, cr_ft);
							append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, cr_import), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
							append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, cr_ft), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
							emit_jmp(cr_after);
							append_insn(cr_ft);
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_sync_loop(*body.promo->active_loop, true);
							}
							promo_sync_typed();
							const int crargs = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, crargs, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_bf(fail_for(cur_ip));
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_reload_loop(*body.promo->active_loop);
							}
							promo_reload_typed();
							append_insn(cr_after);
							continue;
						}
					}
				}
			}
			if (opcode == GDScriptFunction::OPCODE_CALL_RETURN && fast_probe().ok) {
				const int ricount = bcode[cur_ip + 1];
				if (ricount == 1) {
					const int rargc = bcode[cur_ip + 2 + ricount];
					const int rname_idx = cur_ip + 3 + ricount < cur_ip + incr ? bcode[cur_ip + 3 + ricount] : -1;
					const int rarg_word = bcode[cur_ip + 2];
					const int rbase_word = cur_ip + 3 + ricount < cur_ip + incr ? bcode[cur_ip + 3 + ricount + 1] : -1;
					const int rret_word = cur_ip + 4 + ricount < cur_ip + incr ? bcode[cur_ip + 4 + ricount] : -1;
					const int rarg_slot = rarg_word & GDScriptFunction::ADDR_MASK;
					const int rbase_slot = addr_type_of(rbase_word) == GDScriptFunction::ADDR_TYPE_STACK ? (rbase_word & GDScriptFunction::ADDR_MASK) : -1;
					const int rret_slot = addr_type_of(rret_word) == GDScriptFunction::ADDR_TYPE_STACK ? (rret_word & GDScriptFunction::ADDR_MASK) : -1;
					const bool rarg_const_float = addr_type_of(rarg_word) == GDScriptFunction::ADDR_TYPE_CONSTANT && body.fn->_constants_ptr && rarg_slot >= 0 && body.fn->_constant_count > rarg_slot && body.fn->_constants_ptr[rarg_slot].get_type() == Variant::FLOAT;
					const bool rarg_stack = addr_type_of(rarg_word) == GDScriptFunction::ADDR_TYPE_STACK && rarg_slot >= 0 && body.fn->_stack_size > rarg_slot;
					const bool rotated_shape = rargc == 1 && rname_idx >= 0 && body.fn->_global_names_count > rname_idx && body.fn->_global_names_ptr[rname_idx] == StringName("rotated") && rbase_slot >= 0 && body.fn->_stack_size > rbase_slot && rret_slot >= 0 && body.fn->_stack_size > rret_slot && (rarg_const_float || rarg_stack) && !(body.typed_active && (body.typed_slots.has(rbase_slot) || (rarg_stack && body.typed_slots.has(rarg_slot)) || body.typed_slots.has(rret_slot)));
					if (rotated_shape) {
						const FastProbe &probe = fast_probe();
						const int64_t variant_size = int64_t(sizeof(Variant));
						const MIR_label_t fallthrough_label = MIR_new_label(ctx);
						const MIR_label_t after_label = MIR_new_label(ctx);
						pending_after_label = after_label;
						const MIR_reg_t stack_reg8 = ensure_stack();
						int rtype_arg = 0;
						const MIR_reg_t preg_arg = rarg_stack ? promo_reg_for(rarg_slot, rtype_arg) : MIR_reg_t(0);
						if (preg_arg) {
							emit_promo_store(rarg_slot, preg_arg, rtype_arg, stack_reg8);
						}
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(rbase_slot) * variant_size + int64_t(probe.type_off), stack_reg8, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fallthrough_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR2))));
						if (rarg_stack) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(rarg_slot) * variant_size + int64_t(probe.type_off), stack_reg8, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fallthrough_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
						}
						emit_ptr_compute(rret_word, build->ia_reg, fallthrough_label);
						emit_ptr_compute(rbase_word, build->ib_reg, fallthrough_label);
						if (rarg_const_float) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(rarg_slot) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(rarg_slot) * variant_size + int64_t(probe.float_data_off), stack_reg8, 0, MIR_scale_t(1))));
						}
						emit_vec2_rotated_call(build->ia_reg, build->ib_reg, build->da_reg);
						append_insn(MIR_new_insn(ctx, MIR_BF, MIR_new_label_op(ctx, fallthrough_label), MIR_new_reg_op(ctx, build->tag_reg)));
						emit_jmp(after_label);
						append_insn(fallthrough_label);
					}
				}
			}
			if (opcode == GDScriptFunction::OPCODE_CALL_BUILTIN_TYPE_VALIDATED && fast_probe().ok && !body.unbox_active) {
				const int bcount = bcode[cur_ip + 1];
				if (bcount >= 2 && cur_ip + 5 + (bcount - 2) < body.fn->_code_size) {
					const int b_argc = bcount - 2;
					const int b_argc_word = bcode[cur_ip + 2 + bcount];
					const int b_method_idx = bcode[cur_ip + 3 + bcount];
					if (b_argc >= 0 && b_argc <= 4 && b_argc_word == b_argc && b_method_idx >= 0 && body.fn->_builtin_methods_count > b_method_idx && body.fn->_builtin_methods_ptr) {
						const BuiltinMethodSpec *msp = find_builtin_method_spec(body.fn->_builtin_methods_ptr[b_method_idx]);
						if (msp && b_argc >= msp->min_argc && b_argc <= msp->max_argc && (msp->is_static || b_argc <= 3)) {
							const int m_base_word = bcode[cur_ip + 2 + b_argc];
							const int m_ret_word = bcode[cur_ip + 3 + b_argc];
							if (msp->is_static) {
								int sargs[4] = { 0, 0, 0, 0 };
								for (int si = 0; si < b_argc; si++) {
									sargs[si] = bcode[cur_ip + 2 + si];
								}
								if (emit_static_specialized(opcode, cur_ip, incr, m_ret_word, b_argc, sargs, msp)) {
									continue;
								}
							} else {
								int vargs[4] = { 0, 0, 0, 0 };
								for (int vi = 0; vi < b_argc && vi < 4; vi++) {
									vargs[vi] = bcode[cur_ip + 2 + vi];
								}
								if (emit_vector_method_specialized(opcode, cur_ip, incr, m_ret_word, b_argc, vargs, msp)) {
									continue;
								}
							}
							const int m_base_slot = m_base_word & GDScriptFunction::ADDR_MASK;
							const int m_ret_slot = m_ret_word & GDScriptFunction::ADDR_MASK;
							bool m_shape_ok = addr_type_of(m_ret_word) == GDScriptFunction::ADDR_TYPE_STACK && m_ret_slot >= 0 && body.fn->_stack_size > m_ret_slot;
							const int m_base_type = addr_type_of(m_base_word);
							if (m_shape_ok && !msp->is_static) {
								if (m_base_type == GDScriptFunction::ADDR_TYPE_STACK) {
									if (m_base_slot < 0 || body.fn->_stack_size <= m_base_slot) {
										m_shape_ok = false;
									}
								} else if (m_base_type == GDScriptFunction::ADDR_TYPE_CONSTANT) {
									if (!body.fn->_constants_ptr || m_base_slot < 0 || body.fn->_constant_count <= m_base_slot) {
										m_shape_ok = false;
									}
								} else {
									m_shape_ok = false;
								}
							}
							for (int mi = 0; m_shape_ok && b_argc > mi; mi++) {
								const int mw = bcode[cur_ip + 2 + mi];
								const int ms = mw & GDScriptFunction::ADDR_MASK;
								if (addr_type_of(mw) == GDScriptFunction::ADDR_TYPE_STACK) {
									if (ms < 0 || body.fn->_stack_size <= ms) {
										m_shape_ok = false;
									}
								} else if (addr_type_of(mw) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
									if (!body.fn->_constants_ptr || ms < 0 || body.fn->_constant_count <= ms) {
										m_shape_ok = false;
									} else if (msp->scalar_string) {
										const int ak = (msp->arg_kinds >> (2 * mi)) & 3;
										const Variant::Type ct = body.fn->_constants_ptr[ms].get_type();
										if ((ak == MAK_INT && ct != Variant::INT) || (ak == MAK_BOOL && ct != Variant::BOOL)) {
											m_shape_ok = false;
										}
									}
								} else {
									m_shape_ok = false;
								}
							}
							if (m_shape_ok) {
								MIR_item_t m_import = get_direct_import(msp->external);
								if (m_import) {
									const MIR_label_t m_fb = MIR_new_label(ctx);
									const MIR_label_t m_after = MIR_new_label(ctx);
									const MIR_reg_t m_stack = ensure_stack();
									for (int mi = 0; b_argc > mi; mi++) {
										const int mw = bcode[cur_ip + 2 + mi];
										if (addr_type_of(mw) == GDScriptFunction::ADDR_TYPE_STACK) {
											const int ms = mw & GDScriptFunction::ADDR_MASK;
											int mst = 0;
											const MIR_reg_t mpr = promo_reg_for(ms, mst);
											if (mpr) {
												emit_promo_store(ms, mpr, mst, m_stack);
											}
										}
									}
									if (body.typed_active) {
										promo_sync_typed();
									}
									emit_ptr_compute(m_ret_word, build->ia_reg, m_fb);
									if (msp->is_static) {
										if (b_argc >= 4) {
											emit_ptr_compute(bcode[cur_ip + 5], build->ib_reg, m_fb);
										} else {
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
										}
									} else {
										emit_ptr_compute(m_base_word, build->ib_reg, m_fb);
									}
									int mwords[3] = { 0, 0, 0 };
									for (int mi = 0; mi < b_argc && mi < 3; mi++) {
										mwords[mi] = bcode[cur_ip + 2 + mi];
									}
									emit_method_args(msp, b_argc, mwords, build->walk_reg, build->walk_key_reg, build->dict_tmp_reg, m_stack, m_fb);
									append_insn(MIR_new_call_insn(ctx, size_t(8), MIR_new_ref_op(ctx, build->method_proto_item), MIR_new_ref_op(ctx, m_import), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_reg_op(ctx, build->dict_tmp_reg)));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, m_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
									if (body.typed_active) {
										promo_reload_typed();
									}
									emit_jmp(m_after);
									append_insn(m_fb);
									if (body.promo && body.promo->active && body.promo->active_loop) {
										promo_sync_loop(*body.promo->active_loop, true);
									}
									promo_sync_typed();
									const int m_args_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
									emit_dispatch_imm(body.ctx_reg, opcode, m_args_id, cur_ip, 0, 0);
									emit_beq_imm(body.err3_label, 3, build->res_reg);
									emit_bf(fail_for(cur_ip));
									if (body.promo && body.promo->active && body.promo->active_loop) {
										promo_reload_loop(*body.promo->active_loop);
									}
									promo_reload_typed();
									append_insn(m_after);
									continue;
								}
							}
						}
					}
				}
			}
			if (opcode == GDScriptFunction::OPCODE_CALL_BUILTIN_TYPE_VALIDATED && fast_probe().ok && !body.unbox_active) {
				const int gcount = bcode[cur_ip + 1];
				if (gcount >= 2 && cur_ip + 5 + (gcount - 2) < body.fn->_code_size) {
					const int g_argc = gcount - 2;
					const int g_argc_word = bcode[cur_ip + 2 + gcount];
					const int g_method_idx = bcode[cur_ip + 3 + gcount];
					if (g_argc >= 0 && g_argc <= 4 && g_argc_word == g_argc && g_method_idx >= 0 && body.fn->_builtin_methods_count > g_method_idx && body.fn->_builtin_methods_ptr) {
						const Variant::ValidatedBuiltInMethod g_fn = body.fn->_builtin_methods_ptr[g_method_idx];
						if (g_fn && !find_builtin_method_spec(g_fn)) {
							const int g_base_word = bcode[cur_ip + 2 + g_argc];
							const int g_ret_word = bcode[cur_ip + 3 + g_argc];
							const int g_base_slot = g_base_word & GDScriptFunction::ADDR_MASK;
							const int g_ret_slot = g_ret_word & GDScriptFunction::ADDR_MASK;
							bool g_shape_ok = addr_type_of(g_ret_word) == GDScriptFunction::ADDR_TYPE_STACK && g_ret_slot >= 0 && body.fn->_stack_size > g_ret_slot;
							const int g_base_type = addr_type_of(g_base_word);
							if (g_shape_ok) {
								if (g_base_type == GDScriptFunction::ADDR_TYPE_STACK) {
									if (g_base_slot < 0 || body.fn->_stack_size <= g_base_slot) {
										g_shape_ok = false;
									}
								} else if (g_base_type == GDScriptFunction::ADDR_TYPE_CONSTANT) {
									if (!body.fn->_constants_ptr || g_base_slot < 0 || body.fn->_constant_count <= g_base_slot) {
										g_shape_ok = false;
									}
								} else {
									g_shape_ok = false;
								}
							}
							for (int gi = 0; g_shape_ok && g_argc > gi; gi++) {
								const int gw = bcode[cur_ip + 2 + gi];
								const int gs = gw & GDScriptFunction::ADDR_MASK;
								if (addr_type_of(gw) == GDScriptFunction::ADDR_TYPE_STACK) {
									if (gs < 0 || body.fn->_stack_size <= gs) {
										g_shape_ok = false;
									}
								} else if (addr_type_of(gw) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
									if (!body.fn->_constants_ptr || gs < 0 || body.fn->_constant_count <= gs) {
										g_shape_ok = false;
									}
								} else {
									g_shape_ok = false;
								}
							}
							if (g_shape_ok) {
								const MIR_label_t g_fb = MIR_new_label(ctx);
								const MIR_label_t g_after = MIR_new_label(ctx);
								const MIR_reg_t g_stack = ensure_stack();
								for (int gi = 0; g_argc > gi; gi++) {
									const int gw = bcode[cur_ip + 2 + gi];
									if (addr_type_of(gw) == GDScriptFunction::ADDR_TYPE_STACK) {
										const int gs = gw & GDScriptFunction::ADDR_MASK;
										int gst = 0;
										const MIR_reg_t gpr = promo_reg_for(gs, gst);
										if (gpr) {
											emit_promo_store(gs, gpr, gst, g_stack);
										}
									}
								}
								if (body.typed_active) {
									promo_sync_typed();
								}
								emit_ptr_compute(g_ret_word, build->ia_reg, g_fb);
								emit_ptr_compute(g_base_word, build->ib_reg, g_fb);
								MIR_reg_t g_arg_regs[4] = { build->walk_reg, build->walk_key_reg, build->dict_tmp_reg, build->t0_reg };
								for (int gi = 0; gi < 4; gi++) {
									if (gi < g_argc) {
										emit_ptr_compute(bcode[cur_ip + 2 + gi], g_arg_regs[gi], g_fb);
									} else {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, g_arg_regs[gi]), MIR_new_int_op(ctx, 0)));
									}
								}
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_kind_reg), MIR_new_int_op(ctx, int64_t(g_argc))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_magic_reg), MIR_new_int_op(ctx, int64_t(uintptr_t(g_fn)))));
								MIR_item_t g_import = get_direct_import("gdjit_validated_builtin_call");
								append_insn(MIR_new_call_insn(ctx, size_t(11), MIR_new_ref_op(ctx, build->validated_builtin_proto_item), MIR_new_ref_op(ctx, g_import), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_reg_op(ctx, build->t0_reg), MIR_new_reg_op(ctx, build->dict_kind_reg), MIR_new_reg_op(ctx, build->dict_magic_reg)));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, g_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
								if (body.typed_active) {
									promo_reload_typed();
								}
								emit_jmp(g_after);
								append_insn(g_fb);
								if (body.promo && body.promo->active && body.promo->active_loop) {
									promo_sync_loop(*body.promo->active_loop, true);
								}
								promo_sync_typed();
								const int g_args_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
								emit_dispatch_imm(body.ctx_reg, opcode, g_args_id, cur_ip, 0, 0);
								emit_beq_imm(body.err3_label, 3, build->res_reg);
								emit_bf(fail_for(cur_ip));
								if (body.promo && body.promo->active && body.promo->active_loop) {
									promo_reload_loop(*body.promo->active_loop);
								}
								promo_reload_typed();
								append_insn(g_after);
								continue;
							}
						}
					}
				}
			}
			if (opcode == GDScriptFunction::OPCODE_CALL_BUILTIN_STATIC && fast_probe().ok && !body.unbox_active) {
				const int scount = bcode[cur_ip + 1];
				if (scount >= 1 && cur_ip + 5 + scount < body.fn->_code_size) {
					const int s_argc = scount - 1;
					const int s_ret_word = bcode[cur_ip + 2 + s_argc];
					const int s_type = bcode[cur_ip + 3 + s_argc];
					const int s_name_idx = bcode[cur_ip + 4 + s_argc];
					const int s_argc_word = bcode[cur_ip + 5 + s_argc];
					if (s_argc >= 0 && s_argc <= 4 && s_argc_word == s_argc && s_type >= 0 && s_type < Variant::VARIANT_MAX && s_name_idx >= 0 && s_name_idx < body.fn->_global_names_count && body.fn->_global_names_ptr) {
						const BuiltinMethodSpec *ssp = find_static_method_spec(Variant::Type(s_type), body.fn->_global_names_ptr[s_name_idx]);
						if (ssp && s_argc >= ssp->min_argc && s_argc <= ssp->max_argc) {
							int sargs[4] = { 0, 0, 0, 0 };
							for (int si = 0; si < s_argc; si++) {
								sargs[si] = bcode[cur_ip + 2 + si];
							}
							if (emit_static_specialized(opcode, cur_ip, incr, s_ret_word, s_argc, sargs, ssp)) {
								continue;
							}
							const int s_ret_slot = s_ret_word & GDScriptFunction::ADDR_MASK;
							bool s_shape_ok = addr_type_of(s_ret_word) == GDScriptFunction::ADDR_TYPE_STACK && s_ret_slot >= 0 && body.fn->_stack_size > s_ret_slot;
							for (int si = 0; s_shape_ok && s_argc > si; si++) {
								const int sw = bcode[cur_ip + 2 + si];
								const int ss = sw & GDScriptFunction::ADDR_MASK;
								if (addr_type_of(sw) == GDScriptFunction::ADDR_TYPE_STACK) {
									if (ss < 0 || body.fn->_stack_size <= ss) {
										s_shape_ok = false;
									}
								} else if (addr_type_of(sw) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
									if (!body.fn->_constants_ptr || ss < 0 || body.fn->_constant_count <= ss) {
										s_shape_ok = false;
									}
								} else {
									s_shape_ok = false;
								}
							}
							if (s_shape_ok) {
								const MIR_label_t s_fb = MIR_new_label(ctx);
								const MIR_label_t s_after = MIR_new_label(ctx);
								const MIR_reg_t s_stack = ensure_stack();
								for (int si = 0; s_argc > si; si++) {
									const int sw = bcode[cur_ip + 2 + si];
									if (addr_type_of(sw) == GDScriptFunction::ADDR_TYPE_STACK) {
										const int ss = sw & GDScriptFunction::ADDR_MASK;
										int st = 0;
										const MIR_reg_t spr = promo_reg_for(ss, st);
										if (spr) {
											emit_promo_store(ss, spr, st, s_stack);
										}
									}
								}
								if (body.typed_active) {
									promo_sync_typed();
								}
								emit_ptr_compute(s_ret_word, build->ia_reg, s_fb);
								if (s_argc >= 4) {
									emit_ptr_compute(bcode[cur_ip + 5], build->ib_reg, s_fb);
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ib_reg), MIR_new_int_op(ctx, 0)));
								}
								if (s_argc >= 1) {
									emit_ptr_compute(bcode[cur_ip + 2], build->walk_reg, s_fb);
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
								}
								if (s_argc >= 2) {
									emit_ptr_compute(bcode[cur_ip + 3], build->walk_key_reg, s_fb);
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_int_op(ctx, 0)));
								}
								if (s_argc >= 3) {
									emit_ptr_compute(bcode[cur_ip + 4], build->dict_tmp_reg, s_fb);
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->dict_tmp_reg), MIR_new_int_op(ctx, 0)));
								}
								MIR_item_t s_import = get_direct_import(ssp->external);
								append_insn(MIR_new_call_insn(ctx, size_t(8), MIR_new_ref_op(ctx, build->method_proto_item), MIR_new_ref_op(ctx, s_import), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->walk_key_reg), MIR_new_reg_op(ctx, build->dict_tmp_reg)));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, s_fb), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
								if (body.typed_active) {
									promo_reload_typed();
								}
								emit_jmp(s_after);
								append_insn(s_fb);
								if (body.promo && body.promo->active && body.promo->active_loop) {
									promo_sync_loop(*body.promo->active_loop, true);
								}
								promo_sync_typed();
								const int s_args_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
								emit_dispatch_imm(body.ctx_reg, opcode, s_args_id, cur_ip, 0, 0);
								emit_beq_imm(body.err3_label, 3, build->res_reg);
								emit_bf(fail_for(cur_ip));
								if (body.promo && body.promo->active && body.promo->active_loop) {
									promo_reload_loop(*body.promo->active_loop);
								}
								promo_reload_typed();
								append_insn(s_after);
								continue;
							}
						}
					}
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_CALL_UTILITY_VALIDATED || opcode == GDScriptFunction::OPCODE_CALL_UTILITY) && fast_probe().ok) {
				const int ucount = bcode[cur_ip + 1];
				if (ucount >= 1) {
					const int u_argc = ucount - 1;
					const int u_argc_word = bcode[cur_ip + 2 + ucount];
					const int u_id = bcode[cur_ip + 3 + ucount];
					const UtilityFastSpec *uspec = nullptr;
					bool u_is_str = false;
					if (u_argc_word == u_argc && u_argc >= 0 && u_argc <= 5) {
						if (opcode == GDScriptFunction::OPCODE_CALL_UTILITY_VALIDATED && body.fn->_utilities_ptr && u_id >= 0 && u_id < body.fn->_utilities_count) {
							uspec = find_utility_spec_by_validated(body.fn->_utilities_ptr[u_id]);
						} else if (opcode == GDScriptFunction::OPCODE_CALL_UTILITY && body.fn->_global_names_ptr && u_id >= 0 && u_id < body.fn->_global_names_count) {
							const StringName &uname = body.fn->_global_names_ptr[u_id];
							if (uname == StringName("str") && u_argc == 1) {
								u_is_str = true;
							} else {
								uspec = find_utility_spec_by_name(uname);
							}
						}
						if (uspec && uspec->argc != u_argc) {
							uspec = nullptr;
						}
					}
					if (uspec || u_is_str) {
						const int u_dst_word = bcode[cur_ip + 1 + ucount];
						const int u_dst_slot = addr_type_of(u_dst_word) == GDScriptFunction::ADDR_TYPE_STACK ? (u_dst_word & GDScriptFunction::ADDR_MASK) : -1;
						bool u_shape_ok = u_dst_slot >= 0 && body.fn->_stack_size > u_dst_slot;
						int u_tmp = 0;
						if (u_shape_ok && (promo_reg_for(u_dst_slot, u_tmp) || (body.typed_active && body.typed_slots.has(u_dst_slot)))) {
							u_shape_ok = false;
						}
						for (int ui = 0; u_shape_ok && u_argc > ui; ui++) {
							const int uw = bcode[cur_ip + 2 + ui];
							if (addr_type_of(uw) == GDScriptFunction::ADDR_TYPE_STACK) {
								const int usl = uw & GDScriptFunction::ADDR_MASK;
								if (usl < 0 || body.fn->_stack_size <= usl || (body.typed_active && body.typed_slots.has(usl))) {
									u_shape_ok = false;
								}
							} else if (addr_type_of(uw) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
								const int uci = uw & GDScriptFunction::ADDR_MASK;
								if (!body.fn->_constants_ptr || uci < 0 || body.fn->_constant_count <= uci) {
									u_shape_ok = false;
								}
							} else {
								u_shape_ok = false;
							}
						}
						if (u_shape_ok && uspec) {
							bool u_inline_const_int = true;
							bool u_scalar_consts_ok = true;
							for (int ui = 0; ui < u_argc; ui++) {
								const int uw = bcode[cur_ip + 2 + ui];
								if (addr_type_of(uw) != GDScriptFunction::ADDR_TYPE_CONSTANT) {
									continue;
								}
								const Variant::Type vt = body.fn->_constants_ptr[uw & GDScriptFunction::ADDR_MASK].get_type();
								if (vt != Variant::INT) {
									u_inline_const_int = false;
								}
								bool want_int = false;
								switch (uspec->input) {
									case US_I:
									case US_II:
									case US_III:
										want_int = true;
										break;
									case US_DI:
										want_int = ui == 1;
										break;
									default:
										break;
								}
								if (want_int ? vt != Variant::INT : (vt != Variant::INT && vt != Variant::FLOAT)) {
									u_scalar_consts_ok = false;
								}
							}
							const bool u_is_poly = uspec->ret == UR_POLY;
							if (!u_is_poly && !u_scalar_consts_ok) {
								uspec = nullptr;
							} else if (uspec->inline_op != UI_NONE && !u_inline_const_int && !u_is_poly) {
								uspec = nullptr;
							}
						}
						if (u_shape_ok && (uspec || u_is_str)) {
							const MIR_label_t u_fallback = MIR_new_label(ctx);
							const MIR_label_t u_after = MIR_new_label(ctx);
							const MIR_reg_t u_stack = ensure_stack();
							for (int ui = 0; u_argc > ui; ui++) {
								const int uw = bcode[cur_ip + 2 + ui];
								if (addr_type_of(uw) == GDScriptFunction::ADDR_TYPE_STACK) {
									const int usl = uw & GDScriptFunction::ADDR_MASK;
									int utype = 0;
									const MIR_reg_t upreg = promo_reg_for(usl, utype);
									if (upreg) {
										emit_promo_store(usl, upreg, utype, u_stack);
									}
								}
							}
							const FastProbe &u_probe = fast_probe();
							const int64_t u_vs = int64_t(sizeof(Variant));
							const auto u_emit_dst_trivial_guard = [&](MIR_label_t p_fail) {
								if (promo_slot_safe_at(cur_ip, u_dst_slot)) {
									return;
								}
								const MIR_label_t dst_ok = MIR_new_label(ctx);
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(u_dst_slot) * u_vs + int64_t(u_probe.type_off), u_stack, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
								emit_jmp(p_fail);
								append_insn(dst_ok);
							};
							const auto u_store_int_result = [&](Variant::Type p_tag) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(u_dst_slot) * u_vs + int64_t(u_probe.type_off), u_stack, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(p_tag))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(u_dst_slot) * u_vs + int64_t(u_probe.int_data_off), u_stack, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->walk_reg)));
							};
							const auto u_store_float_result = [&](MIR_reg_t p_reg) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(u_dst_slot) * u_vs + int64_t(u_probe.type_off), u_stack, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
								append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(u_dst_slot) * u_vs + int64_t(u_probe.float_data_off), u_stack, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, p_reg)));
							};
							if (u_is_str) {
								emit_ptr_compute(u_dst_word, build->t1_reg, u_fallback);
								emit_ptr_compute(bcode[cur_ip + 2], build->ia_reg, u_fallback);
								append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->vassign_proto_item), MIR_new_ref_op(ctx, build->str_value_import_item), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->ia_reg)));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, u_fallback), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
								emit_jmp(u_after);
							} else {
								const bool u_is_poly = uspec->ret == UR_POLY;
								const bool u_inline_const_ok = [&]() {
									for (int ui = 0; ui < u_argc; ui++) {
										const int uw = bcode[cur_ip + 2 + ui];
										if (addr_type_of(uw) == GDScriptFunction::ADDR_TYPE_CONSTANT && body.fn->_constants_ptr[uw & GDScriptFunction::ADDR_MASK].get_type() != Variant::INT) {
											return false;
										}
									}
									return true;
								}();
								const bool u_emit_inline = uspec->inline_op != UI_NONE && u_inline_const_ok;
								const auto u_load_int_arg = [&](int p_ai, MIR_reg_t p_reg, MIR_label_t p_fail) {
									const int uw = bcode[cur_ip + 2 + p_ai];
									const int usl = uw & GDScriptFunction::ADDR_MASK;
									if (addr_type_of(uw) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_reg), MIR_new_int_op(ctx, int64_t(body.fn->_constants_ptr[usl]))));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(usl) * u_vs + int64_t(u_probe.type_off), u_stack, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, p_fail), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(usl) * u_vs + int64_t(u_probe.int_data_off), u_stack, 0, MIR_scale_t(1))));
									}
								};
								const auto u_load_double_arg = [&](int p_ai, MIR_reg_t p_dreg, MIR_label_t p_fail) {
									const int uw = bcode[cur_ip + 2 + p_ai];
									const int usl = uw & GDScriptFunction::ADDR_MASK;
									if (addr_type_of(uw) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
										const Variant &cv = body.fn->_constants_ptr[usl];
										const double dv = cv.get_type() == Variant::INT ? double(int64_t(cv)) : double(cv);
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dreg), MIR_new_double_op(ctx, dv)));
									} else {
										const MIR_label_t dbl = MIR_new_label(ctx);
										const MIR_label_t done = MIR_new_label(ctx);
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(usl) * u_vs + int64_t(u_probe.type_off), u_stack, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dbl), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
										append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, p_fail), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(usl) * u_vs + int64_t(u_probe.int_data_off), u_stack, 0, MIR_scale_t(1))));
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, p_dreg), MIR_new_reg_op(ctx, build->walk_reg)));
										emit_jmp(done);
										append_insn(dbl);
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_dreg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(usl) * u_vs + int64_t(u_probe.float_data_off), u_stack, 0, MIR_scale_t(1))));
										append_insn(done);
									}
								};
								const auto u_emit_util_call = [&](MIR_item_t p_proto, MIR_item_t p_import, MIR_reg_t p_res, const MIR_reg_t *p_regs, int p_n) {
									switch (p_n) {
										case 0:
											append_insn(MIR_new_call_insn(ctx, size_t(3), MIR_new_ref_op(ctx, p_proto), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, p_res)));
											break;
										case 1:
											append_insn(MIR_new_call_insn(ctx, size_t(4), MIR_new_ref_op(ctx, p_proto), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, p_res), MIR_new_reg_op(ctx, p_regs[0])));
											break;
										case 2:
											append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, p_proto), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, p_res), MIR_new_reg_op(ctx, p_regs[0]), MIR_new_reg_op(ctx, p_regs[1])));
											break;
										case 3:
											append_insn(MIR_new_call_insn(ctx, size_t(6), MIR_new_ref_op(ctx, p_proto), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, p_res), MIR_new_reg_op(ctx, p_regs[0]), MIR_new_reg_op(ctx, p_regs[1]), MIR_new_reg_op(ctx, p_regs[2])));
											break;
										case 4:
											append_insn(MIR_new_call_insn(ctx, size_t(7), MIR_new_ref_op(ctx, p_proto), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, p_res), MIR_new_reg_op(ctx, p_regs[0]), MIR_new_reg_op(ctx, p_regs[1]), MIR_new_reg_op(ctx, p_regs[2]), MIR_new_reg_op(ctx, p_regs[3])));
											break;
										case 5:
											append_insn(MIR_new_call_insn(ctx, size_t(8), MIR_new_ref_op(ctx, p_proto), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, p_res), MIR_new_reg_op(ctx, p_regs[0]), MIR_new_reg_op(ctx, p_regs[1]), MIR_new_reg_op(ctx, p_regs[2]), MIR_new_reg_op(ctx, p_regs[3]), MIR_new_reg_op(ctx, p_regs[4])));
											break;
										default:
											break;
									}
								};
								const auto u_emit_poly_call = [&](MIR_item_t p_import, int p_pargc) {
									emit_ptr_compute(u_dst_word, build->ia_reg, u_fallback);
									emit_ptr_compute(bcode[cur_ip + 2], build->ib_reg, u_fallback);
									for (int pi = 1; pi < p_pargc; pi++) {
										emit_ptr_compute(bcode[cur_ip + 2 + pi], pi == 1 ? build->t1_reg : build->t0_reg, u_fallback);
									}
									if (p_pargc == 1) {
										append_insn(MIR_new_call_insn(ctx, size_t(5), MIR_new_ref_op(ctx, build->util_proto_poly1_i), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
									} else {
										append_insn(MIR_new_call_insn(ctx, size_t(7), MIR_new_ref_op(ctx, build->util_proto_poly3_i), MIR_new_ref_op(ctx, p_import), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg), MIR_new_reg_op(ctx, build->t1_reg), MIR_new_reg_op(ctx, build->t0_reg)));
									}
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, u_fallback), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
									emit_jmp(u_after);
								};
								const String u_ext_name = String("gdjit_util_") + uspec->name;
								MIR_item_t u_import = get_direct_import(u_ext_name.utf8().get_data());
								if (u_emit_inline) {
									const MIR_label_t u_inline_fail = u_is_poly ? MIR_new_label(ctx) : u_fallback;
									u_emit_dst_trivial_guard(u_fallback);
									u_load_int_arg(0, build->ia_reg, u_inline_fail);
									if (u_argc >= 2) {
										u_load_int_arg(1, build->ib_reg, u_inline_fail);
									}
									if (u_argc >= 3) {
										u_load_int_arg(2, build->t0_reg, u_inline_fail);
									}
									switch (uspec->inline_op) {
										case UI_ABS: {
											const MIR_label_t u_done = MIR_new_label(ctx);
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ia_reg)));
											append_insn(MIR_new_insn(ctx, MIR_BGT, MIR_new_label_op(ctx, u_done), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
											append_insn(MIR_new_insn(ctx, MIR_NEG, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->walk_reg)));
											append_insn(u_done);
										} break;
										case UI_SIGN: {
											const MIR_label_t u_pos = MIR_new_label(ctx);
											const MIR_label_t u_neg = MIR_new_label(ctx);
											const MIR_label_t u_done = MIR_new_label(ctx);
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 0)));
											append_insn(MIR_new_insn(ctx, MIR_BGT, MIR_new_label_op(ctx, u_pos), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 0)));
											append_insn(MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, u_neg), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, 0)));
											emit_jmp(u_done);
											append_insn(u_pos);
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, 1)));
											emit_jmp(u_done);
											append_insn(u_neg);
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_int_op(ctx, -1)));
											append_insn(u_done);
										} break;
										case UI_MINI:
										case UI_MAXI: {
											const MIR_label_t u_done = MIR_new_label(ctx);
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ia_reg)));
											append_insn(MIR_new_insn(ctx, uspec->inline_op == UI_MINI ? MIR_BLE : MIR_BGE, MIR_new_label_op(ctx, u_done), MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->ib_reg)));
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ib_reg)));
											append_insn(u_done);
										} break;
										case UI_CLAMPI: {
											const MIR_label_t u_lo = MIR_new_label(ctx);
											const MIR_label_t u_done = MIR_new_label(ctx);
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ia_reg)));
											append_insn(MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, u_lo), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ib_reg)));
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->ib_reg)));
											emit_jmp(u_done);
											append_insn(u_lo);
											append_insn(MIR_new_insn(ctx, MIR_BLE, MIR_new_label_op(ctx, u_done), MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->t0_reg)));
											append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->walk_reg), MIR_new_reg_op(ctx, build->t0_reg)));
											append_insn(u_done);
										} break;
										default:
											break;
									}
									u_store_int_result(Variant::INT);
									emit_jmp(u_after);
									if (u_is_poly) {
										append_insn(u_inline_fail);
										u_emit_poly_call(u_import, u_argc);
									}
								} else if (u_is_poly) {
									u_emit_poly_call(u_import, u_argc);
								} else {
									u_emit_dst_trivial_guard(u_fallback);
									MIR_item_t u_proto = nullptr;
									MIR_reg_t u_call_regs[5] = { 0, 0, 0, 0, 0 };
									int u_call_args = 0;
									switch (uspec->input) {
										case US_NONE:
											u_proto = uspec->ret == UR_FLOAT ? build->util_proto_none_d : build->util_proto_none_i;
											break;
										case US_D:
											u_load_double_arg(0, build->da_reg, u_fallback);
											u_proto = uspec->ret == UR_FLOAT ? build->util_proto_d_d : build->util_proto_d_i;
											u_call_regs[0] = build->da_reg;
											u_call_args = 1;
											break;
										case US_DD:
											u_load_double_arg(0, build->da_reg, u_fallback);
											u_load_double_arg(1, build->db_reg, u_fallback);
											u_proto = uspec->ret == UR_FLOAT ? build->util_proto_dd_d : build->util_proto_dd_i;
											u_call_regs[0] = build->da_reg;
											u_call_regs[1] = build->db_reg;
											u_call_args = 2;
											break;
										case US_DDD:
											u_load_double_arg(0, build->da_reg, u_fallback);
											u_load_double_arg(1, build->db_reg, u_fallback);
											u_load_double_arg(2, build->dc_reg, u_fallback);
											u_proto = build->util_proto_ddd_d;
											u_call_regs[0] = build->da_reg;
											u_call_regs[1] = build->db_reg;
											u_call_regs[2] = build->dc_reg;
											u_call_args = 3;
											break;
										case US_D5:
											u_load_double_arg(0, build->da_reg, u_fallback);
											u_load_double_arg(1, build->db_reg, u_fallback);
											u_load_double_arg(2, build->dc_reg, u_fallback);
											u_load_double_arg(3, build->dd_reg, u_fallback);
											u_load_double_arg(4, build->de_reg, u_fallback);
											u_proto = build->util_proto_d5_d;
											u_call_regs[0] = build->da_reg;
											u_call_regs[1] = build->db_reg;
											u_call_regs[2] = build->dc_reg;
											u_call_regs[3] = build->dd_reg;
											u_call_regs[4] = build->de_reg;
											u_call_args = 5;
											break;
										case US_I:
											u_load_int_arg(0, build->ia_reg, u_fallback);
											u_proto = build->util_proto_i_i;
											u_call_regs[0] = build->ia_reg;
											u_call_args = 1;
											break;
										case US_II:
											u_load_int_arg(0, build->ia_reg, u_fallback);
											u_load_int_arg(1, build->ib_reg, u_fallback);
											u_proto = build->util_proto_ii_i;
											u_call_regs[0] = build->ia_reg;
											u_call_regs[1] = build->ib_reg;
											u_call_args = 2;
											break;
										case US_III:
											u_load_int_arg(0, build->ia_reg, u_fallback);
											u_load_int_arg(1, build->ib_reg, u_fallback);
											u_load_int_arg(2, build->t0_reg, u_fallback);
											u_proto = build->util_proto_iii_i;
											u_call_regs[0] = build->ia_reg;
											u_call_regs[1] = build->ib_reg;
											u_call_regs[2] = build->t0_reg;
											u_call_args = 3;
											break;
										case US_DI:
											u_load_double_arg(0, build->da_reg, u_fallback);
											u_load_int_arg(1, build->ia_reg, u_fallback);
											u_proto = build->util_proto_di_i;
											u_call_regs[0] = build->da_reg;
											u_call_regs[1] = build->ia_reg;
											u_call_args = 2;
											break;
										default:
											break;
									}
									if (u_proto) {
										const MIR_reg_t u_res = uspec->ret == UR_FLOAT ? build->df_reg : build->walk_reg;
										u_emit_util_call(u_proto, u_import, u_res, u_call_regs, u_call_args);
										if (uspec->ret == UR_FLOAT) {
											u_store_float_result(u_res);
										} else {
											u_store_int_result(uspec->ret == UR_BOOL ? Variant::BOOL : Variant::INT);
										}
										emit_jmp(u_after);
									}
								}
							}
							append_insn(u_fallback);
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_sync_loop(*body.promo->active_loop, true);
							}
							promo_sync_typed();
							const int u_args_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, u_args_id, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_bf(fail_for(cur_ip));
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_reload_loop(*body.promo->active_loop);
							}
							promo_reload_typed();
							append_insn(u_after);
							continue;
						}
					}
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_CONSTRUCT || opcode == GDScriptFunction::OPCODE_CONSTRUCT_VALIDATED) && fast_probe().ok) {
				{
					const int cic = bcode[cur_ip + 1];
					if (cic >= 0 && cur_ip + incr > cur_ip + 3 + cic) {
						const int cargcw = bcode[cur_ip + 2 + cic];
						Variant::Type cvt = Variant::NIL;
						if (cargcw == 1) {
							if (opcode == GDScriptFunction::OPCODE_CONSTRUCT) {
								const int tw = bcode[cur_ip + 3 + cic];
								if (tw == int(Variant::INT) || tw == int(Variant::FLOAT)) {
									cvt = Variant::Type(tw);
								}
							} else if (body.fn->_constructors_count > 0 && body.fn->_constructors_ptr) {
								const int cidx = bcode[cur_ip + 3 + cic];
								if (cidx >= 0 && cidx < body.fn->_constructors_count) {
									const Variant::Type opts[2] = { Variant::INT, Variant::FLOAT };
									for (int oi = 0; oi < 2 && cvt == Variant::NIL; oi++) {
										for (int ci2 = 0; ci2 < Variant::get_constructor_count(opts[oi]); ci2++) {
											if (Variant::get_constructor_argument_count(opts[oi], ci2) == 1 && Variant::get_validated_constructor(opts[oi], ci2) == body.fn->_constructors_ptr[cidx]) {
												cvt = opts[oi];
												break;
											}
										}
									}
								}
							}
						}
						const int csrc_word = bcode[cur_ip + 2];
						const int csrc_slot = csrc_word & GDScriptFunction::ADDR_MASK;
						const int cdst_word_s = bcode[cur_ip + 1 + cic];
						const int cdst_slot_s = cdst_word_s & GDScriptFunction::ADDR_MASK;
						const bool csrc_const = addr_type_of(csrc_word) == GDScriptFunction::ADDR_TYPE_CONSTANT;
						const bool csrc_stack = addr_type_of(csrc_word) == GDScriptFunction::ADDR_TYPE_STACK && csrc_slot >= 0 && body.fn->_stack_size > csrc_slot;
						bool cshape_ok = cvt == Variant::INT || cvt == Variant::FLOAT;
						cshape_ok = cshape_ok && addr_type_of(cdst_word_s) == GDScriptFunction::ADDR_TYPE_STACK && cdst_slot_s >= 0 && body.fn->_stack_size > cdst_slot_s;
						const Variant::Type csrc_const_type = csrc_const && body.fn->_constants_ptr && csrc_slot >= 0 && body.fn->_constant_count > csrc_slot ? body.fn->_constants_ptr[csrc_slot].get_type() : Variant::NIL;
						const bool csrc_const_numeric = csrc_const && (csrc_const_type == Variant::INT || csrc_const_type == Variant::FLOAT || (cvt == Variant::INT && csrc_const_type == Variant::BOOL));
						if (cshape_ok && (csrc_stack || csrc_const_numeric)) {
							if (csrc_stack) {
								if (body.typed_active && body.typed_slots.has(csrc_slot)) {
									cshape_ok = false;
								}
							}
							if (cshape_ok) {
								int ctmp = 0;
								if (promo_reg_for(cdst_slot_s, ctmp) || (body.typed_active && body.typed_slots.has(cdst_slot_s))) {
									cshape_ok = false;
								}
							}
						} else {
							cshape_ok = false;
						}
						if (cshape_ok) {
							const FastProbe &cprobe = fast_probe();
							const int64_t cvs = int64_t(sizeof(Variant));
							const MIR_label_t c_fallback = MIR_new_label(ctx);
							const MIR_label_t c_after = MIR_new_label(ctx);
							const MIR_reg_t c_stack = ensure_stack();
							if (!promo_slot_safe_at(cur_ip, cdst_slot_s)) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(cdst_slot_s) * cvs + int64_t(cprobe.type_off), c_stack, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, c_fallback), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, c_fallback), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, c_fallback), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
								append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, c_fallback), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
								emit_jmp(c_fallback);
							}
							const auto c_store_int = [&](MIR_reg_t p_reg) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(cdst_slot_s) * cvs + int64_t(cprobe.type_off), c_stack, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::INT))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(cdst_slot_s) * cvs + int64_t(cprobe.int_data_off), c_stack, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, p_reg)));
							};
							const auto c_store_float = [&](MIR_reg_t p_reg) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(cdst_slot_s) * cvs + int64_t(cprobe.type_off), c_stack, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
								append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(cdst_slot_s) * cvs + int64_t(cprobe.float_data_off), c_stack, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, p_reg)));
							};
							if (csrc_const) {
								const Variant::Type st = body.fn->_constants_ptr[csrc_slot].get_type();
								if (st == Variant::INT) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(body.fn->_constants_ptr[csrc_slot]))));
									if (cvt == Variant::INT) {
										c_store_int(build->ia_reg);
									} else {
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->ia_reg)));
										c_store_float(build->da_reg);
									}
								} else if (st == Variant::BOOL && cvt == Variant::INT) {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, bool(body.fn->_constants_ptr[csrc_slot]) ? 1 : 0)));
									c_store_int(build->ia_reg);
								} else {
									const double cv = double(body.fn->_constants_ptr[csrc_slot]);
									if (cvt == Variant::FLOAT) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_double_op(ctx, cv)));
										c_store_float(build->da_reg);
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_double_op(ctx, cv)));
										append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->da_reg)));
										c_store_int(build->ia_reg);
									}
								}
							} else {
								const int csrc_known_type = body.promo && body.promo->active && body.promo->active_loop ? promo_slot_type_at(cur_ip, csrc_slot) : 0;
								int csrc_promo_type = 0;
								const MIR_reg_t csrc_promoreg = csrc_stack ? promo_reg_for(csrc_slot, csrc_promo_type) : MIR_reg_t(0);
								if (csrc_known_type == 1) {
									if (csrc_promoreg) {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, csrc_promoreg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(csrc_slot) * cvs + int64_t(cprobe.int_data_off), c_stack, 0, MIR_scale_t(1))));
									}
									if (cvt == Variant::INT) {
										c_store_int(build->ia_reg);
									} else {
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->ia_reg)));
										c_store_float(build->da_reg);
									}
								} else if (csrc_known_type == 2) {
									if (csrc_promoreg) {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, csrc_promoreg)));
									} else {
										append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(csrc_slot) * cvs + int64_t(cprobe.float_data_off), c_stack, 0, MIR_scale_t(1))));
									}
									if (cvt == Variant::FLOAT) {
										c_store_float(build->da_reg);
									} else {
										append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->da_reg)));
										c_store_int(build->ia_reg);
									}
								} else {
									if (csrc_promoreg) {
										emit_promo_store(csrc_slot, csrc_promoreg, csrc_promo_type, c_stack);
									}
									const MIR_label_t c_src_int = MIR_new_label(ctx);
									const MIR_label_t c_src_bool = MIR_new_label(ctx);
									const bool csrc_allow_bool = cvt == Variant::INT;
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(csrc_slot) * cvs + int64_t(cprobe.type_off), c_stack, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, c_src_int), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									if (csrc_allow_bool) {
										append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, c_src_bool), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
									}
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, c_fallback), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(csrc_slot) * cvs + int64_t(cprobe.float_data_off), c_stack, 0, MIR_scale_t(1))));
									if (cvt == Variant::FLOAT) {
										c_store_float(build->da_reg);
									} else {
										append_insn(MIR_new_insn(ctx, MIR_D2I, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_reg_op(ctx, build->da_reg)));
										c_store_int(build->ia_reg);
									}
									emit_jmp(c_after);
									append_insn(c_src_int);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(csrc_slot) * cvs + int64_t(cprobe.int_data_off), c_stack, 0, MIR_scale_t(1))));
									if (cvt == Variant::INT) {
										c_store_int(build->ia_reg);
									} else {
										append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->ia_reg)));
										c_store_float(build->da_reg);
									}
									if (csrc_allow_bool) {
										emit_jmp(c_after);
										append_insn(c_src_bool);
										append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(csrc_slot) * cvs + int64_t(cprobe.int_data_off), c_stack, 0, MIR_scale_t(1))));
										c_store_int(build->ia_reg);
									}
								}
							}
							emit_jmp(c_after);
							append_insn(c_fallback);
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_sync_loop(*body.promo->active_loop, true);
							}
							promo_sync_typed();
							const int cargs_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
							emit_dispatch_imm(body.ctx_reg, opcode, cargs_id, cur_ip, 0, 0);
							emit_beq_imm(body.err3_label, 3, build->res_reg);
							emit_bf(fail_for(cur_ip));
							if (body.promo && body.promo->active && body.promo->active_loop) {
								promo_reload_loop(*body.promo->active_loop);
							}
							promo_reload_typed();
							append_insn(c_after);
							continue;
						}
					}
				}
				const int cic = bcode[cur_ip + 1];
				Variant::Type cvt = Variant::NIL;
				int cnatc = -1;
				if (cic >= 0 && cur_ip + incr > cur_ip + 3 + cic) {
					const int cargcw = bcode[cur_ip + 2 + cic];
					if (opcode == GDScriptFunction::OPCODE_CONSTRUCT) {
						const int tw = bcode[cur_ip + 3 + cic];
						if ((tw == int(Variant::VECTOR2) || tw == int(Variant::VECTOR3) || tw == int(Variant::VECTOR4) || tw == int(Variant::COLOR)) && cargcw >= 0) {
							cvt = Variant::Type(tw);
							cnatc = cargcw;
						}
					} else {
						const int cidx = bcode[cur_ip + 3 + cic];
						if (cidx >= 0 && body.fn->_constructors_count > cidx && body.fn->_constructors_ptr) {
							const Variant::Type vts[4] = { Variant::VECTOR2, Variant::VECTOR3, Variant::VECTOR4, Variant::COLOR };
							for (int ti2 = 0; 4 > ti2; ti2++) {
								for (int ci2 = 0; Variant::get_constructor_count(vts[ti2]) > ci2; ci2++) {
									if (Variant::get_validated_constructor(vts[ti2], ci2) == body.fn->_constructors_ptr[cidx] && cargcw == Variant::get_constructor_argument_count(vts[ti2], ci2)) {
										cvt = vts[ti2];
										cnatc = cargcw;
									}
								}
							}
						}
					}
				}
				const int cncomp = cvt == Variant::VECTOR2 ? 2 : cvt == Variant::VECTOR3 ? 3
						: (cvt == Variant::VECTOR4 || cvt == Variant::COLOR)			 ? 4
																						 : 0;
				const int cdst_word = cnatc >= 0 && cic > cnatc ? bcode[cur_ip + 2 + cnatc] : -1;
				const int cdst_slot = addr_type_of(cdst_word) == GDScriptFunction::ADDR_TYPE_STACK ? (cdst_word & GDScriptFunction::ADDR_MASK) : -1;
				const bool c_nargs_ok = cnatc == 0 || cnatc == 1 || cnatc == cncomp || (cvt == Variant::COLOR && cnatc == 3);
				bool cargs_ok = cnatc >= 0 && cdst_slot >= 0 && body.fn->_stack_size > cdst_slot && c_nargs_ok;
				for (int ai = 0; cargs_ok && cnatc > ai; ai++) {
					const int w = bcode[cur_ip + 2 + ai];
					const int wt = addr_type_of(w);
					if (wt == GDScriptFunction::ADDR_TYPE_STACK) {
						const int sl = w & GDScriptFunction::ADDR_MASK;
						if (0 > sl || sl >= body.fn->_stack_size) {
							cargs_ok = false;
						}
					} else if (wt == GDScriptFunction::ADDR_TYPE_CONSTANT) {
						const int cix = w & GDScriptFunction::ADDR_MASK;
						if (!body.fn->_constants_ptr || 0 > cix || cix >= body.fn->_constant_count) {
							cargs_ok = false;
						} else {
							const Variant::Type ct = body.fn->_constants_ptr[cix].get_type();
							if (cnatc == 1) {
								if (ct != cvt) {
									cargs_ok = false;
								}
							} else if (ct != Variant::INT && ct != Variant::FLOAT) {
								cargs_ok = false;
							}
						}
					} else {
						cargs_ok = false;
					}
				}
				if (cargs_ok) {
					const FastProbe &probe = fast_probe();
					const int64_t variant_size = int64_t(sizeof(Variant));
					const MIR_label_t fallthrough_label = MIR_new_label(ctx);
					const MIR_label_t after_label = MIR_new_label(ctx);
					pending_after_label = after_label;
					promo_sync_typed();
					const MIR_reg_t stack_reg9 = ensure_stack();
					auto dtit = body.typed_slots.find(cdst_slot);
					const int cvt_slot_type = slot_type_from_variant(cvt);
					const bool dst_typed_vec = body.typed_active && dtit && dtit->value == cvt_slot_type;
					const bool c_f32 = cvt == Variant::COLOR || sizeof(real_t) == 4;
					const int64_t c_comp_size = c_f32 ? 4 : 8;
					const auto emit_store_comp = [&](int p_ci, MIR_reg_t p_val) {
						if (dst_typed_vec) {
							const MIR_reg_t dcomp = promo_vec_reg(cdst_slot, p_ci);
							if (c_f32) {
								append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, p_val)));
								append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, dcomp), MIR_new_reg_op(ctx, build->fa_reg)));
							} else {
								append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, dcomp), MIR_new_reg_op(ctx, p_val)));
							}
							promo_mark_dirty(body.promo, cdst_slot, p_ci);
						} else if (c_f32) {
							append_insn(MIR_new_insn(ctx, MIR_D2F, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, p_val)));
							append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_mem_op(ctx, MIR_T_F, int64_t(cdst_slot) * variant_size + int64_t(probe.int_data_off) + int64_t(p_ci) * c_comp_size, stack_reg9, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->fa_reg)));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(cdst_slot) * variant_size + int64_t(probe.int_data_off) + int64_t(p_ci) * c_comp_size, stack_reg9, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, p_val)));
						}
					};
					const auto emit_load_comp = [&](int64_t p_base_off, int p_ci, MIR_reg_t p_base_reg) {
						if (c_f32) {
							append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_mem_op(ctx, MIR_T_F, p_base_off + int64_t(probe.int_data_off) + int64_t(p_ci) * c_comp_size, p_base_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->fa_reg)));
						} else {
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, p_base_off + int64_t(probe.int_data_off) + int64_t(p_ci) * c_comp_size, p_base_reg, 0, MIR_scale_t(1))));
						}
					};
					if (!dst_typed_vec) {
						const MIR_label_t dst_ok_label = MIR_new_label(ctx);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(cdst_slot) * variant_size + int64_t(probe.type_off), stack_reg9, 0, MIR_scale_t(1))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::BOOL))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR2))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR3))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::VECTOR4))));
						append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, dst_ok_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::COLOR))));
						emit_jmp(fallthrough_label);
						append_insn(dst_ok_label);
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(cdst_slot) * variant_size + int64_t(probe.type_off), stack_reg9, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(cvt))));
					}
					bool cbase_loaded = false;
					const auto emit_load_const_base = [&]() {
						if (!cbase_loaded) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, constants)), body.ctx_reg, 0, MIR_scale_t(1))));
							cbase_loaded = true;
						}
					};
					if (cnatc == 0) {
						for (int ci2 = 0; cncomp > ci2; ci2++) {
							const double cdef = cvt == Variant::COLOR && ci2 == 3 ? 1.0 : 0.0;
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_double_op(ctx, cdef)));
							emit_store_comp(ci2, build->da_reg);
						}
					} else if (cnatc == 1) {
						const int w0 = bcode[cur_ip + 2];
						const int s0 = w0 & GDScriptFunction::ADDR_MASK;
						auto stit = body.typed_slots.find(s0);
						const bool src_typed_vec = body.typed_active && addr_type_of(w0) == GDScriptFunction::ADDR_TYPE_STACK && stit && stit->value == cvt_slot_type;
						if (addr_type_of(w0) == GDScriptFunction::ADDR_TYPE_STACK && !src_typed_vec) {
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(s0) * variant_size + int64_t(probe.type_off), stack_reg9, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fallthrough_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(cvt))));
						}
						if (addr_type_of(w0) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
							emit_load_const_base();
						}
						for (int ci2 = 0; cncomp > ci2; ci2++) {
							if (src_typed_vec) {
								const MIR_reg_t scomp = promo_vec_reg(s0, ci2);
								if (c_f32) {
									append_insn(MIR_new_insn(ctx, MIR_FMOV, MIR_new_reg_op(ctx, build->fa_reg), MIR_new_reg_op(ctx, scomp)));
									append_insn(MIR_new_insn(ctx, MIR_F2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->fa_reg)));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, scomp)));
								}
							} else if (addr_type_of(w0) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
								emit_load_comp(int64_t(s0) * variant_size, ci2, build->t0_reg);
							} else {
								emit_load_comp(int64_t(s0) * variant_size, ci2, stack_reg9);
							}
							emit_store_comp(ci2, build->da_reg);
						}
					} else {
						for (int ai = 0; cnatc > ai; ai++) {
							const int w = bcode[cur_ip + 2 + ai];
							const int sl = w & GDScriptFunction::ADDR_MASK;
							if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_CONSTANT) {
								emit_load_const_base();
								if (body.fn->_constants_ptr[sl].get_type() == Variant::FLOAT) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(sl) * variant_size + int64_t(probe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
								} else {
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(sl) * variant_size + int64_t(probe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->ia_reg)));
								}
							} else {
								int atype2 = 0;
								const MIR_reg_t preg_arg2 = promo_reg_for(sl, atype2);
								if (preg_arg2 && atype2 == 2) {
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, preg_arg2)));
								} else {
									const MIR_label_t float_label = MIR_new_label(ctx);
									const MIR_label_t int_label = MIR_new_label(ctx);
									const MIR_label_t comp_done_label = MIR_new_label(ctx);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(sl) * variant_size + int64_t(probe.type_off), stack_reg9, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, float_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::FLOAT))));
									append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, int_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::INT))));
									emit_jmp(fallthrough_label);
									append_insn(float_label);
									append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(sl) * variant_size + int64_t(probe.float_data_off), stack_reg9, 0, MIR_scale_t(1))));
									emit_jmp(comp_done_label);
									append_insn(int_label);
									append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(sl) * variant_size + int64_t(probe.int_data_off), stack_reg9, 0, MIR_scale_t(1))));
									append_insn(MIR_new_insn(ctx, MIR_I2D, MIR_new_reg_op(ctx, build->da_reg), MIR_new_reg_op(ctx, build->ia_reg)));
									append_insn(comp_done_label);
								}
							}
							emit_store_comp(ai, build->da_reg);
						}
						for (int ci2 = cnatc; cncomp > ci2; ci2++) {
							const double cdef = cvt == Variant::COLOR && ci2 == 3 ? 1.0 : 0.0;
							append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, build->da_reg), MIR_new_double_op(ctx, cdef)));
							emit_store_comp(ci2, build->da_reg);
						}
					}
					emit_jmp(after_label);
					append_insn(fallthrough_label);
				}
			}
			if ((opcode == GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_RETURN || opcode == GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN) && fast_probe().ok) {
				const int bic = bcode[cur_ip + 1];
				if (bic >= 0 && cur_ip + incr > cur_ip + 3 + bic) {
					const int bargcw = bcode[cur_ip + 2 + bic];
					const int bmidx = bcode[cur_ip + 3 + bic];
					const MethodBind *bmethod = bmidx >= 0 && body.fn->_methods_count > bmidx && body.fn->_methods_ptr ? body.fn->_methods_ptr[bmidx] : nullptr;
					if (bmethod && bargcw >= 0 && bic > bargcw + 1) {
						const int bbase_word = bcode[cur_ip + 2 + bargcw];
						const int bret_word = bcode[cur_ip + 2 + bargcw + 1];
						const int bbase_slot = addr_type_of(bbase_word) == GDScriptFunction::ADDR_TYPE_STACK ? (bbase_word & GDScriptFunction::ADDR_MASK) : -1;
						const int bret_slot = addr_type_of(bret_word) == GDScriptFunction::ADDR_TYPE_STACK ? (bret_word & GDScriptFunction::ADDR_MASK) : -1;
						if (bbase_slot >= 0 && body.fn->_stack_size > bbase_slot && bret_slot >= 0 && body.fn->_stack_size > bret_slot) {
							const FastProbe &probe = fast_probe();
							const int64_t variant_size = int64_t(sizeof(Variant));
							const MIR_label_t fallthrough_label = MIR_new_label(ctx);
							const MIR_label_t after_label = MIR_new_label(ctx);
							pending_after_label = after_label;
							promo_sync_typed_call_args(opcode, cur_ip, incr);
							const MIR_reg_t stack_regb = ensure_stack();
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(bbase_slot) * variant_size + int64_t(probe.type_off), stack_regb, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, fallthrough_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(Variant::OBJECT))));
							for (int ai = 0; bargcw > ai; ai++) {
								emit_ptr_compute(bcode[cur_ip + 2 + ai], build->ia_reg, fallthrough_label);
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, instruction_args)), body.ctx_reg, 0, MIR_scale_t(1))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(ai) * 8, build->t0_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->ia_reg)));
							}
							// Pass the receiver Variant, not its raw object payload;
							// the helper resolves it with freed-object checking.
							emit_ptr_compute(bbase_word, build->ib_reg, fallthrough_label);
							emit_ptr_compute(bret_word, build->bind_arg_reg, fallthrough_label);
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->ia_reg), MIR_new_int_op(ctx, int64_t(uintptr_t(bmethod)))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, instruction_args)), body.ctx_reg, 0, MIR_scale_t(1))));
							append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t1_reg), MIR_new_int_op(ctx, int64_t(bargcw))));
							if (opcode == GDScriptFunction::OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN) {
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(bret_slot) * variant_size + int64_t(probe.type_off), stack_regb, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(Variant::NIL))));
								append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->bind_arg_reg), MIR_new_int_op(ctx, 0)));
								emit_bind_call(build->ia_reg, build->ib_reg, build->t0_reg, build->t1_reg, build->bind_arg_reg);
							} else {
								emit_bind_call(build->ia_reg, build->ib_reg, build->t0_reg, build->t1_reg, build->bind_arg_reg);
							}
							append_insn(MIR_new_insn(ctx, MIR_BF, MIR_new_label_op(ctx, fallthrough_label), MIR_new_reg_op(ctx, build->tag_reg)));
							promo_reload_typed_word(bret_word);
							emit_jmp(after_label);
							append_insn(fallthrough_label);
						}
					}
				}
			}
			const int args_id = append_args_for(body.tier_data, bcode, cur_ip, incr);
			const bool promo_call_sync = body.promo && body.promo->active && body.promo->active_loop && promo_is_call_op(opcode);
			const bool promo_generic_sync = ((body.promo && body.promo->active && body.promo->active_loop) || body.typed_active) && !promo_call_sync;
			if (promo_call_sync) {
				// Callee cannot write caller frame slots (ret dst is
				// unpromoted by analysis): sync only promoted src-arg
				// slots at indices below argc, and emit no reload.
				const int icount = bcode[cur_ip + 1];
				const int argc = icount >= 0 && incr > icount + 2 ? bcode[cur_ip + 2 + icount] : -1;
				if (argc >= 0 && icount >= argc) {
					for (int ai = 0; argc > ai; ai++) {
						const int w = bcode[cur_ip + 2 + ai];
						if (addr_type_of(w) == GDScriptFunction::ADDR_TYPE_STACK) {
							const int slot = w & GDScriptFunction::ADDR_MASK;
							if (slot >= 0 && body.fn->_stack_size > slot) {
								int stype = 0;
								const MIR_reg_t sreg = promo_reg_for(slot, stype);
								if (sreg) {
									emit_promo_store(slot, sreg, stype, ensure_stack());
								}
							}
						}
					}
				}
				promo_sync_typed_call_args(opcode, cur_ip, incr);
			} else if (promo_generic_sync) {
				if (promo_is_call_op(opcode)) {
					promo_sync_typed_call_args(opcode, cur_ip, incr);
				} else {
					if (body.promo && body.promo->active && body.promo->active_loop) {
						promo_sync_loop(*body.promo->active_loop, true);
					}
					promo_sync_typed();
				}
			}
			emit_dispatch_imm(body.ctx_reg, opcode, args_id, cur_ip, 0, 0);
			if (promo_call_sync) {
				promo_reload_typed_dst(opcode, cur_ip);
			} else if (promo_generic_sync) {
				if (promo_is_call_op(opcode)) {
					promo_reload_typed_dst(opcode, cur_ip);
				} else {
					if (body.promo && body.promo->active && body.promo->active_loop) {
						promo_reload_loop(*body.promo->active_loop);
					}
					promo_reload_typed();
				}
			}
			if (is_jump_if_op(opcode)) {
				emit_beq_imm(body.err3_label, 3, build->res_reg);
				emit_beq_imm(fail_for(cur_ip), -1, build->res_reg);
				const bool while_exit_sync_g = body.promo && body.promo->active && body.promo->active_loop && body.promo->active_loop->is_while && bcode[cur_ip + 2] == body.promo->active_loop->end_ip;
				const MIR_label_t real_target_g = get_label_for(body, bcode[cur_ip + 2]);
				MIR_label_t branch_label_g = real_target_g;
				MIR_label_t sync_label_g = real_target_g;
				MIR_label_t join_label_g = real_target_g;
				if (while_exit_sync_g) {
					sync_label_g = MIR_new_label(ctx);
					join_label_g = MIR_new_label(ctx);
					branch_label_g = sync_label_g;
				} else if (body.promo && body.promo->active && body.promo->active_loop && bcode[cur_ip + 2] == body.promo->active_loop->end_ip) {
					promo_sync_loop(*body.promo->active_loop, true);
				}
				const MIR_insn_code_t branch_code = opcode == GDScriptFunction::OPCODE_JUMP_IF_NOT ? MIR_BF : MIR_BT;
				append_insn(MIR_new_insn(ctx, branch_code, MIR_new_label_op(ctx, branch_label_g), MIR_new_reg_op(ctx, build->res_reg)));
				if (while_exit_sync_g) {
					emit_jmp(join_label_g);
					append_insn(sync_label_g);
					promo_sync_loop(*body.promo->active_loop, true);
					emit_jmp(real_target_g);
					append_insn(join_label_g);
				}
				continue;
			}
			if (opcode == GDScriptFunction::OPCODE_JUMP_TO_DEF_ARGUMENT) {
				emit_beq_imm(body.err3_label, 3, build->res_reg);
				emit_beq_imm(fail_for(cur_ip), -1, build->res_reg);
				for (int d = 0; pre->def_target_count > d; d++) {
					emit_beq_imm(get_label_for(body, pre->def_targets[d]), int64_t(pre->def_targets[d]), build->res_reg);
				}
				emit_jmp(fail_for(cur_ip));
				continue;
			}
			if (is_return_op(opcode)) {
				emit_beq_imm(body.err3_label, 3, build->res_reg);
				emit_bf(fail_for(cur_ip));
				emit_jmp(body.err3_label);
				continue;
			}
			if (is_iterate_begin(opcode) || is_iterate(opcode)) {
				emit_beq_imm(body.err3_label, 3, build->res_reg);
				emit_beq_imm(fail_for(cur_ip), 0, build->res_reg);
				const int toff = jump_target_offset(opcode);
				emit_beq_imm(get_label_for(body, bcode[cur_ip + toff]), 2, build->res_reg);
				continue;
			}
			emit_beq_imm(body.err3_label, 3, build->res_reg);
			emit_bf(fail_for(cur_ip));
			if (pending_after_label) {
				append_insn(pending_after_label);
			}
		}
		if (!body.is_top) {
			emit_jmp(body.err3_label);
		}
	};
	BodyEmit top_body;
	top_body.build = build;
	top_body.fn = p_fn;
	top_body.entry = &p_entry;
	top_body.tier_data = build->tier_data;
	top_body.code = code;
	top_body.prescan = &top_prescan;
	top_body.ctx_reg = build->ctx_reg;
	top_body.err3_label = build->epilogue_label;
	top_body.is_top = true;
	top_body.tier = p_tier;
	top_body.expansion_stack = &expansion_counts;
	if (p_tier == GDScriptMIRJIT::TierMode::Tier2) {
		build->osr_entry_label = MIR_new_label(ctx);
		append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(offsetof(JITCtx, osr_ip)), build->ctx_reg, 0, MIR_scale_t(1))));
		append_insn(MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, build->osr_entry_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, 0)));
	}
	emit_body(top_body);

	// err3 (handled error) deliberately does not sync promoted
	// slots: the epilogue discards frame values and teardown
	// destructs the still-valid stale Variants in the stack slots.
	if (top_body.typed_active && top_body.promo) {
		const FastProbe &tprobe = fast_probe();
		const int64_t tvs = int64_t(sizeof(Variant));
		append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, stack)), build->ctx_reg, 0, MIR_scale_t(1))));
		for (const KeyValue<int, int> &kv : top_body.typed_slots) {
			const int slot = kv.key;
			const int ty = kv.value;
			if (ty == 1 || ty == 2) {
				auto it = top_body.promo->slot_regs.find(slot);
				if (it) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(slot) * tvs + int64_t(tprobe.type_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(ty == 1 ? int(Variant::INT) : int(Variant::FLOAT)))));
					if (ty == 1) {
						append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(slot) * tvs + int64_t(tprobe.int_data_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, it->value)));
					} else {
						append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(slot) * tvs + int64_t(tprobe.float_data_off), build->t0_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, it->value)));
					}
				}
			} else {
				promo_struct_store_slot_shared(top_body.promo, slot, ty, build->t0_reg);
			}
		}
	}
	append_insn(build->epilogue_label);
	append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->res_reg), MIR_new_int_op(ctx, 0)));
	append_insn(MIR_new_ret_insn(ctx, size_t(1), MIR_new_reg_op(ctx, build->res_reg)));
	append_insn(build->deopt_label);
	if (build->top_promo) {
		Vector<const PromotedLoopInfo *> pinfos;
		for (const KeyValue<int, PromotedLoopInfo> &kv : top_body.promo_loops) {
			pinfos.push_back(&kv.value);
		}
		const auto promo_store_top = [&append_insn, ctx](int p_slot, MIR_reg_t p_reg, int p_type, MIR_reg_t p_stack) {
			const FastProbe &probe = fast_probe();
			const int64_t vs = int64_t(sizeof(Variant));
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(p_slot) * vs + int64_t(probe.type_off), p_stack, 0, MIR_scale_t(1)), MIR_new_int_op(ctx, int64_t(p_type == 1 ? int(Variant::INT) : int(Variant::FLOAT)))));
			if (p_type == 1) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, int64_t(p_slot) * vs + int64_t(probe.int_data_off), p_stack, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, p_reg)));
			} else {
				append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, int64_t(p_slot) * vs + int64_t(probe.float_data_off), p_stack, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, p_reg)));
			}
		};
		const MIR_label_t promo_skip = MIR_new_label(ctx);
		append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->top_promo->stack_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, stack)), build->ctx_reg, 0, MIR_scale_t(1))));
		Vector<MIR_label_t> sync_labels;
		for (int pi = 0; pinfos.size() > pi; pi++) {
			const MIR_label_t sl = MIR_new_label(ctx);
			sync_labels.push_back(sl);
			emit_beq_imm(sl, int64_t(pinfos[pi]->loop_id + 1), build->top_promo->flag_reg);
		}
		emit_jmp(promo_skip);
		for (int pi = 0; pinfos.size() > pi; pi++) {
			append_insn(sync_labels[pi]);
			const PromotedLoopInfo *inf = pinfos[pi];
			promo_store_top(inf->counter_slot, build->top_promo->counter_reg, 1, build->top_promo->stack_reg);
			promo_store_top(inf->iter_slot, build->top_promo->iter_reg, 1, build->top_promo->stack_reg);
			for (int ai = 0; inf->accumulators.size() > ai; ai++) {
				auto ait = build->top_promo->slot_regs.find(inf->accumulators[ai].first);
				if (ait) {
					promo_store_top(inf->accumulators[ai].first, ait->value, inf->accumulators[ai].second, build->top_promo->stack_reg);
				}
			}
		}
		append_insn(promo_skip);
		if (top_body.typed_active) {
			for (const KeyValue<int, int> &kv : top_body.typed_slots) {
				const int slot = kv.key;
				const int ty = kv.value;
				if (ty == 1 || ty == 2) {
					auto it = build->top_promo->slot_regs.find(slot);
					if (it) {
						promo_store_top(slot, it->value, ty, build->top_promo->stack_reg);
					}
				} else {
					promo_struct_store_slot_shared(build->top_promo, slot, ty, build->top_promo->stack_reg);
				}
			}
		}
	}
	append_insn(build->osr_deopt_label);
	append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->res_reg), MIR_new_int_op(ctx, 1)));
	append_insn(MIR_new_ret_insn(ctx, size_t(1), MIR_new_reg_op(ctx, build->res_reg)));
	if (p_tier == GDScriptMIRJIT::TierMode::Tier2 && build->osr_entry_label) {
		struct OsrCase {
			int resume_ip = 0;
			const PromotedLoopInfo *info = nullptr;
			MIR_label_t case_label = nullptr;
			MIR_label_t resume_label = nullptr;
		};
		const FastProbe &oprobe = fast_probe();
		const int64_t ovs = int64_t(sizeof(Variant));
		append_insn(build->osr_entry_label);
		append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->tag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(offsetof(JITCtx, osr_ip)), build->ctx_reg, 0, MIR_scale_t(1))));
		Vector<OsrCase> ocases;
		for (const KeyValue<int, PromotedLoopInfo> &pk : top_body.promo_loops) {
			const PromotedLoopInfo &inf = pk.value;
			if (inf.is_while || inf.iterate_ip < 0) {
				continue;
			}
			if (top_body.osr_cache_skip.has(inf.loop_id)) {
				continue;
			}
			const int ris = inf.iterate_ip + (inf.is_range ? 6 : 5);
			auto lit = top_body.osr_resume_labels.find(ris);
			if (!lit) {
				continue;
			}
			OsrCase oc;
			oc.resume_ip = ris;
			oc.info = &inf;
			oc.case_label = MIR_new_label(ctx);
			oc.resume_label = lit->value;
			ocases.push_back(oc);
			append_insn(MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, oc.case_label), MIR_new_reg_op(ctx, build->tag_reg), MIR_new_int_op(ctx, int64_t(ris))));
		}
		// No matching OSR entry: deopt at the requested ip (stack was synced by caller).
		append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I32, int64_t(offsetof(JITCtx, deopt_ip)), build->ctx_reg, 0, MIR_scale_t(1)), MIR_new_reg_op(ctx, build->tag_reg)));
		append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->res_reg), MIR_new_int_op(ctx, 1)));
		append_insn(MIR_new_ret_insn(ctx, size_t(1), MIR_new_reg_op(ctx, build->res_reg)));
		PromotedState *pr = top_body.promo;
		for (int ci = 0; ocases.size() > ci; ci++) {
			const OsrCase &oc = ocases[ci];
			const PromotedLoopInfo &inf = *oc.info;
			append_insn(oc.case_label);
			append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, build->t0_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(offsetof(JITCtx, stack)), build->ctx_reg, 0, MIR_scale_t(1))));
			if (top_body.stack_reg) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, top_body.stack_reg), MIR_new_reg_op(ctx, build->t0_reg)));
			}
			const auto load_int_slot = [&](int p_slot, MIR_reg_t p_reg) {
				if (p_slot >= 0 && p_reg) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, p_reg), MIR_new_mem_op(ctx, MIR_T_I64, int64_t(p_slot) * ovs + int64_t(oprobe.int_data_off), build->t0_reg, 0, MIR_scale_t(1))));
				}
			};
			const auto load_float_slot = [&](int p_slot, MIR_reg_t p_reg) {
				if (p_slot >= 0 && p_reg) {
					append_insn(MIR_new_insn(ctx, MIR_DMOV, MIR_new_reg_op(ctx, p_reg), MIR_new_mem_op(ctx, MIR_T_D, int64_t(p_slot) * ovs + int64_t(oprobe.float_data_off), build->t0_reg, 0, MIR_scale_t(1))));
				}
			};
			if (pr) {
				load_int_slot(inf.counter_slot, pr->counter_reg);
				load_int_slot(inf.iter_slot, pr->iter_reg);
				if (inf.is_range) {
					load_int_slot(inf.to_slot, pr->to_reg);
					load_int_slot(inf.step_slot, pr->step_reg);
				} else {
					load_int_slot(inf.cont_slot, pr->cont_reg);
				}
				for (int ai = 0; inf.accumulators.size() > ai; ai++) {
					auto it = pr->slot_regs.find(inf.accumulators[ai].first);
					if (it) {
						const int ty = inf.accumulators[ai].second;
						if (ty == 1) {
							load_int_slot(inf.accumulators[ai].first, it->value);
						} else {
							load_float_slot(inf.accumulators[ai].first, it->value);
						}
					}
				}
				if (pr->flag_reg) {
					append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, pr->flag_reg), MIR_new_int_op(ctx, int64_t(inf.loop_id + 1))));
				}
				if (top_body.typed_active) {
					for (const KeyValue<int, int> &kv : top_body.typed_slots) {
						const int slot = kv.key;
						const int ty = kv.value;
						if (ty == 1 || ty == 2) {
							auto it = pr->slot_regs.find(slot);
							if (it) {
								if (ty == 1) {
									load_int_slot(slot, it->value);
								} else {
									load_float_slot(slot, it->value);
								}
							}
						} else {
							promo_struct_load_slot_shared(pr, slot, ty, build->t0_reg);
						}
					}
				}
			}
			if (top_body.flag_reg) {
				append_insn(MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, top_body.flag_reg), MIR_new_mem_op(ctx, MIR_T_I32, int64_t(offsetof(JITCtx, debugger_active)), top_body.ctx_reg, 0, MIR_scale_t(1))));
			}
			emit_jmp(oc.resume_label);
		}
	}
	if (build->top_promo) {
		memdelete(build->top_promo);
		build->top_promo = nullptr;
	}

	MIR_finish_func(ctx);
	MIR_finish_module(ctx);

	lift_tls = prev_lift_tls;
	const bool prop_cache_used = build->prop_cache_used;
	free_prescan(top_prescan);
	memdelete(build);
	{
		const int mf_count = td.call_arg_lists.size();
		if (mf_count > 0) {
			td.call_mf_cache = memnew_arr(JITCacheSlot, mf_count);
			td.call_mf_count = mf_count;
			td.call_native_methods = memnew_arr(JITCacheSlot, mf_count);
			td.call_native_count = mf_count;
			for (int i = 0; mf_count > i; i++) {
				td.call_mf_cache[i].seq.store(0, std::memory_order_relaxed);
				td.call_mf_cache[i].key.store(nullptr, std::memory_order_relaxed);
				td.call_mf_cache[i].value.store(nullptr, std::memory_order_relaxed);
				td.call_native_methods[i].seq.store(0, std::memory_order_relaxed);
				td.call_native_methods[i].key.store(nullptr, std::memory_order_relaxed);
				td.call_native_methods[i].value.store(nullptr, std::memory_order_relaxed);
			}
		}
		const int prop_count = prop_cache_used ? p_fn->_code_size : 0;
		if (prop_count > 0) {
			td.prop_cache = memnew_arr(JITCacheSlot, prop_count);
			td.prop_cache_count = prop_count;
			for (int i = 0; prop_count > i; i++) {
				td.prop_cache[i].seq.store(0, std::memory_order_relaxed);
				td.prop_cache[i].key.store(nullptr, std::memory_order_relaxed);
				td.prop_cache[i].value.store(nullptr, std::memory_order_relaxed);
			}
		}
	}
	if (p_tier == TierMode::Tier1) {
		p_entry.mir_built = true;
		p_entry.state = State::Compiled;
	}
	return true;
}
#if defined(_MSC_VER) && !defined(__clang__)
#pragma optimize("", on)
#endif
