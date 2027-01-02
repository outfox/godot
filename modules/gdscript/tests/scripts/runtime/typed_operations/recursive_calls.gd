# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func fib(n: int) -> int:
	if n <= 1:
		return n
	return fib(n - 1) + fib(n - 2)

func test():
	print(fib(0), " ", fib(1), " ", fib(5), " ", fib(10))
	var sum := 0
	for i in 6:
		sum += fib(i)
	print(sum)
