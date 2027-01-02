# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func test():
	print(int(2.9), " ", int(-2.9), " ", float(3), " ", float(-3))
	print(int(7), " ", float(2.5))
	var s := 0
	for i in 5:
		s += int(float(i) * 0.5)
	print(s)
