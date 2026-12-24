# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
class Worker:
	func aabb_loop(n: int) -> float:
		var a := AABB(Vector3(0.0, 0.0, 0.0), Vector3(1.0, 2.0, 3.0))
		var s := 0.0
		for i in range(n):
			a = AABB(Vector3(float(i & 7), 1.0, 2.0), Vector3(2.0, 3.0, 4.0))
			s += a.size.x + a.size.y + a.size.z + a.position.x + a.get_center().x + a.get_center().y
		return s

	func xform_loop(n: int) -> float:
		var t := Transform2D(Vector2(1.0, 2.0), Vector2(3.0, 4.0), Vector2(5.0, 6.0))
		var s := 0.0
		for i in range(n):
			t = Transform2D(Vector2(1.0, 2.0), Vector2(3.0, 4.0), Vector2(float(i & 3), 6.0))
			s += (t * Vector2(1.0, 1.0)).x + t.origin.x + t.x.y + t.get_origin().y
		return s

	func basis_loop(n: int) -> float:
		var b := Basis(Vector3(1.0, 0.0, 0.0), Vector3(0.0, 2.0, 0.0), Vector3(0.0, 0.0, 3.0))
		var s := 0.0
		for i in range(n):
			b = Basis(Vector3(1.0, 0.0, 0.0), Vector3(0.0, 1.0 + float(i & 1), 0.0), Vector3(0.0, 0.0, 1.0))
			var v := b * Vector3(2.0, 3.0, 4.0)
			s += v.x + v.y + v.z + b.x.x + b.y.y + b.z.z + b.get_scale().x
		return s

	func xform3_loop(n: int) -> float:
		var t := Transform3D(Basis(Vector3(1.0, 0.0, 0.0), Vector3(0.0, 1.0, 0.0), Vector3(0.0, 0.0, 1.0)), Vector3(1.0, 2.0, 3.0))
		var s := 0.0
		for i in range(n):
			t = Transform3D(Basis(Vector3(1.0, 0.0, 0.0), Vector3(0.0, 1.0, 0.0), Vector3(0.0, 0.0, 1.0)), Vector3(float(i & 3), 2.0, 3.0))
			var p := t * Vector3(1.0, 2.0, 3.0)
			s += p.x + p.y + p.z + t.origin.x + t.basis.y.y + t.affine_inverse().origin.x
		return s

func test():
	var w = Worker.new()
	for i in range(100005):
		var wa := w.aabb_loop(1)
		var wx := w.xform_loop(1)
		var wb := w.basis_loop(1)
		var wt := w.xform3_loop(1)
		if wa < -1.0 or wx < -1.0 or wb < -1.0 or wt < -1.0:
			print(wa, wx, wb, wt)
	print("aabb=", int(w.aabb_loop(1) * 100.0), " x2=", int(w.xform_loop(1) * 100.0), " basis=", int(w.basis_loop(1) * 100.0), " x3=", int(w.xform3_loop(1) * 100.0))
	print("aabb=", int(w.aabb_loop(10) * 100.0), " x2=", int(w.xform_loop(10) * 100.0), " basis=", int(w.basis_loop(10) * 100.0), " x3=", int(w.xform3_loop(10) * 100.0))
	print("aabb=", int(w.aabb_loop(100) * 100.0), " x2=", int(w.xform_loop(100) * 100.0), " basis=", int(w.basis_loop(100) * 100.0), " x3=", int(w.xform3_loop(100) * 100.0))
