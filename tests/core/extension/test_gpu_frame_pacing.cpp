/**************************************************************************/
/*  test_gpu_frame_pacing.cpp                                             */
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

TEST_FORCE_LINK(test_gpu_frame_pacing)

#include "main/main.h"
#include "servers/rendering/rendering_server_globals.h"
#ifdef RD_ENABLED
#include "servers/rendering/rendering_device.h"
#include "tests/servers/rendering/mock_rendering_device.h"
#endif

namespace TestGpuFramePacing {

struct SkippedDrawsGuard {
	uint64_t saved = RSG::pipeline_skipped_draws;
	~SkippedDrawsGuard() { RSG::pipeline_skipped_draws = saved; }
};

TEST_CASE("[Main] GPU frame pacing counts only frames without skipped draws during boot") {
	SkippedDrawsGuard guard;
	GpuFramePacing pacing;

	// Without a RenderingDevice, no frame is paced away.
	REQUIRE(pacing.begin_frame(true));
	CHECK(pacing.end_frame());
	CHECK(pacing.complete_frames == 1);

	REQUIRE(pacing.begin_frame(true));
	RSG::pipeline_skipped_draws++;
	CHECK_FALSE(pacing.end_frame());
	CHECK(pacing.complete_frames == 1);

	for (uint32_t i = 1; i < GpuFramePacing::BOOT_FRAMES; i++) {
		REQUIRE(pacing.begin_frame(false));
		CHECK(pacing.end_frame());
	}
	CHECK(pacing.complete_frames == GpuFramePacing::BOOT_FRAMES);

	REQUIRE(pacing.begin_frame(false));
	CHECK_FALSE(pacing.end_frame());
	CHECK(pacing.complete_frames == GpuFramePacing::BOOT_FRAMES);
}

#ifdef RD_ENABLED
TEST_CASE("[Main][RenderingDevice] GPU frame pacing skips automatic frames for pending pipelines and full GPU queue") {
	SkippedDrawsGuard guard;
	REQUIRE(RenderingDevice::get_singleton() == nullptr);

	TestRenderingDeviceMock::MockRenderingContextDriver ctx;
	struct ScopedRD {
		RenderingDevice *rd = nullptr;
		~ScopedRD() {
			if (rd) {
				memdelete(rd);
			}
		}
	} scoped{ memnew(RenderingDevice) };
	REQUIRE(scoped.rd->initialize(&ctx, DisplayServerEnums::INVALID_WINDOW_ID) == OK);
	REQUIRE(RenderingDevice::get_singleton() == scoped.rd);
	TestRenderingDeviceMock::MockRenderingDeviceDriver *drv = ctx.driver;
	REQUIRE(drv != nullptr);

	GpuFramePacing pacing;

	// A skipped draw during boot activates pipeline waiting when the driver has pending pipelines.
	drv->pending_pipelines = true;
	REQUIRE(pacing.begin_frame(true));
	RSG::pipeline_skipped_draws++;
	CHECK_FALSE(pacing.end_frame());
	CHECK(pacing.waiting_for_pipelines);
	CHECK(pacing.complete_frames == 0);

	// Automatic frames are skipped while pipelines remain pending; manual frames still proceed.
	CHECK_FALSE(pacing.begin_frame(true));
	CHECK(pacing.waiting_for_pipelines);
	CHECK(pacing.begin_frame(false));
	CHECK(pacing.waiting_for_pipelines);

	// Once pipelines finish compiling, waiting clears and automatic frames resume.
	drv->pending_pipelines = false;
	REQUIRE(pacing.begin_frame(true));
	CHECK_FALSE(pacing.waiting_for_pipelines);
	CHECK(pacing.end_frame());
	CHECK(pacing.complete_frames == 1);

	// A full GPU queue skips automatic frames and increments gpu_queue_skips; manual frames are unaffected.
	drv->gpu_queue_full = true;
	CHECK_FALSE(pacing.begin_frame(true));
	CHECK(pacing.gpu_queue_skips == 1);
	CHECK_FALSE(pacing.begin_frame(true));
	CHECK(pacing.gpu_queue_skips == 2);
	CHECK(pacing.begin_frame(false));
	CHECK(pacing.gpu_queue_skips == 2);

	drv->gpu_queue_full = false;
	REQUIRE(pacing.begin_frame(true));
	CHECK(pacing.end_frame());
	CHECK(pacing.complete_frames == 2);

	// After BOOT_FRAMES complete frames, mid-game skipped draws do not pause the loop.
	for (uint32_t i = pacing.complete_frames; i < GpuFramePacing::BOOT_FRAMES; i++) {
		REQUIRE(pacing.begin_frame(true));
		CHECK(pacing.end_frame());
	}
	CHECK(pacing.complete_frames == GpuFramePacing::BOOT_FRAMES);

	drv->pending_pipelines = true;
	REQUIRE(pacing.begin_frame(true));
	RSG::pipeline_skipped_draws++;
	CHECK_FALSE(pacing.end_frame());
	CHECK_FALSE(pacing.waiting_for_pipelines);
	CHECK(pacing.begin_frame(true));
}
#endif

} // namespace TestGpuFramePacing
