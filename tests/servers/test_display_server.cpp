/**************************************************************************/
/*  test_display_server.cpp                                               */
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

TEST_FORCE_LINK(test_display_server)

#include "servers/display/accessibility_server.h"
#include "servers/display/display_server.h"

#include <cstring>

namespace TestDisplayServer {

static int display_create_v1_calls = 0;
static int display_create_v2_calls = 0;
static int a11y_create_v1_calls = 0;
static int a11y_create_v2_calls = 0;

static DisplayServer *display_create_v1(const String &, DisplayServerEnums::WindowMode, DisplayServerEnums::VSyncMode, uint32_t, const Point2i *, const Size2i &, int, DisplayServerEnums::Context, int64_t, Error &r_error) {
	display_create_v1_calls++;
	r_error = ERR_UNAVAILABLE;
	return nullptr;
}

static DisplayServer *display_create_v2(const String &, DisplayServerEnums::WindowMode, DisplayServerEnums::VSyncMode, uint32_t, const Point2i *, const Size2i &, int, DisplayServerEnums::Context, int64_t, Error &r_error) {
	display_create_v2_calls++;
	r_error = ERR_UNAVAILABLE;
	return nullptr;
}

static Vector<String> display_drivers_v1() {
	Vector<String> drivers;
	drivers.push_back("driver_v1");
	return drivers;
}

static Vector<String> display_drivers_v2() {
	Vector<String> drivers;
	drivers.push_back("driver_v2");
	return drivers;
}

static AccessibilityServer *a11y_create_v1(Error &r_error) {
	a11y_create_v1_calls++;
	r_error = ERR_UNAVAILABLE;
	return nullptr;
}

static AccessibilityServer *a11y_create_v2(Error &r_error) {
	a11y_create_v2_calls++;
	r_error = ERR_UNAVAILABLE;
	return nullptr;
}

static int find_display_driver(const char *p_name) {
	for (int i = 0; i < DisplayServer::get_create_function_count(); i++) {
		if (strcmp(DisplayServer::get_create_function_name(i), p_name) == 0) {
			return i;
		}
	}
	return -1;
}

static int find_a11y_driver(const char *p_name) {
	for (int i = 0; i < AccessibilityServer::get_create_function_count(); i++) {
		if (strcmp(AccessibilityServer::get_create_function_name(i), p_name) == 0) {
			return i;
		}
	}
	return -1;
}

TEST_CASE("[DisplayServer] register_create_function deduplicates by name") {
	static constexpr const char *DRIVER_NAME = "test_dedupe_display";
	display_create_v1_calls = 0;
	display_create_v2_calls = 0;

	const bool existed = find_display_driver(DRIVER_NAME) != -1;
	const int count_before = DisplayServer::get_create_function_count();

	DisplayServer::register_create_function(DRIVER_NAME, &display_create_v1, &display_drivers_v1);
	const int count_after_first = DisplayServer::get_create_function_count();
	CHECK(count_after_first == count_before + (existed ? 0 : 1));
	CHECK(strcmp(DisplayServer::get_create_function_name(count_after_first - 1), "headless") == 0);

	const int idx = find_display_driver(DRIVER_NAME);
	REQUIRE(idx >= 0);
	CHECK(DisplayServer::get_create_function_rendering_drivers(idx) == Vector<String>{ "driver_v1" });

	Error err = OK;
	DisplayServer::create(idx, "", DisplayServerEnums::WINDOW_MODE_WINDOWED, DisplayServerEnums::VSYNC_DISABLED, 0, nullptr, Vector2i(), DisplayServerEnums::SCREEN_PRIMARY, DisplayServerEnums::CONTEXT_EDITOR, 0, err);
	CHECK(display_create_v1_calls == 1);
	CHECK(display_create_v2_calls == 0);

	// Re-register via a distinct buffer to verify value equality rather than pointer equality.
	char duplicate_name[] = "test_dedupe_display";
	DisplayServer::register_create_function(duplicate_name, &display_create_v2, &display_drivers_v2);
	CHECK(DisplayServer::get_create_function_count() == count_after_first);
	CHECK(find_display_driver(DRIVER_NAME) == idx);
	CHECK(strcmp(DisplayServer::get_create_function_name(count_after_first - 1), "headless") == 0);
	CHECK(DisplayServer::get_create_function_rendering_drivers(idx) == Vector<String>{ "driver_v2" });

	DisplayServer::create(idx, "", DisplayServerEnums::WINDOW_MODE_WINDOWED, DisplayServerEnums::VSYNC_DISABLED, 0, nullptr, Vector2i(), DisplayServerEnums::SCREEN_PRIMARY, DisplayServerEnums::CONTEXT_EDITOR, 0, err);
	CHECK(display_create_v1_calls == 1);
	CHECK(display_create_v2_calls == 1);
}

TEST_CASE("[AccessibilityServer] register_create_function deduplicates by name") {
	static constexpr const char *DRIVER_NAME = "test_dedupe_a11y";
	a11y_create_v1_calls = 0;
	a11y_create_v2_calls = 0;

	const bool existed = find_a11y_driver(DRIVER_NAME) != -1;
	const int count_before = AccessibilityServer::get_create_function_count();

	AccessibilityServer::register_create_function(DRIVER_NAME, &a11y_create_v1);
	const int count_after_first = AccessibilityServer::get_create_function_count();
	CHECK(count_after_first == count_before + (existed ? 0 : 1));
	CHECK(strcmp(AccessibilityServer::get_create_function_name(count_after_first - 1), "dummy") == 0);

	const int idx = find_a11y_driver(DRIVER_NAME);
	REQUIRE(idx >= 0);

	Error err = OK;
	AccessibilityServer::create(idx, err);
	CHECK(a11y_create_v1_calls == 1);
	CHECK(a11y_create_v2_calls == 0);

	char duplicate_name[] = "test_dedupe_a11y";
	AccessibilityServer::register_create_function(duplicate_name, &a11y_create_v2);
	CHECK(AccessibilityServer::get_create_function_count() == count_after_first);
	CHECK(find_a11y_driver(DRIVER_NAME) == idx);
	CHECK(strcmp(AccessibilityServer::get_create_function_name(count_after_first - 1), "dummy") == 0);

	AccessibilityServer::create(idx, err);
	CHECK(a11y_create_v1_calls == 1);
	CHECK(a11y_create_v2_calls == 1);
}

} // namespace TestDisplayServer
