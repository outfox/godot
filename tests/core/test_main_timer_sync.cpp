/**************************************************************************/
/*  test_main_timer_sync.cpp                                              */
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

TEST_FORCE_LINK(test_main_timer_sync)

#include "core/os/os.h"
#include "main/main_timer_sync.h"

namespace TestMainTimerSync {

TEST_CASE("[MainTimerSync] advance_with_delta accumulates sub-tick fractions") {
	MainTimerSync sync;
	const double tick = 1.0 / 60.0;

	MainFrameTime frame = sync.advance_with_delta(0.0, 60, 8);
	CHECK(frame.process_step == doctest::Approx(0.0));
	CHECK(frame.physics_steps == 0);
	CHECK(frame.interpolation_fraction == doctest::Approx(0.0));

	frame = sync.advance_with_delta(0.5 * tick, 60, 8);
	CHECK(frame.process_step == doctest::Approx(0.5 * tick));
	CHECK(frame.physics_steps == 0);
	CHECK(frame.interpolation_fraction == doctest::Approx(0.5));

	frame = sync.advance_with_delta(0.5 * tick, 60, 8);
	CHECK(frame.physics_steps == 1);
	CHECK(frame.interpolation_fraction == doctest::Approx(0.0));

	frame = sync.advance_with_delta(1.25 * tick, 60, 8);
	CHECK(frame.physics_steps == 1);
	CHECK(frame.interpolation_fraction == doctest::Approx(0.25));

	frame = sync.advance_with_delta(0.75 * tick, 60, 8);
	CHECK(frame.physics_steps == 1);
	CHECK(frame.interpolation_fraction == doctest::Approx(0.0));
}

TEST_CASE("[MainTimerSync] advance_with_delta splits whole seconds and clamps max steps") {
	MainTimerSync sync;
	const double tick = 1.0 / 60.0;

	MainFrameTime frame = sync.advance_with_delta(2.0, 60, 200);
	CHECK(frame.process_step == doctest::Approx(2.0));
	CHECK(frame.physics_steps == 120);
	CHECK(frame.interpolation_fraction == doctest::Approx(0.0));

	frame = sync.advance_with_delta(1.0 + 0.5 * tick, 60, 8);
	CHECK(frame.process_step == doctest::Approx(1.0 + 0.5 * tick));
	CHECK(frame.physics_steps == 8);
	CHECK(frame.interpolation_fraction == doctest::Approx(0.5));

	frame = sync.advance_with_delta(1e9, 60, 8);
	CHECK(frame.physics_steps == 8);
	CHECK(frame.interpolation_fraction == doctest::Approx(0.5));
}

TEST_CASE("[MainTimerSync] advance after advance_with_delta resets wall-clock baseline") {
	const bool prev_smoothing = OS::get_singleton()->is_delta_smoothing_enabled();
	OS::get_singleton()->set_delta_smoothing(false);

	MainTimerSync sync;
	sync.set_fixed_fps(-1);
	sync.init(1000000);
	sync.set_cpu_ticks_usec(5000000);
	sync.advance_with_delta(1.0 / 60.0, 60, 8);

	sync.set_cpu_ticks_usec(5016667);
	const MainFrameTime frame = sync.advance(1.0 / 60.0, 60);
	CHECK(frame.process_step == doctest::Approx(0.016667).epsilon(0.001));
	CHECK(frame.physics_steps == 1);

	OS::get_singleton()->set_delta_smoothing(prev_smoothing);
}

} // namespace TestMainTimerSync
