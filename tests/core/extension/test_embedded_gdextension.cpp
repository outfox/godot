/**************************************************************************/
/*  test_embedded_gdextension.cpp                                         */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_embedded_gdextension)

#include "core/core_globals.h"
#include "core/extension/gdextension_manager.h"

namespace TestEmbeddedGDExtension {

static int init_calls = 0;
static int deinit_calls = 0;
static int ps_calls = 0;
static int world_calls = 0;

static void test_initialize(void *, GDExtensionInitializationLevel) {
	init_calls++;
}

static void test_deinitialize(void *, GDExtensionInitializationLevel) {
	deinit_calls++;
}

static GDExtensionBool test_project_settings() {
	ps_calls++;
	return 1;
}

static void test_world_init() {
	world_calls++;
}

static GDExtensionBool test_embedded_entry(GDExtensionInterfaceGetProcAddress p_get_proc, GDExtensionClassLibraryPtr p_library, GDExtensionInitialization *r_init) {
	auto reg = reinterpret_cast<GDExtensionInterfaceRegisterLibgodotCallbacks>(p_get_proc("register_libgodot_callbacks"));
	if (reg) {
		GDExtensionLibGodotCallbacks cbs = { test_project_settings, test_world_init };
		reg(p_library, &cbs);
	}
	r_init->initialize = test_initialize;
	r_init->deinitialize = test_deinitialize;
	r_init->minimum_initialization_level = GDEXTENSION_INITIALIZATION_CORE;
	return 1;
}

TEST_CASE("[GDExtensionManager] load_embedded_extension loads init func and resets stale callbacks") {
	GDExtensionManager *mgr = GDExtensionManager::get_singleton();
	const auto prev_init = CoreGlobals::global_init_func_libgodot;
	const auto prev_status = CoreGlobals::global_load_status_libgodot;
	const auto prev_ps = CoreGlobals::global_project_settings_function;
	const auto prev_world = CoreGlobals::global_world_init_function;

	init_calls = deinit_calls = ps_calls = world_calls = 0;

	// Null init func fails and clears any stale LibGodot callbacks.
	CoreGlobals::global_project_settings_function = test_project_settings;
	CoreGlobals::global_world_init_function = test_world_init;
	CoreGlobals::global_init_func_libgodot = nullptr;
	mgr->load_embedded_extension();
	CHECK(CoreGlobals::global_load_status_libgodot == GDExtensionManager::LOAD_STATUS_FAILED);
	CHECK(CoreGlobals::global_project_settings_function == nullptr);
	CHECK(CoreGlobals::global_world_init_function == nullptr);

	// Valid init func loads libgodot://main, registers callbacks, and unloads cleanly.
	CoreGlobals::global_init_func_libgodot = test_embedded_entry;
	mgr->load_embedded_extension();
	CHECK(CoreGlobals::global_load_status_libgodot == GDExtensionManager::LOAD_STATUS_OK);
	CHECK(mgr->is_extension_loaded("libgodot://main"));
	CHECK(init_calls > 0);
	CHECK(CoreGlobals::run_global_project_settings_function());
	CHECK(CoreGlobals::run_global_world_init_function());
	CHECK(ps_calls == 1);
	CHECK(world_calls == 1);

	CHECK(mgr->unload_extension("libgodot://main") == GDExtensionManager::LOAD_STATUS_OK);
	CHECK(deinit_calls > 0);

	CoreGlobals::global_init_func_libgodot = prev_init;
	CoreGlobals::global_load_status_libgodot = prev_status;
	CoreGlobals::global_project_settings_function = prev_ps;
	CoreGlobals::global_world_init_function = prev_world;
}

} // namespace TestEmbeddedGDExtension
