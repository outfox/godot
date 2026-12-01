/**************************************************************************/
/*  libgodot_macos.mm                                                     */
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

#include "os_macos.h"

#include "core/extension/godot_instance.h"
#include "core/extension/libgodot.h"

static OS *create_os_macos(const char *p_execpath, int p_argc, char **p_argv) {
	// 2dog: avoid AppKit when the embedded host requests a headless display driver.
	bool is_headless = false;
	for (int i = 0; i < p_argc; i++) {
		for (size_t j = 0; j < std::size(OS_MacOS::headless_args); j++) {
			if (strcmp(OS_MacOS::headless_args[j], p_argv[i]) == 0) {
				is_headless = true;
				break;
			}
		}
		if (i < p_argc - 1 && strcmp("--display-driver", p_argv[i]) == 0 && strcmp("headless", p_argv[i + 1]) == 0) {
			is_headless = true;
		}
		if (is_headless) {
			break;
		}
	}

	if (is_headless) {
		return new OS_MacOS_Headless(p_execpath, p_argc, p_argv);
	}
	return new OS_MacOS_NSApp(p_execpath, p_argc, p_argv);
}

#ifdef TOOLS_ENABLED
static int run_editor_macos(int p_argc, char **p_argv) {
	// 2dog: OS_MacOS_Headless::run owns setup and cleanup through the AppKit-free headless OS.
	OS_MacOS_Headless editor_os("libgodot", p_argc, p_argv);
	editor_os.run();
	return editor_os.get_exit_code();
}
#endif

GDExtensionObjectPtr libgodot_create_godot_instance(int p_argc, char *p_argv[], GDExtensionInitializationFunction p_init_func) {
	@autoreleasepool {
		return libgodot_desktop_create_instance(p_argc, p_argv, p_init_func, create_os_macos);
	}
}

int libgodot_import_project(const char *p_project_path, int p_extra_argc, const char *p_extra_argv[]) {
#ifndef TOOLS_ENABLED
	return -1;
#else
	return libgodot_desktop_import_project(p_project_path, p_extra_argc, p_extra_argv, run_editor_macos);
#endif
}

int libgodot_export_pack(const char *p_project_path, const char *p_preset, const char *p_output_path, int p_extra_argc, const char *p_extra_argv[]) {
#ifndef TOOLS_ENABLED
	return -1;
#else
	return libgodot_desktop_export_pack(p_project_path, p_preset, p_output_path, p_extra_argc, p_extra_argv, run_editor_macos);
#endif
}
