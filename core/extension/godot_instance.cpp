/**************************************************************************/
/*  godot_instance.cpp                                                    */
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

#include "godot_instance.h"

#include "core/core_globals.h"
#include "core/extension/gdextension_manager.h"
#include "core/object/class_db.h"
#include "core/os/main_loop.h"
#include "core/os/os.h"
#include "main/main.h"
#include "servers/display/display_server.h"

#ifdef LIBGODOT_ENABLED
#include "core/extension/libgodot.h"
#include "core/profiling/profiling.h"
#include <cstdlib>
#endif

void GodotInstance::_bind_methods() {
	ClassDB::bind_method(D_METHOD("start"), &GodotInstance::start);
	ClassDB::bind_method(D_METHOD("is_started"), &GodotInstance::is_started);
	ClassDB::bind_method(D_METHOD("iteration"), &GodotInstance::iteration);
	ClassDB::bind_method(D_METHOD("iteration_with_delta", "delta_seconds"), &GodotInstance::iteration_with_delta);
	ClassDB::bind_method(D_METHOD("focus_in"), &GodotInstance::focus_in);
	ClassDB::bind_method(D_METHOD("focus_out"), &GodotInstance::focus_out);
	ClassDB::bind_method(D_METHOD("pause"), &GodotInstance::pause);
	ClassDB::bind_method(D_METHOD("resume"), &GodotInstance::resume);
}

GodotInstance::GodotInstance() {
}

GodotInstance::~GodotInstance() {
}

bool GodotInstance::initialize() {
	if (CoreGlobals::global_load_status_libgodot == GDExtensionManager::LoadStatus::LOAD_STATUS_OK) {
		print_verbose("Godot Instance: embedded extension loaded successfully.");
		return true;
	}
	print_verbose("Godot Instance: embedded extension failed to load.");
	return false;
}

bool GodotInstance::start() {
	print_verbose("GodotInstance::start()");
	ERR_FAIL_COND_V_MSG(start_attempted, false, "GodotInstance may only be started once.");
	start_attempted = true;

	Error err = Main::setup2();
	if (err != OK) {
		return false;
	}
	started = Main::start() == EXIT_SUCCESS;
	if (started) {
		if (OS::get_singleton()->get_main_loop()) {
			OS::get_singleton()->get_main_loop()->initialize();
		}
		// 2dog: register hidden windows as additional outputs so display servers keep presenting.
		if (OS::get_singleton()->is_hidden_window() && DisplayServer::get_singleton()) {
			DisplayServer::get_singleton()->register_additional_output(this);
		}
	}
	return started;
}

bool GodotInstance::is_started() {
	return started;
}

bool GodotInstance::iteration() {
	return _iteration(-1.0);
}

bool GodotInstance::iteration_with_delta(double p_delta_seconds) {
	ERR_FAIL_COND_V_MSG(!Math::is_finite(p_delta_seconds) || p_delta_seconds < 0.0, false, "Iteration delta must be finite and nonnegative.");
	return _iteration(p_delta_seconds);
}

bool GodotInstance::_iteration(double p_delta_seconds) {
	ERR_FAIL_COND_V_MSG(!started, true, "GodotInstance must be started before iteration.");

	DisplayServer::get_singleton()->process_events();
	return Main::iteration(p_delta_seconds);
}

void GodotInstance::stop() {
	print_verbose("GodotInstance::stop()");
	if (started) {
		// 2dog: paired with the --hidden-window registration in start().
		if (OS::get_singleton()->is_hidden_window() && DisplayServer::get_singleton()) {
			DisplayServer::get_singleton()->unregister_additional_output(this);
		}
		if (OS::get_singleton()->get_main_loop()) {
			OS::get_singleton()->get_main_loop()->finalize();
		}
	}
	started = false;
}

void GodotInstance::focus_out() {
	print_verbose("GodotInstance::focus_out()");
	if (started) {
		if (OS::get_singleton()->get_main_loop()) {
			OS::get_singleton()->get_main_loop()->notification(MainLoop::NOTIFICATION_APPLICATION_FOCUS_OUT);
		}
	}
}

void GodotInstance::focus_in() {
	print_verbose("GodotInstance::focus_in()");
	if (started) {
		if (OS::get_singleton()->get_main_loop()) {
			OS::get_singleton()->get_main_loop()->notification(MainLoop::NOTIFICATION_APPLICATION_FOCUS_IN);
		}
	}
}

void GodotInstance::pause() {
	print_verbose("GodotInstance::pause()");
	if (started) {
		if (OS::get_singleton()->get_main_loop()) {
			OS::get_singleton()->get_main_loop()->notification(MainLoop::NOTIFICATION_APPLICATION_PAUSED);
		}
	}
}

void GodotInstance::resume() {
	print_verbose("GodotInstance::resume()");
	if (started) {
		if (OS::get_singleton()->get_main_loop()) {
			OS::get_singleton()->get_main_loop()->notification(MainLoop::NOTIFICATION_APPLICATION_RESUMED);
		}
	}
}

#ifdef LIBGODOT_ENABLED

static libgodot_error_callback error_callback = nullptr;
static void *error_callback_userdata = nullptr;

static void forward_error(void *, const char *p_function, const char *p_file, int p_line, const char *p_error, const char *p_message, bool p_editor_notify, ErrorHandlerType p_type) {
	error_callback(error_callback_userdata, p_function, p_file, p_line, p_error, p_message, p_editor_notify, (int)p_type);
}

static ErrorHandlerList error_handler = { forward_error, nullptr, nullptr };

LIBGODOT_API void libgodot_set_error_callback(libgodot_error_callback p_callback, void *p_userdata) {
	// 2dog: handlers run under the same global lock, so none is in flight once this returns.
	remove_error_handler(&error_handler);
	error_callback = p_callback;
	error_callback_userdata = p_userdata;
	if (p_callback) {
		add_error_handler(&error_handler);
	}
}

#if defined(WINDOWS_ENABLED) || defined(LINUXBSD_ENABLED) || defined(MACOS_ENABLED)

static OS *desktop_os = nullptr;
static GodotInstance *desktop_instance = nullptr;

static void reset_libgodot_globals() {
	CoreGlobals::global_init_func_libgodot = nullptr;
	CoreGlobals::global_project_settings_function = nullptr;
	CoreGlobals::global_world_init_function = nullptr;
	CoreGlobals::libgodot_host_instance = false;
}

GDExtensionObjectPtr libgodot_desktop_create_instance(int p_argc, char *p_argv[], GDExtensionInitializationFunction p_init_func, OS *(*p_create_os)(const char *, int, char **)) {
	ERR_FAIL_COND_V_MSG(desktop_instance != nullptr || desktop_os != nullptr, nullptr, "Only one Godot Instance may be created at a time.");
	ERR_FAIL_COND_V_MSG(p_argc < 0 || (p_argc > 0 && p_argv == nullptr), nullptr, "Invalid command-line arguments.");
	for (int i = 0; i < p_argc; i++) {
		ERR_FAIL_NULL_V_MSG(p_argv[i], nullptr, "Invalid command-line arguments.");
	}

	const char *execpath = p_argc > 0 ? p_argv[0] : "libgodot";
	int remaining_argc = p_argc > 1 ? p_argc - 1 : 0;
	char **remaining_argv = remaining_argc > 0 ? &p_argv[1] : nullptr;

	CoreGlobals::global_init_func_libgodot = p_init_func;
	CoreGlobals::engine_reinit_enabled = true;
	CoreGlobals::libgodot_host_instance = true;

	godot_init_profiler();
	desktop_os = p_create_os(execpath, remaining_argc, remaining_argv);

	Error err = Main::setup(execpath, remaining_argc, remaining_argv, false);
	if (err != OK) {
		delete desktop_os;
		desktop_os = nullptr;
		reset_libgodot_globals();
		godot_cleanup_profiler();
		return nullptr;
	}

	desktop_instance = memnew(GodotInstance);
	if (!desktop_instance->initialize()) {
		memdelete(desktop_instance);
		desktop_instance = nullptr;
		Main::cleanup();
		delete desktop_os;
		desktop_os = nullptr;
		reset_libgodot_globals();
		godot_cleanup_profiler();
		return nullptr;
	}

	return (GDExtensionObjectPtr)desktop_instance;
}

LIBGODOT_API void libgodot_destroy_godot_instance(GDExtensionObjectPtr p_godot_instance) {
	ERR_FAIL_NULL_MSG(p_godot_instance, "Cannot destroy a null GodotInstance.");
	GodotInstance *godot_instance = static_cast<GodotInstance *>(p_godot_instance);
	ERR_FAIL_COND_MSG(desktop_instance != godot_instance, "GodotInstance pointer does not match the active instance.");
	godot_instance->stop();
	memdelete(godot_instance);
	desktop_instance = nullptr;
	Main::cleanup();
	delete desktop_os;
	desktop_os = nullptr;
	reset_libgodot_globals();
	godot_cleanup_profiler();
}

#ifdef TOOLS_ENABLED

int libgodot_desktop_run_editor_lifecycle(OS *p_os, int p_argc, char **p_argv, void (*p_run)(OS *)) {
	Error err = Main::setup("libgodot", p_argc, p_argv);
	if (err != OK) {
		return (err == ERR_HELP) ? EXIT_SUCCESS : EXIT_FAILURE;
	}

	if (Main::start() == EXIT_SUCCESS) {
		p_run(p_os);
	} else {
		p_os->set_exit_code(EXIT_FAILURE);
	}
	Main::cleanup();

	return p_os->get_exit_code();
}

static int run_desktop_editor_command(const Vector<char *> &p_base_argv, int p_extra_argc, const char *p_extra_argv[], const Vector<char *> &p_tail_argv, int (*p_run_editor)(int, char **)) {
	ERR_FAIL_COND_V_MSG(p_extra_argc < 0 || (p_extra_argc > 0 && p_extra_argv == nullptr), EXIT_FAILURE, "Invalid command-line arguments.");
	ERR_FAIL_COND_V_MSG(desktop_instance != nullptr || desktop_os != nullptr, EXIT_FAILURE,
			"Editor commands cannot run while a Godot instance exists in this process.");

	Vector<char *> argv = p_base_argv;
	for (int i = 0; i < p_extra_argc; i++) {
		ERR_FAIL_NULL_V_MSG(p_extra_argv[i], EXIT_FAILURE, "Invalid command-line arguments.");
		argv.push_back(const_cast<char *>(p_extra_argv[i]));
	}
	argv.append_array(p_tail_argv);

	// 2dog: keep ClassDB valid for later engine instances; never load a previous host's extension.
	reset_libgodot_globals();
	CoreGlobals::engine_reinit_enabled = true;

	godot_init_profiler();
	int exit_code = p_run_editor(argv.size(), argv.ptrw());
	godot_cleanup_profiler();
	return exit_code;
}

int libgodot_desktop_import_project(const char *p_project_path, int p_extra_argc, const char *p_extra_argv[], int (*p_run_editor)(int, char **)) {
	ERR_FAIL_NULL_V(p_project_path, EXIT_FAILURE);
	Vector<char *> base_argv = {
		const_cast<char *>("--headless"),
		const_cast<char *>("--import"),
		const_cast<char *>("--path"),
		const_cast<char *>(p_project_path),
	};
	return run_desktop_editor_command(base_argv, p_extra_argc, p_extra_argv, {}, p_run_editor);
}

int libgodot_desktop_export_pack(const char *p_project_path, const char *p_preset, const char *p_output_path, int p_extra_argc, const char *p_extra_argv[], int (*p_run_editor)(int, char **)) {
	ERR_FAIL_NULL_V(p_project_path, EXIT_FAILURE);
	ERR_FAIL_NULL_V(p_preset, EXIT_FAILURE);
	ERR_FAIL_NULL_V(p_output_path, EXIT_FAILURE);
	// 2dog: an explicit --rendering-driver in extra args keeps a window-less rendering device for the shader baker.
	Vector<char *> base_argv = {
		const_cast<char *>("--headless"),
		const_cast<char *>("--export-pack"),
		const_cast<char *>(p_preset),
		const_cast<char *>(p_output_path),
		const_cast<char *>("--path"),
		const_cast<char *>(p_project_path),
	};
	// 2dog: single writer of the host-pack user flag; read via EditorExport::is_host_pack().
	Vector<char *> tail_argv = {
		const_cast<char *>("++"),
		const_cast<char *>("--2dog-host-pack"),
	};
	return run_desktop_editor_command(base_argv, p_extra_argc, p_extra_argv, tail_argv, p_run_editor);
}

#endif // TOOLS_ENABLED

#else // Non-desktop library platforms (iOS, Android, Web, visionOS).

LIBGODOT_API int libgodot_import_project(const char *, int, const char *[]) {
	return -1;
}

LIBGODOT_API int libgodot_export_pack(const char *, const char *, const char *, int, const char *[]) {
	return -1;
}

#endif // Desktop vs non-desktop.

#endif // LIBGODOT_ENABLED
