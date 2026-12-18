# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
class Worker:
	func stress_all(n: int):
		var v2 := Vector2(1.0, 2.0)
		var v3 := Vector3(1.0, 2.0, 3.0)
		var v4 := Vector4(1.0, 2.0, 3.0, 4.0)
		var c := Color(0.1, 0.2, 0.3, 0.4)
		var s2 := 0.0
		var s3 := 0.0
		var s4 := 0.0
		var sc := 0.0
		for i in range(n):
			v2.x += 0.25
			v2.y = v2.y * 1.0
			v3.x += 0.25
			v3.y -= 0.5
			v3.z = v3.z * 1.0 + 0.125
			v4.x += 0.25
			v4.w -= 0.125
			c.r += 0.01
			c.a = c.a * 1.0
			if (i & 1) == 0:
				v2 = v2 + Vector2(0.5, -0.25)
				v4 = v4 + Vector4(0.5, -0.25, 0.125, 0.75)
				c.g -= 0.005
			s2 += v2.x + v2.y
			s3 += v3.x + v3.y + v3.z
			s4 += v4.x + v4.y + v4.z + v4.w
			sc += c.r + c.g + c.b + c.a
		if n <= 1:
			return null
		return [
			int((s2 + v2.x * 10.0 + v2.y * 100.0) * 1000.0),
			int((s3 + v3.x * 10.0 + v3.y * 100.0 + v3.z * 1000.0) * 1000.0),
			int((s4 + v4.x * 10.0 + v4.w * 1000.0) * 1000.0),
			int((sc + c.r * 10.0 + c.a * 1000.0) * 1000.0),
		]

func test():
	var w = Worker.new()
	for i in range(100005):
		w.stress_all(1)
	var r = w.stress_all(120005)
	print("v2=", r[0])
	print("v3=", r[1])
	print("v4=", r[2])
	print("c=", r[3])
