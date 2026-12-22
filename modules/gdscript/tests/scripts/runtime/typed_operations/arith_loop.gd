# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func compute(n: int) -> int:
	var s := 0
	for i in n:
		s += i
	return s

func test():
	print(compute(100))
	print(compute(100000))
