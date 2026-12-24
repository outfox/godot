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

namespace TestCrashHandler {

static void host_handler(int) {}

// The test process may already run its own crash handler; restore every signal even if a REQUIRE aborts.
struct SignalGuard {
	const int signals[3] = { SIGSEGV, SIGFPE, SIGILL };
	struct sigaction saved[3];

	SignalGuard() {
		for (int i = 0; i < 3; i++) {
			sigaction(signals[i], nullptr, &saved[i]);
		}
	}
	~SignalGuard() {
		for (int i = 0; i < 3; i++) {
			sigaction(signals[i], &saved[i], nullptr);
		}
	}
};

TEST_CASE("[CrashHandler] Keeps a signal handler installed by the host") {
	SignalGuard guard;

	struct sigaction host = {};
	host.sa_handler = host_handler;
	sigemptyset(&host.sa_mask);
	REQUIRE(sigaction(SIGILL, &host, nullptr) == 0);

	{
		CrashHandler handler;
		handler.initialize();

		struct sigaction current;
		REQUIRE(sigaction(SIGILL, nullptr, &current) == 0);
		CHECK(current.sa_handler == host_handler);

		handler.disable();
		REQUIRE(sigaction(SIGILL, nullptr, &current) == 0);
		CHECK(current.sa_handler == host_handler);
	}
}

// Linux defines CRASH_HANDLER_ENABLED in detect.py; macOS enables it in every debug build.
#if (defined(MACOS_ENABLED) || defined(CRASH_HANDLER_ENABLED)) && !defined(DISABLE_CRASH_HANDLER)
TEST_CASE("[CrashHandler] Installs over a default disposition and restores it") {
	SignalGuard guard;
	signal(SIGILL, SIG_DFL);

	{
		CrashHandler handler;
		handler.initialize();

		struct sigaction current;
		REQUIRE(sigaction(SIGILL, nullptr, &current) == 0);
		CHECK(current.sa_handler != SIG_DFL);

		handler.disable();
		REQUIRE(sigaction(SIGILL, nullptr, &current) == 0);
		CHECK(current.sa_handler == SIG_DFL);
	}
}

TEST_CASE("[CrashHandler] Keeps a host handler installed after initialize()") {
	SignalGuard guard;
	signal(SIGILL, SIG_DFL);

	{
		CrashHandler handler;
		handler.initialize();

		struct sigaction host = {};
		host.sa_handler = host_handler;
		sigemptyset(&host.sa_mask);
		REQUIRE(sigaction(SIGILL, &host, nullptr) == 0);

		handler.disable();
		struct sigaction current;
		REQUIRE(sigaction(SIGILL, nullptr, &current) == 0);
		CHECK(current.sa_handler == host_handler);
	}
}
#endif

} // namespace TestCrashHandler

#endif // (LINUXBSD_ENABLED || MACOS_ENABLED) && DEBUG_ENABLED
