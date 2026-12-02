// SPDX-License-Identifier: MIT
// 2dog: Layer 2 C host test for libgodot embedded GDExtension lifecycle, re-init, error callback, and edge cases.

#if defined(__linux__) || defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#endif

#include "core/extension/libgodot.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                         \
	do {                                                                                    \
		if (!(cond)) {                                                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
			return 1;                                                                       \
		}                                                                                   \
	} while (0)

typedef struct { uint64_t data[8]; } GVariant;
typedef struct { uint64_t data[2]; } GString;

static GDExtensionInterfaceVariantCall fn_variant_call;
static GDExtensionInterfaceVariantDestroy fn_variant_destroy;
static GDExtensionInterfaceVariantGetPtrDestructor fn_get_dtor;
static GDExtensionInterfaceGetVariantFromTypeConstructor fn_from_type;
static GDExtensionInterfaceGetVariantToTypeConstructor fn_to_type;
static GDExtensionInterfaceGlobalGetSingleton fn_get_singleton;
static GDExtensionInterfaceStringNewWithUtf8Chars fn_str_new;
static GDExtensionInterfaceStringNameNewWithUtf8Chars fn_sn_new;

static char events[8];
static int event_count = 0;
static int64_t read_setting_val = 0;
static int error_count = 0;
static int error_userdata_tag = 0x2d09;

#if defined(__linux__) || defined(__APPLE__)
static void host_sigill_handler(int p_sig) { (void)p_sig; }
#endif

static void record_event(char c) {
	if (event_count < (int)(sizeof(events) - 1)) {
		events[event_count++] = c;
		events[event_count] = '\0';
	}
}

static void on_error(void *p_userdata, const char *p_fn, const char *p_file, int p_line, const char *p_err, const char *p_msg, bool p_notify, int p_type) {
	(void)p_fn; (void)p_file; (void)p_line; (void)p_err; (void)p_msg; (void)p_notify; (void)p_type;
	if (p_userdata == &error_userdata_tag) {
		error_count++;
	}
}

static GVariant call_obj(GDExtensionObjectPtr obj, const char *method, const GDExtensionConstVariantPtr *args, int argc) {
	GVariant self, ret;
	GString sn;
	fn_from_type(GDEXTENSION_VARIANT_TYPE_OBJECT)(&self, &obj);
	fn_sn_new(&sn, method);
	GDExtensionCallError err = { GDEXTENSION_CALL_OK, 0, 0 };
	fn_variant_call(&self, &sn, args, argc, &ret, &err);
	fn_get_dtor(GDEXTENSION_VARIANT_TYPE_STRING_NAME)(&sn);
	fn_variant_destroy(&self);
	return ret;
}

static GDExtensionObjectPtr get_project_settings(void) {
	GString sn;
	fn_sn_new(&sn, "ProjectSettings");
	GDExtensionObjectPtr ps = fn_get_singleton(&sn);
	fn_get_dtor(GDEXTENSION_VARIANT_TYPE_STRING_NAME)(&sn);
	return ps;
}

static GDExtensionBool on_project_settings(void) {
	record_event('P');
	GDExtensionObjectPtr ps = get_project_settings();
	GString key_s;
	GVariant key_v, val_v;
	int64_t val = 42;
	fn_str_new(&key_s, "2dog_test/overridden_value");
	fn_from_type(GDEXTENSION_VARIANT_TYPE_STRING)(&key_v, &key_s);
	fn_from_type(GDEXTENSION_VARIANT_TYPE_INT)(&val_v, &val);
	const GDExtensionConstVariantPtr args[2] = { &key_v, &val_v };
	GVariant ret = call_obj(ps, "set_setting", args, 2);
	fn_variant_destroy(&ret);
	fn_variant_destroy(&val_v);
	fn_variant_destroy(&key_v);
	fn_get_dtor(GDEXTENSION_VARIANT_TYPE_STRING)(&key_s);
	return 1; // Skip project.godot on a fixture without one.
}

static void on_world_init(void) {
	record_event('W');
	GDExtensionObjectPtr ps = get_project_settings();
	GString key_s;
	GVariant key_v;
	fn_str_new(&key_s, "2dog_test/overridden_value");
	fn_from_type(GDEXTENSION_VARIANT_TYPE_STRING)(&key_v, &key_s);
	const GDExtensionConstVariantPtr args[1] = { &key_v };
	GVariant ret = call_obj(ps, "get_setting", args, 1);
	read_setting_val = 0;
	fn_to_type(GDEXTENSION_VARIANT_TYPE_INT)(&read_setting_val, &ret);
	fn_variant_destroy(&ret);
	fn_variant_destroy(&key_v);
	fn_get_dtor(GDEXTENSION_VARIANT_TYPE_STRING)(&key_s);
}

static void on_frame(void) {
	if (event_count == 2) {
		record_event('F');
	}
}

static void on_init(void *u, GDExtensionInitializationLevel l) { (void)u; (void)l; }
static void on_deinit(void *u, GDExtensionInitializationLevel l) { (void)u; (void)l; }

static GDExtensionBool host_init(GDExtensionInterfaceGetProcAddress get_proc, GDExtensionClassLibraryPtr lib, GDExtensionInitialization *init) {
	fn_variant_call = (GDExtensionInterfaceVariantCall)get_proc("variant_call");
	fn_variant_destroy = (GDExtensionInterfaceVariantDestroy)get_proc("variant_destroy");
	fn_get_dtor = (GDExtensionInterfaceVariantGetPtrDestructor)get_proc("variant_get_ptr_destructor");
	fn_from_type = (GDExtensionInterfaceGetVariantFromTypeConstructor)get_proc("get_variant_from_type_constructor");
	fn_to_type = (GDExtensionInterfaceGetVariantToTypeConstructor)get_proc("get_variant_to_type_constructor");
	fn_get_singleton = (GDExtensionInterfaceGlobalGetSingleton)get_proc("global_get_singleton");
	fn_str_new = (GDExtensionInterfaceStringNewWithUtf8Chars)get_proc("string_new_with_utf8_chars");
	fn_sn_new = (GDExtensionInterfaceStringNameNewWithUtf8Chars)get_proc("string_name_new_with_utf8_chars");
	GDExtensionInterfaceRegisterLibgodotCallbacks reg_lg = (GDExtensionInterfaceRegisterLibgodotCallbacks)get_proc("register_libgodot_callbacks");
	GDExtensionInterfaceRegisterMainLoopCallbacks reg_ml = (GDExtensionInterfaceRegisterMainLoopCallbacks)get_proc("register_main_loop_callbacks");
	GDExtensionLibGodotCallbacks lg_cbs = { on_project_settings, on_world_init };
	GDExtensionMainLoopCallbacks ml_cbs = { NULL, NULL, on_frame };
	reg_lg(lib, &lg_cbs);
	reg_ml(lib, &ml_cbs);
	init->initialize = on_init;
	init->deinitialize = on_deinit;
	init->minimum_initialization_level = GDEXTENSION_INITIALIZATION_CORE;
	return 1;
}

static bool call_bool(GDExtensionObjectPtr inst, const char *method, bool has_delta, double delta) {
	GVariant dv, ret;
	const GDExtensionConstVariantPtr args[1] = { &dv };
	if (has_delta) {
		fn_from_type(GDEXTENSION_VARIANT_TYPE_FLOAT)(&dv, &delta);
		ret = call_obj(inst, method, args, 1);
		fn_variant_destroy(&dv);
	} else {
		ret = call_obj(inst, method, NULL, 0);
	}
	bool out = false;
	fn_to_type(GDEXTENSION_VARIANT_TYPE_BOOL)(&out, &ret);
	fn_variant_destroy(&ret);
	return out;
}

int main(int argc, char *argv[]) {
	const char *proj_dir = (argc > 1) ? argv[1] : ".";
	char *args[] = { (char *)"test_libgodot_host", (char *)"--headless", (char *)"--audio-driver", (char *)"Dummy", (char *)"--path", (char *)proj_dir };
	int nargs = (int)(sizeof(args) / sizeof(args[0]));

	// Item 35: error callback receives engine errors.
	libgodot_set_error_callback(on_error, &error_userdata_tag);

#if defined(__linux__) || defined(__APPLE__)
	// Item 34: libgodot must preserve a signal handler installed by the host.
	struct sigaction host_sa;
	memset(&host_sa, 0, sizeof(host_sa));
	host_sa.sa_handler = host_sigill_handler;
	sigemptyset(&host_sa.sa_mask);
	CHECK(sigaction(SIGILL, &host_sa, NULL) == 0);
#endif

	// Item 32: argc validation, null/wrong destroy, and null init func resets CoreGlobals.
	CHECK(libgodot_create_godot_instance(-1, NULL, host_init) == NULL);
	CHECK(libgodot_create_godot_instance(1, NULL, host_init) == NULL);
	libgodot_destroy_godot_instance(NULL);
	libgodot_destroy_godot_instance((GDExtensionObjectPtr)(uintptr_t)0x1234);
	CHECK(libgodot_create_godot_instance(nargs, args, NULL) == NULL);

	// Create twice to verify full re-init, callback order (P -> W -> F), and override without project.godot.
	for (int run = 0; run < 2; run++) {
		event_count = 0;
		events[0] = '\0';
		read_setting_val = 0;

		GDExtensionObjectPtr inst = libgodot_create_godot_instance(nargs, args, host_init);
		CHECK(inst != NULL);
		CHECK(call_bool(inst, "start", false, 0.0));

		// Item 3 & 35: NaN and negative host deltas log errors via the callback and do not quit (return false).
		int before_err = error_count;
		CHECK(!call_bool(inst, "iteration_with_delta", true, (double)NAN));
		CHECK(!call_bool(inst, "iteration_with_delta", true, -0.1));
		CHECK(error_count >= before_err + 2);

		// First valid frame advances main loop.
		CHECK(!call_bool(inst, "iteration_with_delta", true, 1.0 / 60.0));
		CHECK(strcmp(events, "PWF") == 0);
		CHECK(read_setting_val == 42);

		// Item 32: destroying a mismatched pointer logs an error without destroying the active instance.
		before_err = error_count;
		libgodot_destroy_godot_instance((GDExtensionObjectPtr)(uintptr_t)0x1234);
		CHECK(error_count > before_err);

		if (run == 1) {
			// Item 35: unregistering stops callbacks while the engine is still active.
			libgodot_set_error_callback(NULL, NULL);
			int final_errors = error_count;
			CHECK(!call_bool(inst, "iteration_with_delta", true, -0.1));
			CHECK(error_count == final_errors);
		}

		libgodot_destroy_godot_instance(inst);

#if defined(__linux__) || defined(__APPLE__)
		struct sigaction current_sa;
		CHECK(sigaction(SIGILL, NULL, &current_sa) == 0);
		CHECK(current_sa.sa_handler == host_sigill_handler);
#endif
	}

	printf("PASS: test_libgodot_host\n");
	return 0;
}
