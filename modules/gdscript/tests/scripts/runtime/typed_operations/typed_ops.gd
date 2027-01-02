# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func fadd(a: float, b: float) -> float:
	return a + b

func imul(a: int, b: int) -> int:
	return a * b

func vec_ops(v: Vector3) -> Vector3:
	return v * 2.0 + Vector3(1, 2, 3)

func test():
	print(fadd(1.5, 2.25))
	print(imul(6, 7))
	print(vec_ops(Vector3(1, 1, 1)))
