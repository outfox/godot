# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func check(a: Variant) -> void:
	assert(a == "ok", "expected ok")

func test():
	check("nope")
