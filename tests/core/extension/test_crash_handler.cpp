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

#if ((defined(LINUXBSD_ENABLED) && defined(CRASH_HANDLER_ENABLED)) || defined(MACOS_ENABLED)) && defined(DEBUG_ENABLED) && !defined(DISABLE_CRASH_HANDLER)

#if defined(LINUXBSD_ENABLED)
#include "platform/linuxbsd/crash_handler_linuxbsd.h"
#elif defined(MACOS_ENABLED)
#include "platform/macos/crash_handler_macos.h"
#endif

#include <csignal>

namespace TestCrashHandler {

static void host_handler(int) {}

TEST_CASE("[CrashHandler] Installs on default signals and preserves host-installed handlers") {
	// Save and restore every signal the crash handler may touch.
#if defined(MACOS_ENABLED)
	const int signals[] = { SIGSEGV, SIGFPE, SIGILL, SIGTRAP };
#else
	const int signals[] = { SIGSEGV, SIGFPE, SIGILL };
#endif
	constexpr int signal_count = sizeof(signals) / sizeof(signals[0]);
	struct sigaction saved[signal_count];
	for (int i = 0; i < signal_count; i++) {
		REQUIRE(sigaction(signals[i], nullptr, &saved[i]) == 0);
	}
	struct SignalRestoreGuard {
		const int *sigs;
		const struct sigaction *prev;
		int count;
		~SignalRestoreGuard() {
			for (int i = 0; i < count; i++) {
				sigaction(sigs[i], &prev[i], nullptr);
			}
		}
	} restore_guard{ signals, saved, signal_count };

	// Host owns SIGILL; all other crash signals start at SIG_DFL.
	struct sigaction host = {};
	host.sa_handler = host_handler;
	sigemptyset(&host.sa_mask);
	REQUIRE(sigaction(SIGILL, &host, nullptr) == 0);

	struct sigaction dfl = {};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	for (int i = 0; i < signal_count; i++) {
		if (signals[i] != SIGILL) {
			REQUIRE(sigaction(signals[i], &dfl, nullptr) == 0);
		}
	}

	{
		CrashHandler handler;
		handler.initialize();

		struct sigaction current;
		REQUIRE(sigaction(SIGILL, nullptr, &current) == 0);
		CHECK(current.sa_handler == host_handler);

		for (int i = 0; i < signal_count; i++) {
			if (signals[i] == SIGILL) {
				continue;
			}
			REQUIRE(sigaction(signals[i], nullptr, &current) == 0);
			CHECK_FALSE(current.sa_flags & SA_SIGINFO);
			CHECK(current.sa_handler != SIG_DFL);
			CHECK(current.sa_handler != host_handler);
		}

		handler.disable();

		REQUIRE(sigaction(SIGILL, nullptr, &current) == 0);
		CHECK(current.sa_handler == host_handler);

		for (int i = 0; i < signal_count; i++) {
			if (signals[i] == SIGILL) {
				continue;
			}
			REQUIRE(sigaction(signals[i], nullptr, &current) == 0);
			CHECK(current.sa_handler == SIG_DFL);
		}
	}
}

} // namespace TestCrashHandler

#endif // ((LINUXBSD_ENABLED && CRASH_HANDLER_ENABLED) || MACOS_ENABLED) && DEBUG_ENABLED && !DISABLE_CRASH_HANDLER
