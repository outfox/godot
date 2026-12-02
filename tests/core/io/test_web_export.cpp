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

#include "editor/export/editor_export.h"
#include "editor/export/editor_export_plugin.h"
#include "editor/file_system/editor_paths.h"
#include "platform/web/export/export_plugin.h"

namespace TestWebExport {

class DotNetFeatureStubPlugin : public EditorExportPlugin {
public:
	String get_name() const override { return "DotNetFeatureStub"; }
	PackedStringArray _get_export_features(const Ref<EditorExportPlatform> &p_platform, bool p_debug) const override {
		return PackedStringArray({ "dotnet" });
	}
};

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

	// Post-substitution output paths must also stay within the export directory.
	CHECK(EditorExportPlatformWeb::is_safe_zip_entry_path(String("godot/app.js").replace("godot", "game")));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path(String("godot/evil.js").replace("godot", "..")));
	CHECK_FALSE(EditorExportPlatformWeb::is_safe_zip_entry_path(String("godot.js").replace("godot", "../evil")));
}

TEST_CASE("[SceneTree][Editor][WebExport] C# web pack, zip, and patch exports require --2dog-host-pack") {
	CHECK_FALSE(EditorExport::is_host_pack());

	const bool had_singleton = EditorExport::get_singleton() != nullptr;
	{
		bool created_singleton = false;
		EditorExport *ee = EditorExport::get_singleton();
		if (!ee) {
			ee = memnew(EditorExport);
			created_singleton = true;
		}

		Ref<DotNetFeatureStubPlugin> dotnet_plugin;
		dotnet_plugin.instantiate();
		bool plugin_registered = false;
		struct CleanupGuard {
			EditorExport *ee = nullptr;
			Ref<DotNetFeatureStubPlugin> *plugin = nullptr;
			bool *registered = nullptr;
			bool created = false;
			~CleanupGuard() {
				if (ee && registered && *registered && plugin) {
					ee->remove_export_plugin(*plugin);
				}
				if (created && ee) {
					memdelete(ee);
				}
			}
		} cleanup{ ee, &dotnet_plugin, &plugin_registered, created_singleton };

		ee->add_export_plugin(dotnet_plugin);
		plugin_registered = true;

		Ref<EditorExportPlatformWeb> web_platform;
		web_platform.instantiate();
		Ref<EditorExportPreset> preset = web_platform->create_preset();

		ERR_PRINT_OFF;
		CHECK(web_platform->export_pack(preset, true, "unused.pck") == ERR_UNAVAILABLE);
		CHECK(web_platform->export_zip(preset, true, "unused.zip") == ERR_UNAVAILABLE);
		CHECK(web_platform->export_pack_patch(preset, true, "unused.pck") == ERR_UNAVAILABLE);
		CHECK(web_platform->export_zip_patch(preset, true, "unused.zip") == ERR_UNAVAILABLE);
		ERR_PRINT_ON;

#ifdef MODULE_MONO_ENABLED
		String cfg_err;
		bool missing_templates = false;
		CHECK_FALSE(web_platform->has_valid_export_configuration(preset, cfg_err, missing_templates, true));
		CHECK_FALSE(missing_templates);
		CHECK(cfg_err.contains("C# web exports"));
#endif

		// Non-C# projects must pass the C# guard on both config validation and pack/patch export entry points.
		ee->remove_export_plugin(dotnet_plugin);
		plugin_registered = false;

		String non_cs_err;
		bool non_cs_missing = false;
		web_platform->has_valid_export_configuration(preset, non_cs_err, non_cs_missing, true);
		CHECK_FALSE(non_cs_err.contains("C# web exports"));

		const String unwritable_pack = EditorPaths::get_singleton()->get_temp_dir().path_join("nonexistent_2dog_dir/unused.pck");
		const Vector<String> missing_patch = { "nonexistent_2dog_patch.pck" };
		ERR_PRINT_OFF;
		CHECK(web_platform->export_pack(preset, true, unwritable_pack) == ERR_CANT_CREATE);
		CHECK(web_platform->export_pack_patch(preset, true, "unused.pck", missing_patch) == ERR_FILE_UNRECOGNIZED);
		CHECK(web_platform->export_zip_patch(preset, true, "unused.zip", missing_patch) == ERR_FILE_UNRECOGNIZED);
		ERR_PRINT_ON;
	}
	if (!had_singleton) {
		CHECK(EditorExport::get_singleton() == nullptr);
	}
}

} // namespace TestWebExport

#endif // TOOLS_ENABLED
