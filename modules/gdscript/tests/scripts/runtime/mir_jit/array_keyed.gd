# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func test():
	var a: Array = [10, 20, 30, 40]
	print(a[1] + a[3])
	a[2] = 99
	print(a)
	var s := 0
	for i in a.size():
		s += a[i]
	print(s)
