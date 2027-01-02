# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
class Holder extends Node2D:
	func move() -> Vector2:
		position = Vector2(5.0, 6.0)
		position.x += 2.0
		return position

func test():
	var v: Vector2 = Vector2(1.0, 2.0)
	v.x = 3.5
	v.y = v.x + 2.0
	print(v)
	var v3: Vector3 = Vector3(1.0, 2.0, 3.0)
	v3.z = 9.0
	print(v3.x, " ", v3.y, " ", v3.z)
	var v4: Vector4 = Vector4(1.0, 2.0, 3.0, 4.0)
	v4.w = 8.0
	print(v4.x, " ", v4.w)
	var c: Color = Color(0.1, 0.2, 0.3, 0.4)
	c.r = 0.5
	print(c.r, " ", c.g)
	var vu = Vector2(4.0, 5.0)
	print(vu.x, " ", vu.y)
	vu.x = 7.0
	print(vu.x, " ", vu.y)
	var ax := 1.25
	var ay := -2.5
	var rv := Vector2(ax, ay)
	var rv3 := Vector3(ax, ay, 3.0)
	print(rv, " ", rv3, " ", Vector3(rv3), " ", Vector2(rv))
	var cu = Color(0.5, 0.25, 0.75, 1.0)
	cu.g = 0.125
	print(cu.r, " ", cu.g)
	var v3u = Vector3(1.0, 2.0, 3.0)
	v3u.z = 4.0
	print(v3u.x, " ", v3u.z)
	var rv4 := Vector4(ax, ay, 1.5, 2.5)
	print(rv4, " ", Vector4(rv4))
	var col := Color(0.5, 0.25, 0.75, ax)
	print(col, " ", Color(col))
	var col3 := Color(ax, 0.25, ay)
	print(col3)
	var holder := Holder.new()
	print(holder.move())
	holder.free()
