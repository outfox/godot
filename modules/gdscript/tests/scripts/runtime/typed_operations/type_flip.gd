# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func flip(n: int) -> String:
	var s = 0
	for i in n:
		if i < 2:
			s += i
		else:
			s = str(s) + ":" + str(i)
	return str(s)

func test():
	print(flip(1))
	print(flip(4))
	print(flip(4))
