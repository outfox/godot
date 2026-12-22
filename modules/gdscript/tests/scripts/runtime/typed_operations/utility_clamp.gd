# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func test():
	print(clampi(0, 10, 5))
	print(clampi(7, 10, 5))
	print(clampi(20, 10, 5))
	print(clampi(3, 0, 5))
	print(clampi(7, 0, 5))
	print(clampi(-1, 0, 5))
