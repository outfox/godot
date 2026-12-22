# SPDX-License-Identifier: MIT
# 2dog: this file is part of https://2dog.dev
func test():
	var x := 0.5
	var i := 0
	print(sin(x), " ", cos(x), " ", tan(x), " ", asin(x), " ", acos(x), " ", atan(x))
	print(sinh(x), " ", cosh(x), " ", tanh(x), " ", asinh(x), " ", acosh(2.0), " ", atanh(x))
	print(deg_to_rad(180.0), " ", rad_to_deg(PI), " ", linear_to_db(0.5), " ", db_to_linear(-6.0))
	print(is_nan(NAN), " ", is_inf(INF), " ", is_finite(x), " ", is_zero_approx(0.0), " ", is_equal_approx(1.0, 1.0000001))
	print(fmod(5.5, 2.0), " ", fposmod(-5.5, 2.0), " ", atan2(1.0, 2.0), " ", snappedf(1.3, 0.5), " ", pingpong(3.5, 2.0), " ", angle_difference(0.0, 3.14))
	print(posmod(-5, 3), " ", snappedi(1.7, 2), " ", wrapi(5, 2, 4), " ", nearest_po2(7))
	print(lerpf(0.0, 10.0, 0.25), " ", inverse_lerp(0.0, 10.0, 4.0), " ", smoothstep(0.0, 1.0, 0.25))
	print(move_toward(0.0, 10.0, 2.0), " ", lerp_angle(0.0, 1.0, 0.5), " ", rotate_toward(0.0, 1.0, 0.2), " ", wrapf(5.0, 2.0, 4.0))
	print(remap(5.0, 0.0, 10.0, 0.0, 100.0), " ", sin(i), " ", lerpf(i, 2, 1))
	print(randi_range(5, 5), " ", randf_range(2.5, 2.5), " ", randfn(1.0, 0.0), " ", randi() >= 0, " ", randf() >= 0.0)
