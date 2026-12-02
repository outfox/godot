/**************************************************************************/
/*  test_crash_handler.cpp                                                */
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

TEST_FORCE_LINK(test_crash_handler)

#if (defined(LINUXBSD_ENABLED) || defined(MACOS_ENABLED)) && defined(DEBUG_ENABLED)

#ifdef MACOS_ENABLED
#include "platform/macos/crash_handler_macos.h"
#else
#include "platform/linuxbsd/crash_handler_linuxbsd.h"
#endif

#include <csignal>
#include <iterator>

namespace TestCrashHandler {

static void host_handler(int) {}
static void host_siginfo_handler(int, siginfo_t *, void *) {}

struct SavedDispositions {
	static constexpr int signals[] = {
		SIGSEGV,
		SIGFPE,
		SIGILL,
#ifdef MACOS_ENABLED
		SIGTRAP,
#endif
	};
	struct sigaction saved[std::size(signals)];

	SavedDispositions() {
		for (size_t i = 0; i < std::size(signals); i++) {
			REQUIRE(sigaction(signals[i], nullptr, &saved[i]) == 0);
		}
	}

	~SavedDispositions() {
		for (size_t i = 0; i < std::size(signals); i++) {
			CHECK(sigaction(signals[i], &saved[i], nullptr) == 0);
		}
	}
};

TEST_CASE("[CrashHandler] Keeps a signal disposition installed by the host") {
	SavedDispositions dispositions;
	struct sigaction host = {};
	sigemptyset(&host.sa_mask);
	SUBCASE("One-argument handler") {
		host.sa_handler = host_handler;
	}
	SUBCASE("Three-argument handler") {
		host.sa_flags = SA_SIGINFO;
		host.sa_sigaction = host_siginfo_handler;
	}
	SUBCASE("Ignored signal") {
		host.sa_handler = SIG_IGN;
	}
	REQUIRE(sigaction(SIGILL, &host, nullptr) == 0);

	CrashHandler handler;
	handler.initialize();
	for (int i = 0; i < 2; i++) {
		struct sigaction current;
		REQUIRE(sigaction(SIGILL, nullptr, &current) == 0);
		if (host.sa_flags & SA_SIGINFO) {
			CHECK((current.sa_flags & SA_SIGINFO) != 0);
			CHECK(current.sa_sigaction == host.sa_sigaction);
		} else {
			CHECK(current.sa_handler == host.sa_handler);
		}
		handler.disable();
	}
}

#if (defined(MACOS_ENABLED) || defined(CRASH_HANDLER_ENABLED)) && !defined(DISABLE_CRASH_HANDLER)
TEST_CASE("[CrashHandler] Installs over a default disposition and restores it") {
	SavedDispositions dispositions;
	struct sigaction action = {};
	sigemptyset(&action.sa_mask);
	action.sa_handler = SIG_DFL;
	SUBCASE("Default flags") {}
	SUBCASE("SA_SIGINFO retained on default disposition") {
		action.sa_flags = SA_SIGINFO;
	}
	REQUIRE(sigaction(SIGILL, &action, nullptr) == 0);

	CrashHandler handler;
	handler.initialize();
	struct sigaction current;
	REQUIRE(sigaction(SIGILL, nullptr, &current) == 0);
	CHECK(current.sa_handler != SIG_DFL);

	handler.disable();
	REQUIRE(sigaction(SIGILL, nullptr, &current) == 0);
	CHECK(current.sa_handler == SIG_DFL);
}
#endif

} // namespace TestCrashHandler

#endif // (LINUXBSD_ENABLED || MACOS_ENABLED) && DEBUG_ENABLED
