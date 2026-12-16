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
/* "Software"), to deal in the Software without warranty of any kind,     */
/* implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR        */
/* PURPOSE.                                                               */
/**************************************************************************/

#pragma once

#include "../gdscript.h"
#include "../jit/gdscript_jit.h"

#include "tests/test_macros.h"

#ifdef GDSCRIPT_MIR_JIT_ENABLED
namespace GDScriptTests {

TEST_CASE("[Modules][GDScript] MIR JIT") {
	GDScriptLanguage::get_singleton()->init();
	Ref<GDScript> gdscript = memnew(GDScript);
	gdscript->set_source_code(R"(
extends RefCounted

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
	REQUIRE(!jit->is_disabled());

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
	CHECK(jit->inline_site_count_for(b_val_fn) > 0);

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
}

} // namespace GDScriptTests
#endif // GDSCRIPT_MIR_JIT_ENABLED
