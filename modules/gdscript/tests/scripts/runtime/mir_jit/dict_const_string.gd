# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func test():
	var d := {"abc": 7, "xyz": 9}
	var total := 0
	for i in 6:
		total += d["abc"] + d["xyz"]
	print(total)
	d["abc"] = 11
	var updated := 0
	for i in 4:
		updated += d["abc"] + d["xyz"]
	print(updated)
	var key = "abc"
	print(d[key])
