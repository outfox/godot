# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
class Worker:
	func scalar_temps(n: int) -> int:
		var acc := 0
		var flt := 1.0
		for i in range(n):
			var a := i + 3
			var b := a * 2 - 1
			var c := b + (i & 7)
			flt = flt + 0.25
			if c > 10 and (i & 1) == 0:
				acc += c
			else:
				acc -= 1
			acc += int(flt) + (a if b < 20 else b)
		return acc

	func struct_ops(n: int) -> Array:
		var v2 := Vector2(1.0, 2.0)
		var v3 := Vector3(1.0, 2.0, 3.0)
		var v4 := Vector4(1.0, 2.0, 3.0, 4.0)
		var c := Color(0.1, 0.2, 0.3, 0.4)
		var vi := Vector4i(1, 2, 3, 4)
		var p := Plane(1.0, 2.0, 3.0, 4.0)
		var q := Quaternion(1.0, 2.0, 3.0, 4.0)
		var ri := Rect2i(1, 2, 3, 4)
		var s := 0.0
		for i in range(n):
			v2.x += 0.25
			v2.y = v2.y * 1.0 - 0.125
			v3.x += 0.25
			v3.z = v3.z + v3.y * 0.5
			v4.w -= 0.125
			c.r += 0.01
			c.g -= 0.005
			vi.x += 1
			vi.w -= 1
			p.x += 0.5
			p.d -= 0.25
			q.y += 0.25
			q.w -= 0.5
			ri.position.x += 1
			ri.size.y -= 1
			var idx := int(i & 1)
			var dyn := v2[idx]
			var sum := v2 + Vector2(0.5, -0.25)
			var mexpr := \
				sum.x + \
				sum.y + \
				dyn
			s += mexpr + v3.length() + v4.x + c.r + c.b + float(vi.x + vi.w) + p.x + p.d + q.y + q.w + float(ri.position.x + ri.size.y)
		var arr := [v2, v3, v4, c]
		return [int(s * 1000.0), arr[0], arr[3], vi, p, q, ri]

	func inline_callee(v: Vector2) -> float:
		return v.x * 2.0 + v.y

	func inline_caller(n: int) -> float:
		var s := 0.0
		for i in range(n):
			var v := Vector2(float(i & 3), 2.0)
			s += inline_callee(v)
		return s

	func type_flip(n: int) -> String:
		var s = 0
		for i in range(n):
			if i < 2:
				s += i
			else:
				s = str(s) + ":" + str(i)
		return str(s)

func test():
	var w = Worker.new()
	for i in range(100005):
		var warm_a := w.scalar_temps(1)
		var warm_b = w.struct_ops(1)
		var warm_c := w.inline_caller(1)
		var warm_d = w.type_flip(1)
		if warm_a == 123456789 and warm_d == "unreachable":
			print(warm_b, warm_c)
	var total := 0
	for i in range(1, 30):
		total += w.scalar_temps(i)
	print("scalar=", total)
	var r = w.struct_ops(120)
	print("sum=", r[0])
	print("vec=", r[1], " color=", r[2])
	print("ints=", r[3], " plane=", r[4], " quat=", r[5], " rect=", r[6])
	print("inline=", int(w.inline_caller(1000) * 1000.0))
	print("flip=", w.type_flip(1), "|", w.type_flip(4), "|", w.type_flip(4))
