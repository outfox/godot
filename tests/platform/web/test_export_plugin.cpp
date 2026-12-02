/**************************************************************************/
/*  test_export_plugin.cpp                                                */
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

TEST_FORCE_LINK(test_export_plugin)

#ifdef TOOLS_ENABLED

#include "editor/export/editor_export.h"
#include "editor/export/editor_export_plugin.h"
#include "platform/web/export/export_plugin.h"

namespace TestWebExportPlugin {

TEST_CASE("[Editor][Web] Template zip entry paths are checked against zip-slip") {
	CHECK(EditorExportPlatformWeb::is_safe_template_path("godot.js"));
	CHECK(EditorExportPlatformWeb::is_safe_template_path("libgodot/godot.wasm"));
	CHECK(EditorExportPlatformWeb::is_safe_template_path("dir/..name/a..b"));

	CHECK_FALSE(EditorExportPlatformWeb::is_safe_template_path(""));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_template_path("C:/godot.js"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_template_path("/etc/passwd"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_template_path("..\\evil.js"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_template_path("a\\b.js"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_template_path("../evil.js"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_template_path("a/../../evil.js"));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_template_path("a/.."));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_template_path(".."));
}

TEST_CASE("[Editor][Web] A template entry renamed to the export name stays inside the export directory") {
	CHECK(EditorExportPlatformWeb::is_safe_template_path(String("godot/evil.js").replace("godot", "game")));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_template_path(String("godot/evil.js").replace("godot", "..")));
}

class DotNetFeatureStubPlugin : public EditorExportPlugin {
public:
	String get_name() const override { return "DotNetFeatureStub"; }
	PackedStringArray _get_export_features(const Ref<EditorExportPlatform> &p_platform, bool p_debug) const override {
		REQUIRE(get_export_preset().is_valid());
		CHECK(get_export_preset()->get_platform() == p_platform);
		return PackedStringArray({ "dotnet" });
	}
};

TEST_CASE("[WebExport] C# web pack, zip, and patch exports require --2dog-host-pack") {
	CHECK_FALSE(EditorExport::is_host_pack());

	bool created_singleton = false;
	EditorExport *ee = EditorExport::get_singleton();
	if (!ee) {
		ee = memnew(EditorExport);
		created_singleton = true;
	}

	Ref<DotNetFeatureStubPlugin> dotnet_plugin;
	dotnet_plugin.instantiate();
	ee->add_export_plugin(dotnet_plugin);

	Ref<EditorExportPlatformWeb> web_platform;
	web_platform.instantiate();
	Ref<EditorExportPreset> preset = web_platform->create_preset();

	CHECK(web_platform->export_pack(preset, true, "unused.pck") == ERR_UNAVAILABLE);
	CHECK(web_platform->export_zip(preset, true, "unused.zip") == ERR_UNAVAILABLE);
	CHECK(web_platform->export_pack_patch(preset, true, "unused.pck") == ERR_UNAVAILABLE);
	CHECK(web_platform->export_zip_patch(preset, true, "unused.zip") == ERR_UNAVAILABLE);

	ee->remove_export_plugin(dotnet_plugin);
	if (created_singleton) {
		memdelete(ee);
	}
}

} // namespace TestWebExportPlugin

#endif // TOOLS_ENABLED
