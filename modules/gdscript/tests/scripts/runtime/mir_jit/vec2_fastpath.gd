# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func spin(n: int) -> Vector2:
	var v := Vector2(1.0, 0.0)
	for i in n:
		v = (v * 1.5 + Vector2(0.25, -0.5)).rotated(0.5)
	return v

func test():
	var a := spin(3)
	print(int(a.x * 1000), " ", int(a.y * 1000))
	var b := Vector2(2.0, 3.0) * 2.0 + Vector2(1.0, 1.0)
	print(b)
