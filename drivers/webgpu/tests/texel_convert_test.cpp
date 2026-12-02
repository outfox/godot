/**************************************************************************/
/*  texel_convert_test.cpp                                                */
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

#include "pixel_formats_webgpu.h"

#include <cassert>
#include <cstdio>

static double round_trip(WGPUTextureFormat p_format, double p_value) {
	uint32_t channels = 0;
	WGTexelType type = WG_TEXEL_FLOAT32;
	assert(wgpu_format_texel_info(p_format, channels, type));
	uint8_t bytes[4] = {};
	wg_texel_encode(type, p_value, bytes);
	return wg_texel_decode(type, bytes);
}

int main() {
	// A format must support multisampling in every enabled feature level, not just be renderable.
	for (bool core : { false, true }) {
		for (bool tier1 : { false, true }) {
			for (bool rg11b10 : { false, true }) {
				assert(wgpu_format_supports_multisampling(WGPUTextureFormat_RGBA8Unorm, core, tier1, rg11b10));
				assert(wgpu_format_supports_multisampling(WGPUTextureFormat_Depth24PlusStencil8, core, tier1, rg11b10));
				assert(wgpu_format_supports_multisampling(WGPUTextureFormat_RGBA16Float, core, tier1, rg11b10) == core);
				assert(wgpu_format_supports_multisampling(WGPUTextureFormat_RG8Uint, core, tier1, rg11b10) == core);
				assert(wgpu_format_supports_multisampling(WGPUTextureFormat_R32Float, core, tier1, rg11b10) == core);
				assert(wgpu_format_supports_multisampling(WGPUTextureFormat_RGBA8Snorm, core, tier1, rg11b10) == tier1);
				assert(wgpu_format_supports_multisampling(WGPUTextureFormat_RGBA16Unorm, core, tier1, rg11b10) == tier1);
				assert(wgpu_format_supports_multisampling(WGPUTextureFormat_RG11B10Ufloat, core, tier1, rg11b10) == rg11b10);
				assert(!wgpu_format_supports_multisampling(WGPUTextureFormat_RG32Float, core, tier1, rg11b10));
				assert(!wgpu_format_supports_multisampling(WGPUTextureFormat_RGBA32Float, core, tier1, rg11b10));
				assert(!wgpu_format_supports_multisampling(WGPUTextureFormat_R32Uint, core, tier1, rg11b10));
				assert(!wgpu_format_supports_multisampling(WGPUTextureFormat_BC1RGBAUnorm, core, tier1, rg11b10));
				assert(!wgpu_format_supports_multisampling(WGPUTextureFormat_Undefined, core, tier1, rg11b10));
			}
		}
	}
	// WGSL language support and texture-format capabilities are independent.
	assert(wgpu_storage_format_from_wgsl("rgba16sint, read_write>") == WGPUTextureFormat_RGBA16Sint);
	assert(wgpu_storage_format_from_wgsl("r32uint,read_write>") == WGPUTextureFormat_R32Uint);
	assert(wgpu_storage_format_from_wgsl("r16float,") == WGPUTextureFormat_R16Float);
	assert(wgpu_storage_format_from_wgsl("r16uint,") == WGPUTextureFormat_R16Uint);
	assert(wgpu_storage_format_from_wgsl("r16sint,") == WGPUTextureFormat_R16Sint);
	assert(wgpu_storage_format_from_wgsl("r16unorm,") == WGPUTextureFormat_R16Unorm);
	assert(wgpu_storage_format_from_wgsl("r16snorm,") == WGPUTextureFormat_R16Snorm);
	assert(wgpu_storage_format_from_wgsl("rg16float,") == WGPUTextureFormat_RG16Float);
	assert(wgpu_storage_format_from_wgsl("rg16uint,") == WGPUTextureFormat_RG16Uint);
	assert(wgpu_storage_format_from_wgsl("rg16sint,") == WGPUTextureFormat_RG16Sint);
	assert(wgpu_storage_format_from_wgsl("rg16unorm,") == WGPUTextureFormat_RG16Unorm);
	assert(wgpu_storage_format_from_wgsl("rg16snorm,") == WGPUTextureFormat_RG16Snorm);
	assert(wgpu_storage_format_from_wgsl("rgba16unorm,") == WGPUTextureFormat_RGBA16Unorm);
	assert(wgpu_storage_format_from_wgsl("rgba16snorm,") == WGPUTextureFormat_RGBA16Snorm);
	assert(wgpu_storage_format_from_wgsl("rgb10a2unorm,") == WGPUTextureFormat_RGB10A2Unorm);
	assert(wgpu_storage_format_from_wgsl("rgb10a2uint,") == WGPUTextureFormat_RGB10A2Uint);
	assert(wgpu_storage_format_from_wgsl("rg11b10ufloat,") == WGPUTextureFormat_RG11B10Ufloat);
	assert(wgpu_storage_format_from_wgsl("rgba16sint_extra, read_write>") == WGPUTextureFormat_Undefined);
	assert(wgpu_storage_format_from_wgsl("unknown_fmt,") == WGPUTextureFormat_Undefined);
	assert(wgpu_storage_format_supports_read_write(WGPUTextureFormat_R32Uint, true, false));
	assert(!wgpu_storage_format_supports_read_write(WGPUTextureFormat_R32Uint, false, true));
	assert(!wgpu_storage_format_supports_read_write(WGPUTextureFormat_RGBA16Sint, true, false));
	assert(wgpu_storage_format_supports_read_write(WGPUTextureFormat_RGBA16Sint, true, true));
	assert(!wgpu_storage_format_supports_read_write(WGPUTextureFormat_RG32Float, true, true));
	assert(!wgpu_storage_format_supports_read_write(WGPUTextureFormat_RGBA8Snorm, true, true));

	// Signed 8-bit formats keep their sign (R8 storage promotions go through these).
	assert(round_trip(WGPUTextureFormat_R8Sint, -5) == -5);
	assert(round_trip(WGPUTextureFormat_R8Snorm, -1.0) == -1.0);
	assert(round_trip(WGPUTextureFormat_R8Uint, 300) == 255);
	assert(round_trip(WGPUTextureFormat_R8Unorm, 1.0) == 1.0);

	// 16-bit normalized formats stored as half floats without texture-formats-tier1.
	uint8_t unorm16[2] = { 0xFF, 0xFF };
	assert(wg_texel_decode(WG_TEXEL_UNORM16, unorm16) == 1.0);
	uint8_t half[2] = {};
	wg_texel_encode(WG_TEXEL_FLOAT16, wg_texel_decode(WG_TEXEL_UNORM16, unorm16), half);
	assert(wg_texel_decode(WG_TEXEL_FLOAT16, half) == 1.0);
	assert(round_trip(WGPUTextureFormat_R16Snorm, -0.5) > -0.5001 && round_trip(WGPUTextureFormat_R16Snorm, -0.5) < -0.4999);

	// Channel counts follow the format, not the byte size (RG16Float is 4 bytes, 2 channels).
	uint32_t channels = 0;
	WGTexelType type = WG_TEXEL_FLOAT32;
	assert(wgpu_format_texel_info(WGPUTextureFormat_RG16Float, channels, type) && channels == 2 && type == WG_TEXEL_FLOAT16);
	assert(!wgpu_format_texel_info(WGPUTextureFormat_RGB10A2Unorm, channels, type));
	assert(wgpu_format_pixel_size(WGPUTextureFormat_RGBA16Unorm) == 8);

	// Reverse format mapping round-trips promoted/downgraded GPU formats without a live texture.
	for (WGPUTextureFormat fmt : {
				 WGPUTextureFormat_R8Unorm,
				 WGPUTextureFormat_R16Float,
				 WGPUTextureFormat_RG16Float,
				 WGPUTextureFormat_RGBA16Float,
				 WGPUTextureFormat_R32Float,
				 WGPUTextureFormat_R32Uint,
				 WGPUTextureFormat_R32Sint,
				 WGPUTextureFormat_RG32Float,
				 WGPUTextureFormat_Depth32FloatStencil8,
		 }) {
		RenderingDeviceCommons::DataFormat df = wgpu_format_to_data_format(fmt);
		assert(df != RenderingDeviceCommons::DATA_FORMAT_MAX);
		assert(data_format_to_wgpu(df) == fmt);
	}
	assert(wgpu_format_to_data_format(WGPUTextureFormat_Undefined) == RenderingDeviceCommons::DATA_FORMAT_MAX);

	// Compressed mip layout rounds extents up to block size and counts rows in blocks.
	{
		WGMipCopyLayout m0 = wgpu_mip_copy_layout(WGPUTextureFormat_BC1RGBAUnorm, 10, 6, 1, false, 0);
		assert(m0.aspect == WGPUTextureAspect_All);
		assert(m0.copy_width == 12 && m0.copy_height == 8 && m0.mip_depth == 1);
		assert(m0.row_bytes == 24 && m0.row_pitch == 256 && m0.rows_per_image == 2 && m0.size == 512);

		// Sub-block mip (2x1 of 10x6) still requires a 4x4 copy extent and 1 block row.
		WGMipCopyLayout m2 = wgpu_mip_copy_layout(WGPUTextureFormat_BC1RGBAUnorm, 10, 6, 1, false, 2);
		assert(m2.mip_width == 2 && m2.mip_height == 1);
		assert(m2.copy_width == 4 && m2.copy_height == 4);
		assert(m2.row_bytes == 8 && m2.row_pitch == 256 && m2.rows_per_image == 1 && m2.size == 256);

		// Non-square ASTC 6x5 blocks (16 bytes/block).
		WGMipCopyLayout astc = wgpu_mip_copy_layout(WGPUTextureFormat_ASTC6x5Unorm, 13, 11, 1, false, 0);
		assert(astc.copy_width == 18 && astc.copy_height == 15);
		assert(astc.row_bytes == 48 && astc.row_pitch == 256 && astc.rows_per_image == 3 && astc.size == 768);
	}

	// Depth and depth-stencil layouts select DepthOnly (4B for D32F/D32FS8, 2B for D16) and StencilOnly (1B).
	{
		assert(wgpu_format_supports_full_readback(WGPUTextureFormat_RGBA8Unorm));
		assert(wgpu_format_supports_full_readback(WGPUTextureFormat_Depth16Unorm));
		assert(wgpu_format_supports_full_readback(WGPUTextureFormat_Depth32Float));
		assert(wgpu_format_supports_full_readback(WGPUTextureFormat_Stencil8));
		assert(!wgpu_format_supports_full_readback(WGPUTextureFormat_Depth24Plus));
		assert(!wgpu_format_supports_full_readback(WGPUTextureFormat_Depth24PlusStencil8));
		assert(!wgpu_format_supports_full_readback(WGPUTextureFormat_Depth32FloatStencil8));
		assert(!wgpu_format_supports_full_readback(WGPUTextureFormat_Undefined));

		WGMipCopyLayout d16 = wgpu_mip_copy_layout(WGPUTextureFormat_Depth16Unorm, 100, 10, 1, false, 0);
		assert(d16.aspect == WGPUTextureAspect_DepthOnly);
		assert(d16.row_bytes == 200 && d16.row_pitch == 256 && d16.rows_per_image == 10 && d16.size == 2560);

		WGMipCopyLayout d32s8 = wgpu_mip_copy_layout(WGPUTextureFormat_Depth32FloatStencil8, 80, 4, 1, false, 0);
		assert(d32s8.aspect == WGPUTextureAspect_DepthOnly);
		assert(d32s8.row_bytes == 320 && d32s8.row_pitch == 512 && d32s8.rows_per_image == 4 && d32s8.size == 2048);

		WGMipCopyLayout s8 = wgpu_mip_copy_layout(WGPUTextureFormat_Depth32FloatStencil8, 80, 4, 1, false, 0, WGPUTextureAspect_StencilOnly);
		assert(s8.aspect == WGPUTextureAspect_StencilOnly);
		assert(s8.row_bytes == 80 && s8.row_pitch == 256 && s8.rows_per_image == 4 && s8.size == 1024);
	}

	// 3D mip depth halves per mip and slice base offsets apply to non-3D texture origins and mip levels.
	{
		WGMipCopyLayout vol = wgpu_mip_copy_layout(WGPUTextureFormat_RGBA8Unorm, 16, 8, 4, true, 1, WGPUTextureAspect_All, 1, 0, 0);
		assert(vol.mip_width == 8 && vol.mip_height == 4 && vol.mip_depth == 2);
		assert(vol.src_mip_level == 2 && vol.src_origin_z == 0);
		assert(vol.row_bytes == 32 && vol.row_pitch == 256 && vol.rows_per_image == 4 && vol.size == 2048);

		WGMipCopyLayout slice = wgpu_mip_copy_layout(WGPUTextureFormat_BC7RGBAUnorm, 8, 8, 1, false, 1, WGPUTextureAspect_All, 2, 3, 1);
		assert(slice.src_mip_level == 3 && slice.src_origin_z == 4);
		assert(slice.copy_width == 4 && slice.copy_height == 4 && slice.row_bytes == 16 && slice.size == 256);
	}

	std::puts("PASS: multisample/storage format capabilities, mip copy layout, and texel conversion");
}
