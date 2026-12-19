class_name DemoFrameGraph
extends Control
## Compact frame-time graph: frame / GPU / CPU lines over the last samples,
## 16.7 ms and 33.3 ms guide lines, automatic vertical scale and a legend.

const SAMPLE_COUNT: int = 300
const GRAPH_HEIGHT: float = 96.0
const NICE_SCALES: Array[float] = [20.0, 40.0, 60.0, 100.0, 200.0, 400.0, 1000.0]

const COL_FRAME: Color = Color(0.95, 0.95, 0.98)
const COL_GPU: Color = Color(1.0, 0.62, 0.25)
const COL_CPU: Color = Color(0.4, 0.78, 1.0)
const COL_BG: Color = Color(0.0, 0.0, 0.0, 0.28)
const COL_GOOD: Color = Color(0.4, 0.9, 0.5, 0.35)
const COL_WARN: Color = Color(1.0, 0.8, 0.3, 0.35)

var _frame: PackedFloat32Array = PackedFloat32Array()
var _gpu: PackedFloat32Array = PackedFloat32Array()
var _cpu: PackedFloat32Array = PackedFloat32Array()
var _head: int = 0
var _count: int = 0
var _scale: float = 40.0
var _font: Font = null
var _mono: Font = null


func _init() -> void:
	custom_minimum_size = Vector2(0.0, GRAPH_HEIGHT)
	mouse_filter = Control.MOUSE_FILTER_IGNORE
	_frame.resize(SAMPLE_COUNT)
	_gpu.resize(SAMPLE_COUNT)
	_cpu.resize(SAMPLE_COUNT)


## Sets the monospace font used for the legend numbers (optional).
func set_fonts(p_font: Font, p_mono: Font) -> void:
	_font = p_font
	_mono = p_mono


## Adds a sample. A GPU or CPU time <= 0 is treated as "unavailable".
func push_sample(frame_ms: float, gpu_ms: float, cpu_ms: float) -> void:
	_frame[_head] = frame_ms
	_gpu[_head] = gpu_ms
	_cpu[_head] = cpu_ms
	_head = (_head + 1) % SAMPLE_COUNT
	_count = mini(_count + 1, SAMPLE_COUNT)
	queue_redraw()


func clear_samples() -> void:
	_head = 0
	_count = 0
	queue_redraw()


## Value of the newest sample of a series (0 frame, 1 GPU, 2 CPU).
func latest(series: int) -> float:
	if _count == 0:
		return 0.0
	var idx: int = (_head - 1 + SAMPLE_COUNT) % SAMPLE_COUNT
	match series:
		0:
			return _frame[idx]
		1:
			return _gpu[idx]
		_:
			return _cpu[idx]


func _sample_at(arr: PackedFloat32Array, i: int) -> float:
	# i = 0 is the oldest visible sample.
	var start: int = (_head - _count + SAMPLE_COUNT) % SAMPLE_COUNT
	return arr[(start + i) % SAMPLE_COUNT]


func _draw() -> void:
	var font: Font = _font if _font != null else ThemeDB.fallback_font
	var mono: Font = _mono if _mono != null else font
	var legend_h: float = 16.0
	var rect: Rect2 = Rect2(0.0, legend_h + 2.0, size.x, size.y - legend_h - 2.0)
	draw_rect(rect, COL_BG, true)

	# Auto scale: rises immediately, falls slowly, snapped to nice values.
	var peak: float = 0.0
	for i: int in _count:
		peak = maxf(peak, _sample_at(_frame, i))
		peak = maxf(peak, _sample_at(_gpu, i))
		peak = maxf(peak, _sample_at(_cpu, i))
	var target: float = NICE_SCALES[NICE_SCALES.size() - 1]
	for s: float in NICE_SCALES:
		if peak * 1.05 <= s:
			target = s
			break
	if target > _scale:
		_scale = target
	else:
		_scale = lerpf(_scale, target, 0.05)

	# Guide lines.
	for g: Array in [[16.667, COL_GOOD, "16.7"], [33.333, COL_WARN, "33.3"]]:
		var ms: float = g[0]
		if ms < _scale:
			var gy: float = rect.end.y - rect.size.y * ms / _scale
			draw_line(Vector2(rect.position.x, gy), Vector2(rect.end.x, gy), g[1], 1.0)
			draw_string(font, Vector2(rect.position.x + 3.0, gy - 2.0), g[2], HORIZONTAL_ALIGNMENT_LEFT, -1.0, 10, g[1])

	# Series.
	if _count > 1:
		var has_gpu: bool = false
		var has_cpu: bool = false
		for i: int in _count:
			if _sample_at(_gpu, i) > 0.0:
				has_gpu = true
			if _sample_at(_cpu, i) > 0.0:
				has_cpu = true
		if has_cpu:
			_draw_series(_cpu, rect, COL_CPU)
		if has_gpu:
			_draw_series(_gpu, rect, COL_GPU)
		_draw_series(_frame, rect, COL_FRAME)

	# Legend.
	var x: float = 0.0
	var items: Array = [["Snímek", COL_FRAME, 0], ["GPU", COL_GPU, 1], ["CPU", COL_CPU, 2]]
	for it: Array in items:
		var col: Color = it[1]
		draw_rect(Rect2(x, 4.0, 8.0, 8.0), col, true)
		var v: float = latest(it[2])
		var txt: String = "%s %s" % [it[0], ("%.1f" % v) if v > 0.0 else "-"]
		draw_string(mono, Vector2(x + 12.0, 12.0), txt, HORIZONTAL_ALIGNMENT_LEFT, -1.0, 12, col)
		x += 12.0 + mono.get_string_size(txt, HORIZONTAL_ALIGNMENT_LEFT, -1.0, 12).x + 12.0
	var scale_txt: String = "%d ms" % int(round(_scale))
	draw_string(mono, Vector2(0.0, 12.0), scale_txt, HORIZONTAL_ALIGNMENT_RIGHT, size.x, 11, Color(1, 1, 1, 0.45))


func _draw_series(arr: PackedFloat32Array, rect: Rect2, col: Color) -> void:
	var pts: PackedVector2Array = PackedVector2Array()
	pts.resize(_count)
	var step: float = rect.size.x / float(SAMPLE_COUNT - 1)
	var x0: float = rect.end.x - step * float(_count - 1)
	for i: int in _count:
		var v: float = clampf(_sample_at(arr, i) / _scale, 0.0, 1.0)
		pts[i] = Vector2(x0 + step * float(i), rect.end.y - rect.size.y * v)
	draw_polyline(pts, col, 1.3, false)
