/**************************************************************************/
/*  test_rendering_device_async_download.cpp                              */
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

TEST_FORCE_LINK(test_rendering_device_async_download)

#ifdef RD_ENABLED

#include "core/object/callable_mp.h"
#include "core/templates/hash_map.h"
#include "core/variant/callable_bind.h"
#include "servers/rendering/rendering_context_driver.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_device_driver.h"
#include "servers/rendering/rendering_shader_container.h"

#include <cmath>
#include <cstring>

namespace TestRenderingDeviceAsyncDownload {

class MockShaderContainerFormat : public RenderingShaderContainerFormat {
public:
	Ref<RenderingShaderContainer> create_container() const override { return Ref<RenderingShaderContainer>(); }
	ShaderLanguageVersion get_shader_language_version() const override { return SHADER_LANGUAGE_VULKAN_VERSION_1_0; }
	ShaderSpirvVersion get_shader_spirv_version(ShaderStage p_stage) const override { return SHADER_SPIRV_VERSION_1_0; }
};

// Minimal async-readback driver stub to exercise RenderingDevice's pending-download lifecycle headlessly.
class MockAsyncRDD : public RenderingDeviceDriver {
public:
	struct MockBuffer {
		Vector<uint8_t> data;
		bool map_initiated = false;
		bool readable = false;
	};

	struct MockTexture {
		DataFormat format = DATA_FORMAT_MAX;
		DataFormat gpu_format = DATA_FORMAT_MAX;
		uint32_t width = 0;
		uint32_t height = 0;
		Vector<uint8_t> gpu_bytes;
	};

	uint64_t next_id = 1;
	HashMap<uint64_t, MockBuffer> buffers;
	HashMap<uint64_t, MockTexture> textures;
	Vector<uint64_t> initiated_buffers;
	Vector<uint64_t> freed_textures;
	int *live_buffers = nullptr;
	bool async_readback = true;
	bool block_combined_ds = true;

	Capabilities caps;
	MultiviewCapabilities mv_caps;
	FragmentShadingRateCapabilities fsr_caps;
	FragmentDensityMapCapabilities fdm_caps;
	MockShaderContainerFormat shader_format;

	void set_texture_gpu_bytes(TextureID p_tex, const Vector<uint8_t> &p_bytes) {
		MockTexture *t = textures.getptr(p_tex.id);
		REQUIRE(t != nullptr);
		t->gpu_bytes = p_bytes;
	}

	Error initialize(uint32_t p_device_index, uint32_t p_frame_count) override { return OK; }

	BufferID buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) override {
		uint64_t id = next_id++;
		MockBuffer buf;
		buf.data.resize(MAX(p_size, (uint64_t)1));
		memset(buf.data.ptrw(), 0, buf.data.size());
		buffers.insert(id, buf);
		if (live_buffers) {
			(*live_buffers)++;
		}
		return BufferID(id);
	}
	bool buffer_set_texel_format(BufferID p_buffer, DataFormat p_format) override { return true; }
	void buffer_free(BufferID p_buffer) override {
		if (buffers.erase(p_buffer.id) && live_buffers) {
			(*live_buffers)--;
		}
	}
	uint64_t buffer_get_allocation_size(BufferID p_buffer) override {
		MockBuffer *b = buffers.getptr(p_buffer.id);
		return b ? b->data.size() : 0;
	}
	uint8_t *buffer_map(BufferID p_buffer) override {
		MockBuffer *b = buffers.getptr(p_buffer.id);
		return b ? b->data.ptrw() : nullptr;
	}
	void buffer_unmap(BufferID p_buffer) override {}
	uint8_t *buffer_persistent_map_advance(BufferID p_buffer, uint64_t p_frames_drawn) override { return buffer_map(p_buffer); }
	uint64_t buffer_get_dynamic_offsets(Span<BufferID> p_buffers) override { return 0; }
	uint64_t buffer_get_device_address(BufferID p_buffer) override { return 0; }

	void buffer_initiate_async_map(BufferID p_buffer) override {
		MockBuffer *b = buffers.getptr(p_buffer.id);
		if (b && !b->map_initiated) {
			b->map_initiated = true;
			initiated_buffers.push_back(p_buffer.id);
		}
	}
	bool buffer_is_readable(BufferID p_buffer) override {
		MockBuffer *b = buffers.getptr(p_buffer.id);
		return b && b->readable;
	}

	uint32_t texture_get_gpu_pixel_size(TextureID p_texture) override {
		MockTexture *t = textures.getptr(p_texture.id);
		if (t && t->gpu_format != DATA_FORMAT_MAX) {
			return get_image_format_pixel_size(t->gpu_format);
		}
		return 0;
	}
	DataFormat texture_get_gpu_format(TextureID p_texture) override {
		MockTexture *t = textures.getptr(p_texture.id);
		return t ? t->gpu_format : DATA_FORMAT_MAX;
	}
	void texture_readback_convert(DataFormat p_src_format, DataFormat p_dst_format,
			const uint8_t *p_src, uint32_t p_src_pitch,
			uint8_t *p_dst, uint32_t p_dst_pitch,
			uint32_t p_width, uint32_t p_height) override {
		REQUIRE(p_src_format == DATA_FORMAT_R32_SFLOAT);
		REQUIRE(p_dst_format == DATA_FORMAT_R8_UNORM);
		for (uint32_t y = 0; y < p_height; y++) {
			const float *src_row = reinterpret_cast<const float *>(p_src + y * p_src_pitch);
			uint8_t *dst_row = p_dst + y * p_dst_pitch;
			for (uint32_t x = 0; x < p_width; x++) {
				float clamped = CLAMP(src_row[x], 0.0f, 1.0f);
				dst_row[x] = (uint8_t)Math::round(clamped * 255.0f);
			}
		}
	}

	TextureID texture_create(const TextureFormat &p_format, const TextureView &p_view) override {
		uint64_t id = next_id++;
		MockTexture tex;
		tex.format = p_format.format;
		tex.width = p_format.width;
		tex.height = p_format.height;
		if (p_format.format == DATA_FORMAT_R8_UNORM && (p_format.usage_bits & TEXTURE_USAGE_STORAGE_BIT)) {
			tex.gpu_format = DATA_FORMAT_R32_SFLOAT;
		}
		textures.insert(id, tex);
		return TextureID(id);
	}
	TextureSamples texture_get_nearest_supported_samples(const TextureFormat &p_format) override { return p_format.samples; }
	TextureID texture_create_from_extension(uint64_t, TextureType, DataFormat, uint32_t, bool, uint32_t) override { return TextureID(); }
	TextureID texture_create_shared(TextureID, const TextureView &) override { return TextureID(); }
	TextureID texture_create_shared_from_slice(TextureID, const TextureView &, TextureSliceType, uint32_t, uint32_t, uint32_t, uint32_t) override { return TextureID(); }
	void texture_free(TextureID p_texture) override {
		textures.erase(p_texture.id);
		freed_textures.push_back(p_texture.id);
	}
	uint64_t texture_get_allocation_size(TextureID p_texture) override { return 0; }
	void texture_get_copyable_layout(TextureID p_texture, const TextureSubresource &p_subresource, TextureCopyableLayout *r_layout) override {
		if (r_layout) {
			r_layout->row_pitch = 256;
			r_layout->size = 256;
		}
	}
	Vector<uint8_t> texture_get_data(TextureID p_texture, uint32_t p_layer) override { return Vector<uint8_t>(); }
	BitField<TextureUsageBits> texture_get_usages_supported_by_format(DataFormat p_format, bool p_cpu_readable) override {
		return BitField<TextureUsageBits>(TEXTURE_USAGE_SAMPLING_BIT | TEXTURE_USAGE_STORAGE_BIT |
				TEXTURE_USAGE_CAN_COPY_FROM_BIT | TEXTURE_USAGE_CAN_COPY_TO_BIT | TEXTURE_USAGE_CAN_UPDATE_BIT |
				TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
	}
	bool texture_can_make_shared_with_format(TextureID, DataFormat, bool &) override { return false; }

	void command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_dst_buffer, VectorView<BufferTextureCopyRegion> p_regions) override {
		MockTexture *tex = textures.getptr(p_src_texture.id);
		MockBuffer *buf = buffers.getptr(p_dst_buffer.id);
		REQUIRE(tex != nullptr);
		REQUIRE(buf != nullptr);
		const uint32_t bpp = get_image_format_pixel_size(tex->gpu_format != DATA_FORMAT_MAX ? tex->gpu_format : tex->format);
		for (uint32_t i = 0; i < p_regions.size(); i++) {
			const BufferTextureCopyRegion &r = p_regions[i];
			const uint32_t row_bytes = (uint32_t)r.texture_region_size.x * bpp;
			for (uint32_t y = 0; y < (uint32_t)r.texture_region_size.y; y++) {
				const uint32_t src_off = ((uint32_t)r.texture_offset.y + y) * tex->width * bpp + (uint32_t)r.texture_offset.x * bpp;
				const uint64_t dst_off = r.buffer_offset + (uint64_t)y * r.row_pitch;
				REQUIRE(src_off + row_bytes <= (uint32_t)tex->gpu_bytes.size());
				REQUIRE(dst_off + row_bytes <= (uint64_t)buf->data.size());
				memcpy(buf->data.ptrw() + dst_off, tex->gpu_bytes.ptr() + src_off, row_bytes);
			}
		}
	}

	SamplerID sampler_create(const SamplerState &) override { return SamplerID(next_id++); }
	void sampler_free(SamplerID) override {}
	bool sampler_is_format_supported_for_filter(DataFormat, SamplerFilter) override { return true; }
	VertexFormatID vertex_format_create(Span<VertexAttribute>, const VertexAttributeBindingsMap &) override { return VertexFormatID(next_id++); }
	void vertex_format_free(VertexFormatID) override {}
	void command_pipeline_barrier(CommandBufferID, BitField<PipelineStageBits>, BitField<PipelineStageBits>, VectorView<MemoryAccessBarrier>, VectorView<BufferBarrier>, VectorView<TextureBarrier>, VectorView<AccelerationStructureBarrier>) override {}
	FenceID fence_create() override { return FenceID(next_id++); }
	Error fence_wait(FenceID) override { return OK; }
	void fence_free(FenceID) override {}
	SemaphoreID semaphore_create() override { return SemaphoreID(next_id++); }
	void semaphore_free(SemaphoreID) override {}
	CommandQueueFamilyID command_queue_family_get(BitField<CommandQueueFamilyBits>, RenderingContextDriver::SurfaceID = 0) override { return CommandQueueFamilyID(1); }
	CommandQueueID command_queue_create(CommandQueueFamilyID, bool = false) override { return CommandQueueID(next_id++); }
	Error command_queue_execute_and_present(CommandQueueID, VectorView<SemaphoreID>, VectorView<CommandBufferID>, VectorView<SemaphoreID>, FenceID, VectorView<SwapChainID>) override { return OK; }
	void command_queue_free(CommandQueueID) override {}
	CommandPoolID command_pool_create(CommandQueueFamilyID, CommandBufferType) override { return CommandPoolID(next_id++); }
	bool command_pool_reset(CommandPoolID) override { return true; }
	void command_pool_free(CommandPoolID) override {}
	CommandBufferID command_buffer_create(CommandPoolID) override { return CommandBufferID(next_id++); }
	bool command_buffer_begin(CommandBufferID) override { return true; }
	bool command_buffer_begin_secondary(CommandBufferID, RenderPassID, uint32_t, FramebufferID) override { return true; }
	void command_buffer_end(CommandBufferID) override {}
	void command_buffer_execute_secondary(CommandBufferID, VectorView<CommandBufferID>) override {}
	SwapChainID swap_chain_create(RenderingContextDriver::SurfaceID) override { return SwapChainID(next_id++); }
	Error swap_chain_resize(CommandQueueID, SwapChainID, uint32_t) override { return OK; }
	FramebufferID swap_chain_acquire_framebuffer(CommandQueueID, SwapChainID, bool &) override { return FramebufferID(); }
	RenderPassID swap_chain_get_render_pass(SwapChainID) override { return RenderPassID(); }
	DataFormat swap_chain_get_format(SwapChainID) override { return DATA_FORMAT_R8G8B8A8_UNORM; }
	ColorSpace swap_chain_get_color_space(SwapChainID) override { return COLOR_SPACE_REC709_NONLINEAR_SRGB; }
	bool swap_chain_get_hdr_output_supported(SwapChainID) override { return false; }
	void swap_chain_free(SwapChainID) override {}
	FramebufferID framebuffer_create(RenderPassID, VectorView<TextureID>, uint32_t, uint32_t) override { return FramebufferID(next_id++); }
	void framebuffer_free(FramebufferID) override {}
	ShaderID shader_create_from_container(const Ref<RenderingShaderContainer> &, const Vector<ImmutableSampler> &) override { return ShaderID(next_id++); }
	void shader_free(ShaderID) override {}
	void shader_destroy_modules(ShaderID) override {}
	UniformSetID uniform_set_create(VectorView<BoundUniform>, ShaderID, uint32_t, int) override { return UniformSetID(next_id++); }
	void uniform_set_free(UniformSetID) override {}
	uint32_t uniform_sets_get_dynamic_offsets(VectorView<UniformSetID>, ShaderID, uint32_t, uint32_t) const override { return 0; }
	void command_uniform_set_prepare_for_use(CommandBufferID, UniformSetID, ShaderID, uint32_t) override {}
	void command_clear_buffer(CommandBufferID, BufferID, uint64_t, uint64_t) override {}
	void command_copy_buffer(CommandBufferID, BufferID, BufferID, VectorView<BufferCopyRegion>) override {}
	void command_copy_texture(CommandBufferID, TextureID, TextureLayout, TextureID, TextureLayout, VectorView<TextureCopyRegion>) override {}
	void command_resolve_texture(CommandBufferID, TextureID, TextureLayout, uint32_t, uint32_t, TextureID, TextureLayout, uint32_t, uint32_t) override {}
	void command_clear_color_texture(CommandBufferID, TextureID, TextureLayout, const Color &, const TextureSubresourceRange &) override {}
	void command_clear_depth_stencil_texture(CommandBufferID, TextureID, TextureLayout, float, uint8_t, const TextureSubresourceRange &) override {}
	void command_copy_buffer_to_texture(CommandBufferID, BufferID, TextureID, TextureLayout, VectorView<BufferTextureCopyRegion>) override {}
	void pipeline_free(PipelineID) override {}
	void command_bind_push_constants(CommandBufferID, ShaderID, uint32_t, VectorView<uint32_t>) override {}
	bool pipeline_cache_create(const Vector<uint8_t> &) override { return false; }
	void pipeline_cache_free() override {}
	size_t pipeline_cache_query_size() override { return 0; }
	Vector<uint8_t> pipeline_cache_serialize() override { return Vector<uint8_t>(); }
	RenderPassID render_pass_create(VectorView<Attachment>, VectorView<Subpass>, VectorView<SubpassDependency>, uint32_t, AttachmentReference) override { return RenderPassID(next_id++); }
	void render_pass_free(RenderPassID) override {}
	void command_begin_render_pass(CommandBufferID, RenderPassID, FramebufferID, CommandBufferType, const Rect2i &, VectorView<RenderPassClearValue>) override {}
	void command_end_render_pass(CommandBufferID) override {}
	void command_next_render_subpass(CommandBufferID, CommandBufferType) override {}
	void command_render_set_viewport(CommandBufferID, VectorView<Rect2i>) override {}
	void command_render_set_scissor(CommandBufferID, VectorView<Rect2i>) override {}
	void command_render_clear_attachments(CommandBufferID, VectorView<AttachmentClear>, VectorView<Rect2i>) override {}
	void command_bind_render_pipeline(CommandBufferID, PipelineID) override {}
	void command_bind_render_uniform_sets(CommandBufferID, VectorView<UniformSetID>, ShaderID, uint32_t, uint32_t, uint32_t) override {}
	void command_render_draw(CommandBufferID, uint32_t, uint32_t, uint32_t, uint32_t) override {}
	void command_render_draw_indexed(CommandBufferID, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) override {}
	void command_render_draw_indexed_indirect(CommandBufferID, BufferID, uint64_t, uint32_t, uint32_t) override {}
	void command_render_draw_indexed_indirect_count(CommandBufferID, BufferID, uint64_t, BufferID, uint64_t, uint32_t, uint32_t) override {}
	void command_render_draw_indirect(CommandBufferID, BufferID, uint64_t, uint32_t, uint32_t) override {}
	void command_render_draw_indirect_count(CommandBufferID, BufferID, uint64_t, BufferID, uint64_t, uint32_t, uint32_t) override {}
	void command_render_bind_vertex_buffers(CommandBufferID, uint32_t, const BufferID *, const uint64_t *, uint64_t) override {}
	void command_render_bind_index_buffer(CommandBufferID, BufferID, IndexBufferFormat, uint64_t) override {}
	void command_render_set_blend_constants(CommandBufferID, const Color &) override {}
	void command_render_set_line_width(CommandBufferID, float) override {}
	PipelineID render_pipeline_create(ShaderID, VertexFormatID, RenderPrimitive, PipelineRasterizationState, PipelineMultisampleState, PipelineDepthStencilState, PipelineColorBlendState, VectorView<int32_t>, BitField<PipelineDynamicStateFlags>, RenderPassID, uint32_t, VectorView<PipelineSpecializationConstant>) override { return PipelineID(next_id++); }
	void command_bind_compute_pipeline(CommandBufferID, PipelineID) override {}
	void command_bind_compute_uniform_sets(CommandBufferID, VectorView<UniformSetID>, ShaderID, uint32_t, uint32_t, uint32_t) override {}
	void command_compute_dispatch(CommandBufferID, uint32_t, uint32_t, uint32_t) override {}
	void command_compute_dispatch_indirect(CommandBufferID, BufferID, uint64_t) override {}
	PipelineID compute_pipeline_create(ShaderID, VectorView<PipelineSpecializationConstant>) override { return PipelineID(next_id++); }
	AccelerationStructureID blas_create(VectorView<AccelerationStructureGeometry>, BitField<AccelerationStructureFlagBits>) override { return AccelerationStructureID(); }
	AccelerationStructureID tlas_create(uint32_t, BitField<AccelerationStructureFlagBits>) override { return AccelerationStructureID(); }
	void acceleration_structure_instance_write(uint8_t *, const AccelerationStructureInstance &) override {}
	void acceleration_structure_free(AccelerationStructureID) override {}
	uint32_t acceleration_structure_get_scratch_size_bytes(AccelerationStructureID) override { return 0; }
	RaytracingPipelineID raytracing_pipeline_create(VectorView<PipelineShader>, VectorView<uint32_t>, VectorView<uint32_t>, VectorView<HitGroup>, uint32_t, ShaderID) override { return RaytracingPipelineID(); }
	void raytracing_pipeline_free(RaytracingPipelineID) override {}
	bool raytracing_pipeline_get_shader_group_handles(RaytracingPipelineID, uint32_t, VectorView<uint32_t>, uint8_t *, uint32_t) override { return false; }
	void command_build_blas(CommandBufferID, AccelerationStructureID, BufferID) override {}
	void command_build_tlas(CommandBufferID, AccelerationStructureID, BufferID, BufferID, uint32_t, uint32_t) override {}
	void command_bind_raytracing_pipeline(CommandBufferID, RaytracingPipelineID) override {}
	void command_bind_raytracing_uniform_set(CommandBufferID, UniformSetID, ShaderID, uint32_t) override {}
	void command_trace_rays(CommandBufferID, const ShaderBindingTable &, const ShaderBindingTable &, const ShaderBindingTable &, uint32_t, uint32_t, uint32_t) override {}
	QueryPoolID timestamp_query_pool_create(uint32_t) override { return QueryPoolID(next_id++); }
	void timestamp_query_pool_free(QueryPoolID) override {}
	void timestamp_query_pool_get_results(QueryPoolID, uint32_t, uint64_t *) override {}
	uint64_t timestamp_query_result_to_time(uint64_t) override { return 0; }
	void command_timestamp_query_pool_reset(CommandBufferID, QueryPoolID, uint32_t) override {}
	void command_timestamp_write(CommandBufferID, QueryPoolID, uint32_t) override {}
	void command_begin_label(CommandBufferID, const char *, const Color &) override {}
	void command_end_label(CommandBufferID) override {}
	void command_insert_breadcrumb(CommandBufferID, uint32_t) override {}
	void begin_segment(uint32_t, uint32_t) override {}
	void end_segment() override {}
	void set_object_name(ObjectType, ID, const String &) override {}
	uint64_t get_resource_native_handle(DriverResource, ID) override { return 0; }
	uint64_t get_total_memory_used() override { return 0; }
	uint64_t get_lazily_memory_used() override { return 0; }
	uint64_t limit_get(Limit p_limit) override { return 4096; }
	uint64_t api_trait_get(ApiTrait p_trait) override {
		if (p_trait == API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT || p_trait == API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP) {
			return 256;
		}
		return RenderingDeviceDriver::api_trait_get(p_trait);
	}
	bool has_feature(Features) override { return false; }
	const MultiviewCapabilities &get_multiview_capabilities() override { return mv_caps; }
	const FragmentShadingRateCapabilities &get_fragment_shading_rate_capabilities() override { return fsr_caps; }
	const FragmentDensityMapCapabilities &get_fragment_density_map_capabilities() override { return fdm_caps; }
	String get_api_name() const override { return "MockAsyncWebGPU"; }
	String get_api_version() const override { return "1.0"; }
	String get_pipeline_cache_uuid() const override { return "mock-uuid"; }
	const Capabilities &get_capabilities() const override { return caps; }
	const RenderingShaderContainerFormat &get_shader_container_format() const override { return shader_format; }
	DriverWorkarounds get_driver_workarounds() const override {
		DriverWorkarounds w;
		w.async_texture_readback = async_readback;
		w.no_combined_depth_stencil_readback = block_combined_ds;
		return w;
	}
};

class MockAsyncContext : public RenderingContextDriver {
public:
	Device device;
	MockAsyncRDD *driver = nullptr;
	int live_buffers = 0;
	bool async_readback = true;
	bool block_combined_ds = true;

	MockAsyncContext() {
		device.name = "MockDevice";
		device.type = DEVICE_TYPE_OTHER;
	}

	Error initialize() override { return OK; }
	const Device &device_get(uint32_t) const override { return device; }
	uint32_t device_get_count() const override { return 1; }
	bool device_supports_present(uint32_t, SurfaceID) const override { return false; }
	RenderingDeviceDriver *driver_create() override {
		driver = memnew(MockAsyncRDD);
		driver->live_buffers = &live_buffers;
		driver->async_readback = async_readback;
		driver->block_combined_ds = block_combined_ds;
		return driver;
	}
	void driver_free(RenderingDeviceDriver *p_driver) override {
		if (p_driver == driver) {
			driver = nullptr;
		}
		memdelete(p_driver);
	}
	SurfaceID surface_create(const void *) override { return 0; }
	void surface_set_size(SurfaceID, uint32_t, uint32_t) override {}
	void surface_set_vsync_mode(SurfaceID, DisplayServerEnums::VSyncMode) override {}
	DisplayServerEnums::VSyncMode surface_get_vsync_mode(SurfaceID) const override { return DisplayServerEnums::VSYNC_DISABLED; }
	void surface_set_hdr_output_enabled(SurfaceID, bool) override {}
	bool surface_get_hdr_output_enabled(SurfaceID) const override { return false; }
	void surface_set_hdr_output_reference_luminance(SurfaceID, float) override {}
	float surface_get_hdr_output_reference_luminance(SurfaceID) const override { return 0.0f; }
	void surface_set_hdr_output_max_luminance(SurfaceID, float) override {}
	float surface_get_hdr_output_max_luminance(SurfaceID) const override { return 0.0f; }
	void surface_set_hdr_output_linear_luminance_scale(SurfaceID, float) override {}
	float surface_get_hdr_output_linear_luminance_scale(SurfaceID) const override { return 1.0f; }
	float surface_get_hdr_output_max_value(SurfaceID) const override { return 1.0f; }
	uint32_t surface_get_width(SurfaceID) const override { return 0; }
	uint32_t surface_get_height(SurfaceID) const override { return 0; }
	void surface_set_needs_resize(SurfaceID, bool) override {}
	bool surface_get_needs_resize(SurfaceID) const override { return false; }
	void surface_destroy(SurfaceID) override {}
	bool is_debug_utils_enabled() const override { return false; }
};

class DownloadRecorder : public Object {
	GDCLASS(DownloadRecorder, Object);

public:
	Vector<String> order;
	HashMap<String, PackedByteArray> payloads;

	void on_download(const PackedByteArray &p_data, const String &p_tag) {
		order.push_back(p_tag);
		payloads.insert(p_tag, p_data);
	}
};

struct ScopedRDTest {
	RenderingDevice *rd = nullptr;
	DownloadRecorder *rec = nullptr;

	void destroy_rd() {
		if (rd) {
			memdelete(rd);
			rd = nullptr;
		}
	}

	~ScopedRDTest() {
		destroy_rd();
		if (rec) {
			memdelete(rec);
			rec = nullptr;
		}
	}
};

TEST_CASE("[RenderingDevice] Async downloads preserve FIFO order, survive source free, and reject combined depth-stencil") {
	MockAsyncContext ctx;
	ScopedRDTest scoped;
	scoped.rd = memnew(RenderingDevice);
	scoped.rec = memnew(DownloadRecorder);
	RenderingDevice *rd = scoped.rd;
	DownloadRecorder *rec = scoped.rec;
	REQUIRE(rd->initialize(&ctx, DisplayServerEnums::INVALID_WINDOW_ID) == OK);
	MockAsyncRDD *drv = ctx.driver;
	REQUIRE(drv != nullptr);

	// Texture 1: R8_UNORM promoted to R32_SFLOAT on GPU (needs format conversion on delivery).
	RD::TextureFormat tf1;
	tf1.format = RD::DATA_FORMAT_R8_UNORM;
	tf1.width = 2;
	tf1.height = 2;
	tf1.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	RID tex1 = rd->texture_create(tf1, RD::TextureView());
	REQUIRE(tex1.is_valid());
	const float f32_pixels[4] = { 0.0f, 0.25f, 0.5f, 1.0f };
	Vector<uint8_t> tex1_gpu;
	tex1_gpu.resize(sizeof(f32_pixels));
	memcpy(tex1_gpu.ptrw(), f32_pixels, sizeof(f32_pixels));
	drv->set_texture_gpu_bytes(RDD::TextureID(drv->textures.begin()->key), tex1_gpu);

	// Texture 2: plain RGBA8_UNORM.
	RD::TextureFormat tf2;
	tf2.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
	tf2.width = 2;
	tf2.height = 1;
	tf2.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	RID tex2 = rd->texture_create(tf2, RD::TextureView());
	REQUIRE(tex2.is_valid());
	Vector<uint8_t> tex2_gpu = { 10, 20, 30, 40, 50, 60, 70, 80 };
	uint64_t tex2_drv_id = 0;
	for (const KeyValue<uint64_t, MockAsyncRDD::MockTexture> &E : drv->textures) {
		if (E.value.format == RD::DATA_FORMAT_R8G8B8A8_UNORM) {
			tex2_drv_id = E.key;
		}
	}
	REQUIRE(tex2_drv_id != 0);
	drv->set_texture_gpu_bytes(RDD::TextureID(tex2_drv_id), tex2_gpu);

	// Combined depth-stencil and depth24plus must be explicitly rejected on readback.
	RD::TextureFormat tf3;
	tf3.format = RD::DATA_FORMAT_D32_SFLOAT_S8_UINT;
	tf3.width = 2;
	tf3.height = 2;
	tf3.usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	RID tex3 = rd->texture_create(tf3, RD::TextureView());
	REQUIRE(tex3.is_valid());

	RD::TextureFormat tf4 = tf3;
	tf4.format = RD::DATA_FORMAT_X8_D24_UNORM_PACK32;
	RID tex4 = rd->texture_create(tf4, RD::TextureView());
	REQUIRE(tex4.is_valid());

	Callable cb_ds = callable_mp(rec, &DownloadRecorder::on_download).bind("ds");
	ERR_PRINT_OFF;
	CHECK(rd->texture_get_data_async(tex3, 0, cb_ds) == ERR_UNAVAILABLE);
	CHECK(rd->texture_get_data_async(tex4, 0, cb_ds) == ERR_UNAVAILABLE);
	ERR_PRINT_ON;

	// Queue both valid downloads, then free tex1 BEFORE submitting or delivering.
	REQUIRE(rd->texture_get_data_async(tex1, 0, callable_mp(rec, &DownloadRecorder::on_download).bind("tex1")) == OK);
	REQUIRE(rd->texture_get_data_async(tex2, 0, callable_mp(rec, &DownloadRecorder::on_download).bind("tex2")) == OK);
	rd->free_rid(tex1);

	// Frame 1: swap_buffers initiates maps, then tries delivery while maps are still pending (one-request lag).
	rd->swap_buffers(false);
	REQUIRE(drv->initiated_buffers.size() == 2);
	const uint64_t staging1 = drv->initiated_buffers[0];
	const uint64_t staging2 = drv->initiated_buffers[1];
	CHECK(rec->order.is_empty());

	// Even if staging2 finishes first, FIFO ordering keeps it queued behind staging1.
	drv->buffers[staging2].readable = true;
	rd->swap_buffers(false);
	CHECK(rec->order.is_empty());

	// Once staging1 is readable, both deliver in FIFO order with intact bytes even though tex1 was freed.
	drv->buffers[staging1].readable = true;
	rd->swap_buffers(false);
	REQUIRE(rec->order.size() == 2);
	CHECK(rec->order[0] == "tex1");
	CHECK(rec->order[1] == "tex2");

	const PackedByteArray &p1 = rec->payloads["tex1"];
	REQUIRE(p1.size() == 4);
	CHECK(p1[0] == 0);
	CHECK(p1[1] == 64);
	CHECK(p1[2] == 128);
	CHECK(p1[3] == 255);

	const PackedByteArray &p2 = rec->payloads["tex2"];
	REQUIRE(p2.size() == 8);
	for (int i = 0; i < 8; i++) {
		CHECK(p2[i] == tex2_gpu[i]);
	}
	CHECK_FALSE(drv->buffers.has(staging1));
	CHECK_FALSE(drv->buffers.has(staging2));

	// Teardown with an undelivered pending download drops it cleanly and frees its staging buffer.
	REQUIRE(rd->texture_get_data_async(tex2, 0, callable_mp(rec, &DownloadRecorder::on_download).bind("unreached")) == OK);
	rd->swap_buffers(false);
	CHECK(rec->order.size() == 2);

	rd->free_rid(tex2);
	rd->free_rid(tex3);
	rd->free_rid(tex4);
	scoped.destroy_rd();
	CHECK(ctx.live_buffers == 0);
	CHECK(rec->order.size() == 2);
}

TEST_CASE("[RenderingDevice] Combined depth-stencil readback is rejected even when async_texture_readback is false") {
	MockAsyncContext ctx;
	ctx.async_readback = false;
	ctx.block_combined_ds = true;
	ScopedRDTest scoped;
	scoped.rd = memnew(RenderingDevice);
	scoped.rec = memnew(DownloadRecorder);
	RenderingDevice *rd = scoped.rd;
	DownloadRecorder *rec = scoped.rec;
	REQUIRE(rd->initialize(&ctx, DisplayServerEnums::INVALID_WINDOW_ID) == OK);

	RD::TextureFormat tf_ds;
	tf_ds.format = RD::DATA_FORMAT_D32_SFLOAT_S8_UINT;
	tf_ds.width = 2;
	tf_ds.height = 2;
	tf_ds.usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	RID tex_ds = rd->texture_create(tf_ds, RD::TextureView());
	REQUIRE(tex_ds.is_valid());

	RD::TextureFormat tf_d24 = tf_ds;
	tf_d24.format = RD::DATA_FORMAT_X8_D24_UNORM_PACK32;
	RID tex_d24 = rd->texture_create(tf_d24, RD::TextureView());
	REQUIRE(tex_d24.is_valid());

	Callable cb = callable_mp(rec, &DownloadRecorder::on_download).bind("ds");
	ERR_PRINT_OFF;
	CHECK(rd->texture_get_data(tex_ds, 0).is_empty());
	CHECK(rd->texture_get_data(tex_d24, 0).is_empty());
	CHECK(rd->texture_get_data_async(tex_ds, 0, cb) == ERR_UNAVAILABLE);
	CHECK(rd->texture_get_data_async(tex_d24, 0, cb) == ERR_UNAVAILABLE);
	ERR_PRINT_ON;

	rd->free_rid(tex_ds);
	rd->free_rid(tex_d24);
	scoped.destroy_rd();
	CHECK(ctx.live_buffers == 0);
}

} // namespace TestRenderingDeviceAsyncDownload

#endif // RD_ENABLED
