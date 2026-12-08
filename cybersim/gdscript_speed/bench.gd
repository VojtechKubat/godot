extends SceneTree

func _fib(n: int) -> int:
	return n if n < 2 else _fib(n - 1) + _fib(n - 2)

func _init() -> void:
	var t0 := Time.get_ticks_usec()
	var acc := 0
	for i in 20000000:
		acc += i & 7
	var t1 := Time.get_ticks_usec()
	var v := Vector3.ZERO
	var arr: Array = []
	for i in 2000000:
		v += Vector3(i, 1.0, 2.0) * 0.5
		if i % 4 == 0:
			arr.append(v.length())
	var t2 := Time.get_ticks_usec()
	var f := _fib(27)
	var t3 := Time.get_ticks_usec()
	var d := {}
	for i in 500000:
		d[i] = str(i)
	var t4 := Time.get_ticks_usec()
	print("GDBENCH smyčka %.0f ms · vektory+pole %.0f ms · volání fib %.0f ms · slovník+řetězce %.0f ms (%d %d %d %d)" % [(t1 - t0) / 1000.0, (t2 - t1) / 1000.0, (t3 - t2) / 1000.0, (t4 - t3) / 1000.0, acc, arr.size(), f, d.size()])
	quit()
