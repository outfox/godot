func check(a: Variant) -> void:
	assert(a == "ok", "expected ok")

func test():
	check("nope")
