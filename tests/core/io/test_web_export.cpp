/**************************************************************************/
/*  test_web_export.cpp                                                   */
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

TEST_FORCE_LINK(test_web_export)

#ifdef TOOLS_ENABLED

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "editor/export/editor_export.h"
#include "platform/web/export/export_plugin.h"
#include "tests/test_utils.h"

namespace TestWebExport {

TEST_CASE("[WebExport] Safe zip entry paths") {
	CHECK(EditorExportPlatformWeb::is_safe_zip_entry_path("godot.js"));
	CHECK(EditorExportPlatformWeb::is_safe_zip_entry_path("sub/godot.wasm"));
	CHECK(EditorExportPlatformWeb::is_safe_zip_entry_path("foo..bar.js"));
	CHECK(EditorExportPlatformWeb::is_safe_zip_entry_path("sub/..hidden/file..js"));

	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path(""));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path("/etc/passwd"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path("/godot.js"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path("foo\\bar.js"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path("..\\evil.js"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path(".."));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path("../evil.js"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path("sub/../evil.js"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path("sub/.."));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path("C:/evil.js"));
}

TEST_CASE("[WebExport] C# project detection covers .sln, .slnx, and .csproj") {
	const String base = TestUtils::get_temp_path("web_export_csharp_detect");
	Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);
	REQUIRE(da->make_dir_recursive(base) == OK);

	CHECK_FALSE(EditorExportPlatformWeb::has_csharp_project(base, "MyGame"));
	CHECK_FALSE(EditorExport::is_host_pack());

	for (const char *filename : { "MyGame.sln", "CustomName.slnx", "Other.csproj" }) {
		const String file_path = base.path_join(filename);
		Ref<FileAccess> f = FileAccess::open(file_path, FileAccess::WRITE);
		REQUIRE(f.is_valid());
		f.unref();
		CHECK(EditorExportPlatformWeb::has_csharp_project(base, "MyGame"));
		REQUIRE(da->remove(file_path) == OK);
		CHECK_FALSE(EditorExportPlatformWeb::has_csharp_project(base, "MyGame"));
	}

	da->remove(base);
}

} // namespace TestWebExport

#endif // TOOLS_ENABLED
