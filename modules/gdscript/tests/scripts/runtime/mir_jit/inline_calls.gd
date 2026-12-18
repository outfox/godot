# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
class A:
	func leaf(x: int) -> int:
		return x * 3

	func val(x: int) -> int:
		return leaf(x) + 1

class B extends A:
	func val(x: int) -> int:
		return super.val(x) + 100

class C extends B:
	func val(x: int) -> int:
		return super.val(x) + 1000

func ping(n: int) -> int:
	if n <= 0:
		return 0
	return pong(n - 1)

func pong(n: int) -> int:
	if n <= 0:
		return 1
	return ping(n - 1)

func test():
	var b := B.new()
	print(b.val(10))
	var c := C.new()
	print(c.val(10))
	print(ping(10))
	print(ping(11))
