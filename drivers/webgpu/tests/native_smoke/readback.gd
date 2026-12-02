# Run with --rendering-driver webgpu --path drivers/webgpu/tests/native_smoke --script res://readback.gd
# Reads back one layer of a mipmapped texture array, and the depth aspect of a cleared depth texture.
extends SceneTree


func _initialize() -> void:
	_run.call_deferred()


func _run() -> void:
	var rd := RenderingServer.get_rendering_device()
	if RenderingServer.get_current_rendering_driver_name() != "webgpu" or rd == null:
		push_error("Native WebGPU fell back to another renderer")
		quit(1)
		return
	var error := _check_layers(rd) + _check_depth(rd)
	if not error.is_empty():
		push_error(error)
		quit(1)
		return
	print("WEBGPU_READBACK_PASSED")
	quit()


# Each layer holds both mips (4x4 then 2x2 RGBA8) with bytes unique to the layer and mip.
func _check_layers(rd: RenderingDevice) -> String:
	var format := RDTextureFormat.new()
	format.texture_type = RenderingDevice.TEXTURE_TYPE_2D_ARRAY
	format.format = RenderingDevice.DATA_FORMAT_R8G8B8A8_UNORM
	format.width = 4
	format.height = 4
	format.array_layers = 2
	format.mipmaps = 2
	format.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice.TEXTURE_USAGE_CAN_UPDATE_BIT | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT
	var layers: Array[PackedByteArray] = []
	for layer in 2:
		var data := PackedByteArray()
		for i in 80:
			data.append(layer * 100 + (0 if i < 64 else 50) + i % 7)
		layers.append(data)
	var texture := rd.texture_create(format, RDTextureView.new(), layers)
	var read := rd.texture_get_data(texture, 1)
	rd.free_rid(texture)
	return "" if read == layers[1] else "Layer 1 read back %s instead of %s" % [read, layers[1]]


func _check_depth(rd: RenderingDevice) -> String:
	var format := RDTextureFormat.new()
	format.format = RenderingDevice.DATA_FORMAT_D32_SFLOAT
	format.width = 4
	format.height = 4
	format.usage_bits = RenderingDevice.TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT
	var depth := rd.texture_create(format, RDTextureView.new())
	var framebuffer := rd.framebuffer_create([depth])
	rd.draw_list_begin(framebuffer, RenderingDevice.DRAW_CLEAR_DEPTH, PackedColorArray(), 0.25)
	rd.draw_list_end()
	var read := rd.texture_get_data(depth, 0)
	rd.free_rid(framebuffer)
	rd.free_rid(depth)
	if read.size() != 64:
		return "Depth read back %d bytes instead of 64" % read.size()
	for i in 16:
		if not is_equal_approx(read.decode_float(i * 4), 0.25):
			return "Depth texel %d read back %f instead of 0.25" % [i, read.decode_float(i * 4)]
	return ""
