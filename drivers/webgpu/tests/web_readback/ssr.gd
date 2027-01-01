# A red box above a black mirror. The lower sample can only come from the reflection.
extends Node


func _ready() -> void:
	if RenderingServer.get_current_rendering_driver_name() != "webgpu" or RenderingServer.get_current_rendering_method() != "forward_plus":
		print("READBACK_TEST_FAILED: SSR requires WebGPU Forward+")
		return
	var camera := Camera3D.new()
	add_child(camera)
	camera.position = Vector3(0, 1.6, 4)
	camera.look_at(Vector3(0, 0.6, 0))
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	camera.environment = environment
	for emitter in [false, true]:
		var box := MeshInstance3D.new()
		box.mesh = BoxMesh.new()
		var material := StandardMaterial3D.new()
		material.metallic = 1.0
		material.roughness = 0.08
		if emitter:
			box.position.y = 0.7
			material.emission_enabled = true
			material.emission = Color.RED
		else:
			box.position.y = -0.5
			box.scale = Vector3(10, 1, 10)
		box.material_override = material
		add_child(box)

	for mode in ["off", "half", "full"]:
		environment.ssr_enabled = mode != "off"
		RenderingServer.environment_set_ssr_half_size(mode == "half")
		for i in 24:
			await RenderingServer.frame_post_draw
		var image: Image
		for attempt in 30:
			image = get_viewport().get_texture().get_image()
			if image != null and not image.is_empty():
				break
			await RenderingServer.frame_post_draw
		if image == null or image.is_empty():
			print("READBACK_TEST_FAILED: no viewport image for ", mode)
			return
		var center := image.get_width() / 2
		var source := image.get_pixel(center, image.get_height() / 2)
		var reflected := image.get_pixel(center, image.get_height() * 7 / 10)
		print("SSR ", mode, " source ", source, " reflection ", reflected)
		var correct_red := reflected.r < 0.1 if mode == "off" else reflected.r > 0.5
		if source.r < 0.8 or not correct_red or reflected.g > 0.1 or reflected.b > 0.1:
			print("READBACK_TEST_FAILED: incorrect reflection for ", mode)
			return

	# Force the history, depth and color pyramids to be replaced repeatedly.
	var textures: int
	var buffers: int
	for i in 40:
		if i == 8:
			textures = JavaScriptBridge.eval("window.countGPUTexture()")
			buffers = JavaScriptBridge.eval("window.countGPUBuffer()")
		RenderingServer.environment_set_ssr_half_size(i % 2 == 0)
		await RenderingServer.frame_post_draw
	var final_textures: int = JavaScriptBridge.eval("window.countGPUTexture()")
	var final_buffers: int = JavaScriptBridge.eval("window.countGPUBuffer()")
	print("SSR textures ", textures, " -> ", final_textures, ", buffers ", buffers, " -> ", final_buffers)
	if textures <= 0 or buffers <= 0 or final_textures > textures or final_buffers > buffers:
		print("READBACK_TEST_FAILED: live GPU resources grew after 32 SSR replacements")
		return
	print("READBACK_TEST_PASSED")
