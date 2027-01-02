# Async readback on the web, where RD delivers downloads only after a map completes (async_texture_readback).
extends Node

var rd: RenderingDevice
var order: Array[String] = []
var failed := false


func _ready() -> void:
	rd = RenderingServer.get_rendering_device()
	_run.call_deferred()


func _check(condition: bool, message: String) -> void:
	if not condition:
		failed = true
		printerr("READBACK_FAIL: ", message)


func _frames(count: int) -> void:
	for i in count:
		await RenderingServer.frame_post_draw


func _bytes(start: int, count: int) -> PackedByteArray:
	var data := PackedByteArray()
	for i in count:
		data.append((start + i) % 256)
	return data


func _texture(color: Color) -> RID:
	var format := RDTextureFormat.new()
	format.width = 4
	format.height = 4
	format.format = RenderingDevice.DATA_FORMAT_R8G8B8A8_UNORM
	format.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice.TEXTURE_USAGE_CAN_UPDATE_BIT | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT
	var image := Image.create_empty(4, 4, false, Image.FORMAT_RGBA8)
	image.fill(color)
	return rd.texture_create(format, RDTextureView.new(), [image.get_data()])


func _read_gpu_rows(gpu_buffer: RID) -> PackedFloat32Array:
	var results: Array[PackedFloat32Array] = []
	_check(rd.buffer_get_data_async(gpu_buffer, func(bytes: PackedByteArray) -> void:
		results.append(bytes.to_float32_array())) == OK, "MultiMesh GPU readback request failed")
	for i in 30:
		if not results.is_empty():
			break
		await _frames(1)
	_check(not results.is_empty(), "MultiMesh GPU readback never arrived")
	return results[0] if not results.is_empty() else PackedFloat32Array()


func _check_multimesh() -> void:
	var multimesh := MultiMesh.new()
	multimesh.transform_format = MultiMesh.TRANSFORM_3D
	multimesh.use_colors = true
	multimesh.use_custom_data = true
	multimesh.mesh = BoxMesh.new()
	multimesh.instance_count = 200
	var rows := PackedFloat32Array()
	for i in multimesh.instance_count:
		rows.append_array(PackedFloat32Array([1, 0, 0, i + 1, 0, 1, 0, 0, 0, 0, 1, 0, 1, 1, 1, 1, 0, 0, 0, 0]))
	multimesh.buffer = rows
	# No getter has requested a readback before the individual changes.
	await _frames(2)
	multimesh.set_instance_transform(1, Transform3D(Basis.IDENTITY, Vector3(300, 0, 0)))
	multimesh.set_instance_color(1, Color(0.5, 0.25, 0.75, 1))
	multimesh.set_instance_custom_data(1, Color(0.25, 0.5, 0.75, 1))
	rows[23] = 300
	rows[32] = 0.5
	rows[33] = 0.25
	rows[34] = 0.75
	rows[36] = 0.25
	rows[37] = 0.5
	rows[38] = 0.75
	rows[39] = 1
	_check(multimesh.buffer == rows, "individual MultiMesh changes corrupted other instances")
	await _frames(2)
	_check(multimesh.buffer == rows, "MultiMesh buffer changed after the frame was drawn")

	# Check the actual GPU data as well as the CPU getter.
	var gpu_buffer := RenderingServer.multimesh_get_buffer_rd_rid(multimesh.get_rid())
	var gpu_rows := await _read_gpu_rows(gpu_buffer)
	if not gpu_rows.is_empty():
		# Motion-vector buffers have two halves; one must contain the updated rows.
		_check(gpu_rows.slice(0, rows.size()) == rows or gpu_rows.slice(rows.size()) == rows, "MultiMesh GPU buffer differed from the CPU data")
		if OS.has_feature("web"):
			var patch := PackedFloat32Array([400]).to_byte_array()
			_check(rd.buffer_update(gpu_buffer, 12, 4, patch) == OK, "direct MultiMesh buffer update failed")
			if gpu_rows.size() == rows.size() * 2:
				_check(rd.buffer_update(gpu_buffer, rows.size() * 4 + 12, 4, patch) == OK, "direct motion-vector buffer update failed")
			for i in 30:
				var snapshot := rd.buffer_get_data(gpu_buffer)
				if snapshot.size() >= 16 and snapshot.decode_float(12) == 400:
					break
				await _frames(1)
			var gpu_owned_rows := multimesh.buffer
			_check(gpu_owned_rows.size() == rows.size() and gpu_owned_rows[3] == 400, "MultiMesh retained a stale CPU cache after direct GPU access")

	multimesh.instance_count = 0
	multimesh.instance_count = 200
	multimesh.buffer = rows
	_check(multimesh.buffer == rows, "first MultiMesh buffer getter returned stale data")
	rows[3] = 50
	multimesh.buffer = rows
	_check(multimesh.buffer == rows, "MultiMesh getter lagged behind a second bulk upload")
	_check(multimesh.get_instance_transform(0).origin.x == 50, "individual transform getter lagged behind a bulk upload")
	var multimesh_2d := MultiMesh.new()
	multimesh_2d.transform_format = MultiMesh.TRANSFORM_2D
	multimesh_2d.mesh = QuadMesh.new()
	multimesh_2d.instance_count = 2
	var rows_2d := PackedFloat32Array([1, 0, 0, 10, 0, 1, 0, 20, 1, 0, 0, 30, 0, 1, 0, 40])
	multimesh_2d.buffer = rows_2d
	multimesh_2d.set_instance_transform_2d(0, Transform2D(0, Vector2(50, 20)))
	rows_2d[3] = 50
	_check(multimesh_2d.buffer == rows_2d, "2D MultiMesh update corrupted another instance")


func _check_motion_vectors() -> void:
	for hidden in [true, false]:
		var mm := MultiMesh.new()
		mm.transform_format = MultiMesh.TRANSFORM_3D
		mm.mesh = BoxMesh.new()
		mm.instance_count = 1024 if hidden else 200
		if hidden:
			mm.visible_instance_count = 1
		var rows := PackedFloat32Array()
		for i in mm.instance_count:
			rows.append_array(PackedFloat32Array([1, 0, 0, i, 0, 1, 0, 0, 0, 0, 1, 0]))
		mm.buffer = rows
		await _frames(2)
		var index := 800 if hidden else 5
		rows[index * 12 + 3] = 999 if hidden else 555
		mm.buffer = rows
		await _frames(2)
		if not hidden:
			# A visibility-only flush must preserve the edits needed by the next swap.
			mm.visible_instance_count = 100
			await _frames(2)
		mm.set_instance_transform(0, Transform3D(Basis.IDENTITY, Vector3(20, 0, 0)))
		_check(mm.get_instance_transform(index).origin.x == rows[index * 12 + 3], "motion vectors restored an old transform at instance %d" % index)
		await _frames(2)
		mm.visible_instance_count = -1
		await _frames(2)
		var gpu_rows := await _read_gpu_rows(RenderingServer.multimesh_get_buffer_rd_rid(mm.get_rid()))
		var current := rows.duplicate()
		current[3] = 20
		_check(gpu_rows == rows + current or gpu_rows == current + rows, "motion-vector GPU halves lost a pose at instance %d" % index)


func _check_interpolation_handoff() -> void:
	for explicit_buffer in [false, true]:
		var mm := MultiMesh.new()
		mm.transform_format = MultiMesh.TRANSFORM_3D
		mm.mesh = BoxMesh.new()
		mm.instance_count = 1
		var rows := PackedFloat32Array([1, 0, 0, 10, 0, 1, 0, 0, 0, 0, 1, 0])
		mm.buffer = rows
		await get_tree().physics_frame
		var current := rows.duplicate()
		current[3] = 123
		if explicit_buffer:
			mm.set_buffer_interpolated(current, rows)
		else:
			RenderingServer.multimesh_set_physics_interpolated(mm.get_rid(), true)
			mm.set_instance_transform(0, Transform3D(Basis.IDENTITY, Vector3(123, 0, 0)))
			RenderingServer.multimesh_set_physics_interpolated(mm.get_rid(), false)
		var buffer := RenderingServer.multimesh_get_buffer_rd_rid(mm.get_rid())
		_check(await _read_gpu_rows(buffer) == current, "raw MultiMesh access lost the pending physics pose")
		_check(rd.buffer_update(buffer, 12, 4, PackedFloat32Array([400]).to_byte_array()) == OK, "GPU pose update failed")
		for i in 3:
			await get_tree().physics_frame
		current[3] = 400
		_check(await _read_gpu_rows(buffer) == current, "queued interpolation overwrote a GPU edit")


func _check_meshes() -> void:
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	var vertices := PackedVector3Array([Vector3.ZERO, Vector3.RIGHT, Vector3.UP])
	arrays[Mesh.ARRAY_VERTEX] = vertices
	var triangle := ArrayMesh.new()
	triangle.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	_check(triangle.get_faces() == vertices, "ArrayMesh faces were unavailable on the first read")
	var triangle_buffer := RenderingServer.mesh_surface_get_vertex_buffer_rd_rid(triangle.get_rid(), 0)
	var triangle_patch := PackedFloat32Array([2, 0, 0]).to_byte_array()
	_check(rd.buffer_update(triangle_buffer, 0, triangle_patch.size(), triangle_patch) == OK, "direct mesh buffer update failed")
	for i in 30:
		if rd.buffer_get_data(triangle_buffer).slice(0, triangle_patch.size()) == triangle_patch:
			break
		await _frames(1)
	var triangle_surface := RenderingServer.mesh_get_surface(triangle.get_rid(), 0)
	_check(triangle_surface.vertex_data.slice(0, triangle_patch.size()) == triangle_patch, "mesh retained a stale CPU cache after direct GPU access")
	var box_arrays := BoxMesh.new().surface_get_arrays(0)
	_check(not box_arrays.is_empty() and box_arrays[Mesh.ARRAY_VERTEX] != null and box_arrays[Mesh.ARRAY_VERTEX].size() == 24, "new BoxMesh vertices were unavailable")

	arrays[Mesh.ARRAY_NORMAL] = PackedVector3Array([Vector3.BACK, Vector3.BACK, Vector3.BACK])
	arrays[Mesh.ARRAY_TEX_UV] = PackedVector2Array([Vector2.ZERO, Vector2.RIGHT, Vector2.DOWN])
	arrays[Mesh.ARRAY_BONES] = PackedInt32Array([0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0])
	arrays[Mesh.ARRAY_WEIGHTS] = PackedFloat32Array([1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0])
	arrays[Mesh.ARRAY_INDEX] = PackedInt32Array([0, 1, 2, 0, 2, 1])
	var shape := []
	shape.resize(Mesh.ARRAY_MAX)
	shape[Mesh.ARRAY_VERTEX] = vertices
	shape[Mesh.ARRAY_NORMAL] = arrays[Mesh.ARRAY_NORMAL]
	var mesh := ArrayMesh.new()
	mesh.add_blend_shape("shape")
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays, [shape], {2.0: PackedInt32Array([0, 2, 1])}, Mesh.ARRAY_FLAG_USE_DYNAMIC_UPDATE)
	var surface := RenderingServer.mesh_get_surface(mesh.get_rid(), 0)
	var complete := surface.has("attribute_data") and surface.has("skin_data") and surface.has("index_data") and surface.has("lods") and surface.has("blend_shape_data")
	_check(complete, "packed mesh surface data was incomplete")
	if not complete:
		return
	var vertex_patch := PackedFloat32Array([2, 0, 0]).to_byte_array()
	var attribute_patch := PackedFloat32Array([0.75, 0.5]).to_byte_array()
	var skin_patch: PackedByteArray = surface.skin_data.slice(0, 4)
	skin_patch.encode_u16(0, 1)
	var index_patch := PackedByteArray([1, 0, 0, 0])
	mesh.surface_update_vertex_region(0, 0, vertex_patch)
	mesh.surface_update_attribute_region(0, 0, attribute_patch)
	mesh.surface_update_skin_region(0, 0, skin_patch)
	RenderingServer.mesh_surface_update_index_region(mesh.get_rid(), 0, 0, index_patch)
	var updated := RenderingServer.mesh_get_surface(mesh.get_rid(), 0)
	var patches := {"vertex_data": vertex_patch, "attribute_data": attribute_patch, "skin_data": skin_patch, "index_data": index_patch}
	for field: String in patches:
		var patch: PackedByteArray = patches[field]
		_check(updated.has(field) and updated[field].slice(0, patch.size()) == patch and updated[field].slice(patch.size()) == surface[field].slice(patch.size()), "mesh region update lost data in " + field)
	_check(updated.has("lods") and updated.has("blend_shape_data") and updated.lods == surface.lods and updated.blend_shape_data == surface.blend_shape_data, "mesh update lost LOD or blend shape data")


func _check_images() -> void:
	var image := Image.create_empty(4, 4, false, Image.FORMAT_RGBA8)
	image.fill(Color.RED)
	var texture := ImageTexture.create_from_image(image)
	var copy := texture.get_image()
	_check(copy != null and copy.get_pixel(0, 0) == Color.RED, "ImageTexture did not return its initial upload")
	if copy != null:
		copy.fill(Color.BLUE)
	image.fill(Color.GREEN)
	var original := texture.get_image()
	_check(original != null and original.get_pixel(0, 0) == Color.RED, "ImageTexture returned mutable upload data")
	texture.update(image)
	var updated := texture.get_image()
	_check(updated != null and updated.get_pixel(0, 0) == Color.GREEN, "ImageTexture did not return its latest update")
	image.fill(Color.BLUE)
	texture.set_image(image)
	var replaced := texture.get_image()
	_check(replaced != null and replaced.get_pixel(0, 0) == Color.BLUE, "ImageTexture replacement returned stale data")
	image.fill(Color.RED)
	var texture_rid := RenderingServer.texture_get_rd_texture(texture.get_rid())
	_check(rd.texture_update(texture_rid, 0, image.get_data()) == OK, "RenderingDevice texture update failed")
	var direct := texture.get_image()
	_check(direct != null and direct.get_pixel(0, 0) == Color.RED, "ImageTexture missed a direct RenderingDevice update")


func _run() -> void:
	if rd == null or (OS.has_feature("web") and RenderingServer.get_current_rendering_driver_name() != "webgpu"):
		print("READBACK_TEST_SKIPPED: needs RenderingDevice")
		return
	if RenderingServer.get_current_rendering_method() == "forward_plus":
		get_viewport().use_taa = true
	await _frames(2)
	await _check_multimesh()
	if OS.has_feature("web") and get_viewport().use_taa:
		await _check_motion_vectors()
	get_viewport().use_taa = false
	if OS.has_feature("web"):
		await _frames(2)
		await _check_interpolation_handoff()
	await _check_meshes()
	_check_images()
	# Native Dawn and Vulkan read back synchronously, so the lag checks below hold only on the web.
	if not OS.has_feature("web"):
		print("READBACK_TEST_" + ("FAILED" if failed else "PASSED"))
		get_tree().quit(1 if failed else 0)
		return

	# The synchronous getter lags one request behind: empty first, then the data of the last completed readback.
	var buffer := rd.storage_buffer_create(64, _bytes(1, 64))
	_check(rd.buffer_get_data(buffer).is_empty(), "first buffer_get_data was not empty")
	var data := PackedByteArray()
	for attempt in 10:
		await _frames(1)
		data = rd.buffer_get_data(buffer)
		if not data.is_empty():
			break
	_check(data == _bytes(1, 64), "buffer_get_data never returned the uploaded bytes: %s" % [data.slice(0, 8)])
	rd.buffer_update(buffer, 0, 64, _bytes(100, 64))
	_check(rd.buffer_get_data(buffer) == _bytes(1, 64), "the call after an update did not return the previous readback")
	for attempt in 10:
		await _frames(1)
		data = rd.buffer_get_data(buffer)
		if data == _bytes(100, 64):
			break
	_check(data == _bytes(100, 64), "buffer_get_data never caught up with the update")

	# Callbacks arrive in request order, each with its own data.
	var first := rd.storage_buffer_create(1 << 20, _bytes(7, 1 << 20))
	var middle := _texture(Color(0, 1, 0, 1))
	var last := rd.storage_buffer_create(16, _bytes(200, 16))
	rd.buffer_get_data_async(first, func(bytes: PackedByteArray) -> void:
		order.append("first")
		_check(bytes.size() == 1 << 20 and bytes[0] == 7 and bytes[(1 << 20) - 1] == (7 + (1 << 20) - 1) % 256, "first download has wrong bytes"))
	rd.texture_get_data_async(middle, 0, func(bytes: PackedByteArray) -> void:
		order.append("middle")
		_check(bytes.size() == 64 and bytes[0] == 0 and bytes[1] == 255 and bytes[3] == 255, "texture download has wrong bytes: %s" % [bytes.slice(0, 4)]))
	rd.buffer_get_data_async(last, func(bytes: PackedByteArray) -> void:
		order.append("last")
		_check(bytes == _bytes(200, 16), "last download has wrong bytes"))

	# A texture freed while its download is pending still delivers its data.
	var freed := _texture(Color(1, 0, 0, 1))
	rd.texture_get_data_async(freed, 0, func(bytes: PackedByteArray) -> void:
		order.append("freed")
		_check(bytes.size() == 64 and bytes[0] == 255 and bytes[1] == 0, "freed texture delivered wrong bytes: %s" % [bytes.slice(0, 4)]))
	rd.free_rid(freed)
	for attempt in 20:
		await _frames(1)
		if order.size() == 4:
			break
	_check(order == ["first", "middle", "last", "freed"], "callbacks arrived as %s" % [order])

	# The viewport image is empty until its first readback lands, then holds the rendered color.
	RenderingServer.set_default_clear_color(Color(0, 0, 1, 1))
	var image: Image = null
	for attempt in 20:
		await _frames(1)
		image = get_viewport().get_texture().get_image()
		if image != null and not image.is_empty():
			break
	_check(image != null and not image.is_empty(), "viewport image never arrived")
	if image != null and not image.is_empty():
		var pixel := image.get_pixel(32, 32)
		_check(pixel.b > 0.9 and pixel.r < 0.1, "viewport image has the wrong color: %s" % [pixel])

	for rid in [buffer, first, middle, last]:
		rd.free_rid(rid)
	await _frames(2)
	print("READBACK_TEST_" + ("FAILED" if failed else "PASSED"))
