/**************************************************************************/
/*  test_server_registration.cpp                                          */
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

TEST_FORCE_LINK(test_server_registration)

#include "servers/display/accessibility_server.h"
#include "servers/display/display_server.h"

namespace TestServerRegistration {

template <Error result>
static DisplayServer *create_display(const String &, DisplayServerEnums::WindowMode, DisplayServerEnums::VSyncMode, uint32_t, const Point2i *, const Size2i &, int, DisplayServerEnums::Context, int64_t, Error &r_error) {
	r_error = result;
	return nullptr;
}

TEST_CASE("[DisplayServer] Re-registering a driver replaces its factory in place") {
	const char *name = "registration_test";
	const auto drivers = []() { return Vector<String>(); };
	DisplayServer::register_create_function(name, create_display<FAILED>, drivers);
	const int count = DisplayServer::get_create_function_count();
	const int index = count - 2; // The headless driver is always last.
	REQUIRE(String(DisplayServer::get_create_function_name(index)) == name);
	DisplayServer::register_create_function(name, create_display<ERR_UNAVAILABLE>, []() { return Vector<String>{ "dummy" }; });
	Error err = OK;
	CHECK(DisplayServer::create(index, "dummy", DisplayServerEnums::WINDOW_MODE_WINDOWED, DisplayServerEnums::VSYNC_ENABLED, 0, nullptr, Size2i(), 0, DisplayServerEnums::CONTEXT_ENGINE, 0, err) == nullptr);
	CHECK(err == ERR_UNAVAILABLE);
	CHECK(DisplayServer::get_create_function_count() == count);
	CHECK(DisplayServer::get_create_function_rendering_drivers(index) == Vector<String>{ "dummy" });
}

TEST_CASE("[AccessibilityServer] Re-registering a driver replaces its factory in place") {
	const char *name = "registration_test";
	AccessibilityServer::register_create_function(name, [](Error &r_error) -> AccessibilityServer * {
		r_error = FAILED;
		return nullptr;
	});
	const int count = AccessibilityServer::get_create_function_count();
	const int index = count - 2; // The dummy server is always last.
	REQUIRE(String(AccessibilityServer::get_create_function_name(index)) == name);
	AccessibilityServer::register_create_function(name, [](Error &r_error) -> AccessibilityServer * {
		r_error = ERR_UNAVAILABLE;
		return nullptr;
	});
	Error err = OK;
	CHECK(AccessibilityServer::create(index, err) == nullptr);
	CHECK(err == ERR_UNAVAILABLE);
	CHECK(AccessibilityServer::get_create_function_count() == count);
}

} // namespace TestServerRegistration
