# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
@warning_ignore_start("return_value_discarded")
func test():
	var v2 := Vector2(3.0, 4.0)
	var v3 := Vector3(1.0, 2.0, 3.0)
	var v3b := Vector3(4.0, 5.0, 6.0)
	print(v2.length(), " ", v2.length_squared(), " ", v2.normalized(), " ", v2.dot(Vector2(1.0, 2.0)))
	print(v2.distance_to(Vector2.ZERO), " ", v2.distance_squared_to(Vector2.ZERO), " ", v2.angle(), " ", v2.angle_to(Vector2(0.0, 1.0)), " ", v2.angle_to_point(Vector2.ZERO))
	print(v2.move_toward(Vector2.ZERO, 1.0), " ", v2.lerp(Vector2.ZERO, 0.5))
	print(v3.length(), " ", v3.length_squared(), " ", v3.normalized(), " ", v3.dot(v3b), " ", v3.cross(v3b))
	print(v3.distance_to(v3b), " ", v3.distance_squared_to(v3b), " ", v3.angle_to(v3b), " ", v3.move_toward(Vector3.ZERO, 1.0), " ", v3.lerp(Vector3.ZERO, 0.5))
	var arr: Array = [1, 2, 3]
	arr.append(4)
	arr.push_back(5)
	arr.push_front(0)
	print(arr.size(), " ", arr.has(3), " ", arr.has(9), " ", arr.find(4), " ", arr.find(2, 2), " ", arr.pop_back(), " ", arr.pop_front(), " ", arr.size())
	arr.resize(2)
	print(arr)
	arr.clear()
	print(arr.size())
	var d: Dictionary = {"a": 1, "b": 2}
	print(d.size(), " ", d.has("a"), " ", d.has("z"), " ", d.get("a"), " ", d.get("z", 99), " ", d.get("z"))
	print(d.erase("a"), " ", d.keys(), " ", d.values())
	d.clear()
	print(d.size())
	var s := "  Hello World  "
	print(s.is_empty(), " ", s.begins_with("  H"), " ", s.ends_with("  "), " ", s.contains("World"), " ", s.find("World"), " ", s.find("o", 6))
	print(s.substr(2, 5), " ", s.substr(2), " ", s.replace("World", "There"), " ", s.to_lower(), " ", s.to_upper(), " ", s.strip_edges(), " ", s.strip_edges(true, false))
	print("x {a} y".format({"a": 42}), " ", "%s %d" % ["hi", 5], " ", "%s" % "ok")
	print(Vector2.from_angle(0.5), " ", Color.from_hsv(0.5, 1.0, 1.0), " ", Color.from_hsv(0.5, 1.0, 1.0, 0.5), " ", String.chr(65))
