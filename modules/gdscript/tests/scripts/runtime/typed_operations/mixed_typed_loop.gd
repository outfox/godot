# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func test():
	var x = 2
	var y = 1.25
	var total := 0
	for i in 12:
		@warning_ignore("unsafe_call_argument")
		total += int(x * y) + (i & 3)
	print(total)
	print(2 * 1.5, " ", 1.5 * 2, " ", 2.5 + 2, " ", 5 - 1.5)
	var acc := 0.0
	acc += 3 * 0.5
	acc += 0.25 + 2
	print(acc)
