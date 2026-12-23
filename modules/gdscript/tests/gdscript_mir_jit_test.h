/**************************************************************************/
/*  gdscript_mir_jit_test.h                                               */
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

#include "../gdscript.h"
#include "../jit/gdscript_jit.h"

#include "core/os/os.h"
#include "tests/test_macros.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>

#ifdef GDSCRIPT_MIR_JIT_ENABLED
namespace GDScriptTests {

TEST_CASE("[Modules][GDScript] MIR JIT") {
	GDScriptLanguage::get_singleton()->init();
	Ref<GDScript> gdscript = memnew(GDScript);
	gdscript->set_source_code(R"(
extends RefCounted

var side: int = 0

func mixed_op(a, b, n: int):
    side += 1
    var s = null
    for i in n:
        s = a + b
    return s

func array_resize_result(a: Array) -> int:
    return a.resize(-1)

func packed_resize_result(p: PackedInt32Array) -> int:
    return p.resize(-1)

func container_results() -> String:
    var a: Array = [1, 2]
    var err := a.resize(4)
    var p: PackedInt32Array = PackedInt32Array()
    var ok := p.append(7)
    var perr := p.resize(3)
    return "%d:%d:%s:%d:%d" % [err, a.size(), str(ok), perr, p.size()]

func rec_loop(n: int, depth: int) -> int:
    if depth <= 0:
        return 0
    var s := 0
    for i in n:
        s += rec_loop(1, depth - 1)
    return s

func component_named(n: int, value: int) -> int:
    var v := Vector2i.ZERO
    var result := 0
    for i in n:
        v.x = value
        result += v.x
    return result

func component_indexed(n: int, value: int) -> int:
    var v := Vector2i.ZERO
    var result := 0
    for i in n:
        v[0] = value
        result += v[0]
    return result

func component_arith(n: int, value: int) -> int:
    var v := Vector2i(1, 2)
    var result := 0
    for i in n:
        var z := v * value
        result += z.x
    return result

func concurrent_op(a: int, b: int, n: int) -> int:
    var s := 0
    for i in n:
        s += a + b
    return s

func osr_leaf(x: int) -> int:
    return x + 1

func osr_call_op(n: int) -> int:
    var o = self
    var s := 0
    for i in range(n):
        s += o.osr_leaf(1)
    return s

class A:
    func leaf(x: int) -> int:
        return x * 3
    func val(x: int) -> int:
        return leaf(x) + 1

class B extends A:
    func val(x: int) -> int:
        return super.val(x) + 100

func arith(n: int) -> int:
    var s := 0
    for i in n:
        s += i
    return s

func awaiter() -> void:
    await Engine.get_main_loop().process_frame

func ping(n: int) -> int:
    if n <= 0:
        return 0
    return pong(n - 1)

func pong(n: int) -> int:
    if n <= 0:
        return 1
    return ping(n - 1)

func make_b_val(x: int) -> int:
    var b := B.new()
    return b.val(x)
)");
	ERR_PRINT_OFF;
	const Error error = gdscript->reload();
	ERR_PRINT_ON;
	REQUIRE_MESSAGE(error == OK, "The script should compile successfully.");

	GDScriptMIRJIT *jit = GDScriptMIRJIT::get_singleton();
	REQUIRE(jit != nullptr);

	struct ScopedJITToggle {
		bool restore = false;
		bool prev = false;
		~ScopedJITToggle() {
			if (restore) {
				OS::get_singleton()->set_gdscript_jit_enabled(prev);
				GDScriptMIRJIT::shutdown();
			}
		}
	} jit_guard;

	if (jit->is_disabled()) {
		GDScriptFunction *disabled_arith_fn = gdscript->get_member_functions()["arith"];
		REQUIRE(disabled_arith_fn != nullptr);
		CHECK(jit->find_entry(disabled_arith_fn) == nullptr);
		Ref<RefCounted> disabled_obj = memnew(RefCounted);
		disabled_obj->set_script(gdscript);
		const Variant disabled_arith_result = disabled_obj->call("arith", Variant(1000));
		CHECK(int64_t(disabled_arith_result) == 499500);
		disabled_obj.unref(); // 2dog: reload() below refuses to run while the script has instances.

		const char *env = std::getenv("GODOT_GDSCRIPT_MIR_JIT");
		if (env && std::strcmp(env, "0") == 0) {
			return;
		}
		// Default runs have --jit off; toggle it on to exercise the JIT below.
		jit_guard.prev = OS::get_singleton()->is_gdscript_jit_enabled();
		jit_guard.restore = true;
		OS::get_singleton()->set_gdscript_jit_enabled(true);
		GDScriptMIRJIT::shutdown();
		ERR_PRINT_OFF;
		const Error jit_reload_err = gdscript->reload();
		ERR_PRINT_ON;
		REQUIRE_MESSAGE(jit_reload_err == OK, "The script should recompile with JIT enabled.");
		jit = GDScriptMIRJIT::get_singleton();
		REQUIRE(jit != nullptr);
		REQUIRE(!jit->is_disabled());
	}

	GDScriptFunction *arith_fn = gdscript->get_member_functions()["arith"];
	REQUIRE(arith_fn != nullptr);
	GDScriptMIRJIT::Entry *arith_entry = jit->find_entry(arith_fn);
	REQUIRE(arith_entry != nullptr);
	// AOT: MIR built at compile time, native code not yet generated.
	CHECK(arith_entry->mir_built);
	CHECK(arith_entry->code == nullptr);
	CHECK(arith_entry->state == GDScriptMIRJIT::State::Compiled);

	GDScriptFunction *awaiter_fn = gdscript->get_member_functions()["awaiter"];
	REQUIRE(awaiter_fn != nullptr);
	GDScriptMIRJIT::Entry *awaiter_entry = jit->find_entry(awaiter_fn);
	REQUIRE(awaiter_entry != nullptr);
	CHECK(awaiter_entry->state == GDScriptMIRJIT::State::Unsupported);
	CHECK(!awaiter_entry->unsupported_reason.is_empty());

	// Super call in B.val inlines A.val (lifted earlier); mutual recursion
	// entry point (plain calls) inlines nothing.
	Ref<GDScript> b_script = gdscript->get_subclasses()["B"];
	REQUIRE(b_script.is_valid());
	GDScriptFunction *b_val_fn = b_script->get_member_functions()["val"];
	REQUIRE(b_val_fn != nullptr);
	Ref<GDScript> a_script = gdscript->get_subclasses()["A"];
	REQUIRE(a_script.is_valid());
	GDScriptFunction *a_val_fn = a_script->get_member_functions()["val"];
	REQUIRE(a_val_fn != nullptr);
	GDScriptMIRJIT::Entry *a_entry = jit->find_entry(a_val_fn);
	GDScriptMIRJIT::Entry *b_entry = jit->find_entry(b_val_fn);
	// Cross-script inlining is disabled so hot reload cannot leave stale
	// function pointers in an unchanged caller's compiled code.
	CHECK(jit->inline_site_count_for(b_val_fn) == 0);

	GDScriptFunction *ping_fn = gdscript->get_member_functions()["ping"];
	REQUIRE(ping_fn != nullptr);
	// Force-build at collect makes mutual recursion inline one direction
	// (whichever builds second inlines the first); the other dispatches
	// while its caller is Building. Compiler visit order is hash order.
	GDScriptFunction *pong_fn = gdscript->get_member_functions()["pong"];
	REQUIRE(pong_fn != nullptr);
	CHECK(jit->inline_site_count_for(ping_fn) + jit->inline_site_count_for(pong_fn) > 0);

	Ref<RefCounted> obj = memnew(RefCounted);
	obj->set_script(gdscript);

	const Variant arith_result = obj->call("arith", Variant(100000));
	CHECK(int64_t(arith_result) == 4999950000LL);
	CHECK(arith_entry->code != nullptr);
	CHECK(arith_entry->state == GDScriptMIRJIT::State::Compiled);

	const Variant b_result = obj->call("make_b_val", Variant(10));
	CHECK(int64_t(b_result) == 131);

	const Variant ping_result = obj->call("ping", Variant(11));
	CHECK(int64_t(ping_result) == 1);

	GDScriptFunction *mixed_fn = gdscript->get_member_functions()["mixed_op"];
	REQUIRE(mixed_fn != nullptr);
	GDScriptMIRJIT::Entry *mixed_entry = jit->find_entry(mixed_fn);
	REQUIRE(mixed_entry != nullptr);
	const bool feedback_on = jit->feedback_enabled.load(std::memory_order_relaxed);
	const bool tier2_on = jit->tier2_enabled.load(std::memory_order_relaxed);
	if (feedback_on) {
		CHECK(mixed_entry->feedback != nullptr);
	} else {
		CHECK(mixed_entry->feedback == nullptr);
	}
	const Variant mixed_int = obj->call("mixed_op", Variant(1), Variant(2), Variant(100000));
	CHECK(int64_t(mixed_int) == 3);
	CHECK(int64_t(obj->get("side")) == 1);
	if (feedback_on && tier2_on) {
		// Force tier-2 compilation using feedback collected above; the normal
		// threshold requires 200k sampled sites, which is too slow for a unit test.
		jit->maybe_build_tier2_locked(mixed_entry, mixed_fn, true);
		CHECK(mixed_entry->tier2_state.load(std::memory_order_acquire) == 2);
		CHECK(mixed_entry->tier2_code != nullptr);
	}
	// Change operand types at the specialized site: tier 2 must either deopt
	// or fall back to dispatch, preserving result and side effects.
	const Variant mixed_str = obj->call("mixed_op", Variant("x"), Variant("y"), Variant(3));
	CHECK(String(mixed_str) == "xy");
	CHECK(int64_t(obj->get("side")) == 2);
	const Variant mixed_int2 = obj->call("mixed_op", Variant(4), Variant(5), Variant(2));
	CHECK(int64_t(mixed_int2) == 9);
	CHECK(int64_t(obj->get("side")) == 3);

	// Specialized container helpers must write their real return values.
	ERR_PRINT_OFF;
	const Variant array_err = obj->call("array_resize_result", Variant(Array()));
	const Variant packed_err = obj->call("packed_resize_result", Variant(PackedInt32Array()));
	ERR_PRINT_ON;
	CHECK(int64_t(array_err) == int64_t(ERR_INVALID_PARAMETER));
	CHECK(int64_t(packed_err) == int64_t(ERR_INVALID_PARAMETER));
	CHECK(String(obj->call("container_results")) == "0:4:false:0:3");

	// A loop calling a recursive outlined site must reuse one frame rather
	// than accumulating native stack frames per iteration.
	const Variant rec_result = obj->call("rec_loop", Variant(100000), Variant(1));
	CHECK(int64_t(rec_result) == 0);

	// Integer vector components must wrap to signed 32-bit both in the
	// interpreter and in the promoted register path. Force the interpreter
	// path first via the unsupported entry state, then restore it so the
	// same calls run through generated native code.
	constexpr int width_count = 7;
	const int64_t width_values[width_count] = {
		-2147483649LL,
		-2147483648LL,
		-1LL,
		2147483647LL,
		2147483648LL,
		4294967296LL,
		4294967297LL,
	};
	const char *width_fns[] = { "component_named", "component_indexed", "component_arith" };
	for (const char *width_fn : width_fns) {
		GDScriptFunction *width_function = gdscript->get_member_functions()[StringName(width_fn)];
		REQUIRE(width_function != nullptr);
		GDScriptMIRJIT::Entry *width_entry = jit->find_entry(width_function);
		REQUIRE(width_entry != nullptr);
		width_entry->state = GDScriptMIRJIT::State::Unsupported;
		int64_t baselines[width_count];
		for (int wi = 0; wi < width_count; wi++) {
			const Variant res = obj->call(width_fn, Variant(7), Variant(width_values[wi]));
			baselines[wi] = int64_t(res);
		}
		CHECK(width_entry->code == nullptr);
		width_entry->state = GDScriptMIRJIT::State::Compiled;
		for (int wi = 0; wi < width_count; wi++) {
			const Variant res = obj->call(width_fn, Variant(7), Variant(width_values[wi]));
			CHECK(int64_t(res) == baselines[wi]);
		}
		CHECK(width_entry->code != nullptr);
		if (feedback_on && tier2_on) {
			REQUIRE(jit->build_tier2_for_osr(width_entry, width_function));
			CHECK(width_entry->tier2_state.load(std::memory_order_acquire) == 2);
			CHECK(width_entry->tier2_code != nullptr);
			for (int wi = 0; wi < width_count; wi++) {
				const Variant res = obj->call(width_fn, Variant(7), Variant(width_values[wi]));
				CHECK(int64_t(res) == baselines[wi]);
			}
		}
	}

	// Compile tier 2 from one worker while two workers execute the function
	// on separate instances of the same script.
	if (feedback_on && tier2_on) {
		GDScriptFunction *concurrent_fn = gdscript->get_member_functions()["concurrent_op"];
		REQUIRE(concurrent_fn != nullptr);
		GDScriptMIRJIT::Entry *concurrent_entry = jit->find_entry(concurrent_fn);
		REQUIRE(concurrent_entry != nullptr);
		Ref<RefCounted> obj_a = memnew(RefCounted);
		obj_a->set_script(gdscript);
		Ref<RefCounted> obj_b = memnew(RefCounted);
		obj_b->set_script(gdscript);
		const int64_t expected_concurrent = 30;
		std::atomic<int64_t> calls_a{ 0 };
		std::atomic<int64_t> calls_b{ 0 };
		std::atomic<int64_t> failures{ 0 };
		std::atomic<bool> built{ false };
		std::atomic<bool> stop{ false };
		std::thread worker_a([&]() {
			while (!stop.load(std::memory_order_relaxed)) {
				const Variant r = obj_a->call("concurrent_op", Variant(1), Variant(2), Variant(10));
				if (int64_t(r) != expected_concurrent) {
					failures.fetch_add(1, std::memory_order_relaxed);
				}
				calls_a.fetch_add(1, std::memory_order_relaxed);
			}
		});
		std::thread worker_b([&]() {
			// Wait until the other worker is actively executing the function,
			// then trigger publication of the tier-2 code while both run.
			while (calls_a.load(std::memory_order_relaxed) < 16) {
				std::this_thread::yield();
			}
			jit->build_tier2_for_osr(concurrent_entry, concurrent_fn);
			built.store(true, std::memory_order_release);
			while (!stop.load(std::memory_order_relaxed)) {
				const Variant r = obj_b->call("concurrent_op", Variant(1), Variant(2), Variant(10));
				if (int64_t(r) != expected_concurrent) {
					failures.fetch_add(1, std::memory_order_relaxed);
				}
				calls_b.fetch_add(1, std::memory_order_relaxed);
			}
		});
		while (!built.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		while (calls_a.load(std::memory_order_relaxed) < 256 || calls_b.load(std::memory_order_relaxed) < 256) {
			std::this_thread::yield();
		}
		stop.store(true, std::memory_order_relaxed);
		worker_a.join();
		worker_b.join();
		CHECK(failures.load(std::memory_order_relaxed) == 0);
		CHECK(concurrent_entry->tier2_state.load(std::memory_order_acquire) == 2);
		CHECK(concurrent_entry->tier2_code != nullptr);
	}

	// OSR transfers from tier-1 native code into tier-2 code mid-call; the
	// tier-2 code must see tier-2 constants, argument lists, and caches.
	GDScriptFunction *osr_fn = gdscript->get_member_functions()["osr_call_op"];
	REQUIRE(osr_fn != nullptr);
	GDScriptMIRJIT::Entry *osr_entry = jit->find_entry(osr_fn);
	REQUIRE(osr_entry != nullptr);
	CHECK(int64_t(obj->call("osr_call_op", Variant(1))) == 2);
	CHECK(osr_entry->code != nullptr);
	CHECK(osr_entry->tier2_state.load(std::memory_order_acquire) == 0);
	if (feedback_on && tier2_on) {
		osr_entry->samples_total.store(200000, std::memory_order_relaxed);
		CHECK(int64_t(obj->call("osr_call_op", Variant(70000))) == 140000);
		CHECK(osr_entry->tier2_state.load(std::memory_order_acquire) == 2);
		CHECK(osr_entry->tier2_code != nullptr);
	}
}

} // namespace GDScriptTests
#endif // GDSCRIPT_MIR_JIT_ENABLED
