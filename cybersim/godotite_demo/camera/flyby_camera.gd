class_name DemoFlybyCamera
extends Camera3D
## Cinematic fly-by camera with a free-flight mode.
##
## In autopilot mode the camera follows a closed, procedurally generated path over the terrain at a
## constant speed (by arc length). Orientation comes from a damped look-ahead point and the camera
## banks gently in turns. Any movement key or right-drag switches to free flight; turning the
## autopilot back on blends the camera onto the nearest path point.

signal autopilot_changed(enabled: bool)
signal lap_completed()

## Autopilot speed along the path in m/s.
var autopilot_speed: float = 60.0
## Base free-flight speed in m/s (changed with the mouse wheel).
var free_speed: float = 40.0
## Minimum height above the terrain kept in free flight.
var ground_clearance: float = 2.0
## Mouse look sensitivity in radians per pixel.
var mouse_sensitivity: float = 0.0025

## True while the camera follows the path. The setter blends back onto the path when enabled.
var autopilot: bool:
	get:
		return _autopilot
	set(value):
		_set_autopilot(value, true)

const SAMPLE_SPACING := 2.0
const BLEND_MIN_SECONDS := 2.0
const BLEND_MAX_SECONDS := 5.0
const MOVE_KEYS: Array[Key] = [KEY_W, KEY_A, KEY_S, KEY_D, KEY_Q, KEY_E]

var _autopilot: bool = false
# Terrain is duck-typed (DemoTerrain API: height_at, size, sea_level, max_height, min_height).
var _terrain: Object = null
var _size: float = 2048.0
var _sea_level: float = 0.0

# Path data: closed polyline sampled every ~SAMPLE_SPACING metres, cumulative 3D arc length.
var _pts: PackedVector3Array = PackedVector3Array()
var _cum: PackedFloat32Array = PackedFloat32Array()
var _length: float = 0.0
var _has_path: bool = false

# Autopilot state.
var _s: float = 0.0
var _speed: float = 0.0
var _look_pos: Vector3 = Vector3.ZERO
var _look_vel: Vector3 = Vector3.ZERO
var _tilt: Vector3 = Vector3.ZERO
var _tilt_vel: Vector3 = Vector3.ZERO
var _blend_t: float = 1.0
var _blend_dur: float = 2.0
var _blend_pos: Vector3 = Vector3.ZERO
var _blend_quat: Quaternion = Quaternion.IDENTITY

# Free flight state.
var _vel: Vector3 = Vector3.ZERO
var _yaw: float = 0.0
var _pitch: float = 0.0
var _roll: float = 0.0
var _keys: Dictionary = {}
var _looking: bool = false

# Measured motion.
var _cur_vel: Vector3 = Vector3.ZERO
var _shown_speed: float = 0.0


func _init() -> void:
	fov = 70.0
	near = 0.3
	far = 6000.0


func _exit_tree() -> void:
	_stop_looking()


func _notification(what: int) -> void:
	if what == NOTIFICATION_APPLICATION_FOCUS_OUT:
		_keys.clear()
		_stop_looking()


# ---------------------------------------------------------------------------------------------
# Public API
# ---------------------------------------------------------------------------------------------

## Builds the closed flight path over the terrain and starts the autopilot at the path start.
## The parameter is typed as Object so any terrain with the DemoTerrain duck-typed API works.
func setup(terrain: Object) -> void:
	_terrain = terrain
	_size = float(terrain.get("size"))
	_sea_level = float(terrain.get("sea_level"))
	_build_path()
	reset_to_path()


## Jumps to the path start and enables the autopilot (no blending).
func reset_to_path() -> void:
	if not _has_path:
		return
	_s = 0.0
	_speed = 0.0
	_vel = Vector3.ZERO
	_cur_vel = Vector3.ZERO
	_blend_t = 1.0
	_init_follow_state()
	var p: Vector3 = _pos_at(0.0)
	var fwd: Vector3 = (_look_pos - p).normalized()
	transform = Transform3D(Basis.looking_at(fwd, (Vector3.UP + _tilt).normalized()), p)
	_set_autopilot(true, false)


## Position along the lap in the range 0..1.
func path_progress() -> float:
	if not _has_path:
		return 0.0
	return _s / _length


## Total path length in metres.
func path_length() -> float:
	return _length


## Current speed of the camera in m/s (smoothed measurement).
func current_speed() -> float:
	return _shown_speed


## Returns the path polyline (every `step`-th sample) for debug drawing.
func path_points(step: int = 8) -> PackedVector3Array:
	var out := PackedVector3Array()
	var i: int = 0
	while i < _pts.size():
		out.append(_pts[i])
		i += maxi(step, 1)
	return out


## Advances the camera by `delta` seconds. Called from _process; public so it can be driven manually.
func advance(delta: float) -> void:
	if delta <= 0.0:
		return
	var prev: Vector3 = position
	if _autopilot and _has_path:
		_step_autopilot(delta)
	else:
		_step_free(delta)
	_cur_vel = (position - prev) / delta
	_shown_speed = lerpf(_shown_speed, _cur_vel.length(), 1.0 - exp(-delta * 5.0))


func _process(delta: float) -> void:
	advance(delta)


# ---------------------------------------------------------------------------------------------
# Input
# ---------------------------------------------------------------------------------------------

func _unhandled_input(event: InputEvent) -> void:
	if event is InputEventKey:
		var key_event: InputEventKey = event
		var code: Key = key_event.physical_keycode
		if key_event.pressed and not key_event.echo:
			_keys[code] = true
			if MOVE_KEYS.has(code) and _autopilot:
				autopilot = false
		elif not key_event.pressed:
			_keys.erase(code)
	elif event is InputEventMouseButton:
		var mb: InputEventMouseButton = event
		if mb.button_index == MOUSE_BUTTON_RIGHT:
			if mb.pressed:
				if _autopilot:
					autopilot = false
				_start_looking()
			else:
				_stop_looking()
		elif mb.pressed and mb.button_index == MOUSE_BUTTON_WHEEL_UP:
			free_speed = clampf(free_speed * 1.2, 1.0, 3000.0)
		elif mb.pressed and mb.button_index == MOUSE_BUTTON_WHEEL_DOWN:
			free_speed = clampf(free_speed / 1.2, 1.0, 3000.0)
	elif event is InputEventMouseMotion and _looking and not _autopilot:
		var mm: InputEventMouseMotion = event
		_yaw -= mm.relative.x * mouse_sensitivity
		_pitch = clampf(_pitch - mm.relative.y * mouse_sensitivity, -1.5, 1.5)


func _start_looking() -> void:
	if _looking:
		return
	_looking = true
	if DisplayServer.get_name() != "headless":
		Input.mouse_mode = Input.MOUSE_MODE_CAPTURED


func _stop_looking() -> void:
	if not _looking:
		return
	_looking = false
	if DisplayServer.get_name() != "headless":
		Input.mouse_mode = Input.MOUSE_MODE_VISIBLE


## Drops key/mouse state whose release event was swallowed by the UI.
func _validate_input_state() -> void:
	if DisplayServer.get_name() == "headless":
		return
	for code: Key in _keys.keys():
		if not Input.is_physical_key_pressed(code):
			_keys.erase(code)
	if _looking and not Input.is_mouse_button_pressed(MOUSE_BUTTON_RIGHT):
		_stop_looking()


# ---------------------------------------------------------------------------------------------
# Autopilot / free flight
# ---------------------------------------------------------------------------------------------

func _set_autopilot(value: bool, blend: bool) -> void:
	if value == _autopilot:
		return
	if value:
		if not _has_path:
			return
		_stop_looking()
		if blend:
			_begin_blend()
		_autopilot = true
	else:
		_autopilot = false
		var euler: Vector3 = basis.get_euler()
		_pitch = euler.x
		_yaw = euler.y
		_roll = euler.z
		_vel = _cur_vel
		_speed = 0.0
	autopilot_changed.emit(_autopilot)


## Leaves the autopilot and puts the camera at `pos`, looking along pitch and yaw (degrees).
func place(pos: Vector3, pitch_deg: float, yaw_deg: float) -> void:
	_set_autopilot(false, false)
	_pitch = deg_to_rad(pitch_deg)
	_yaw = deg_to_rad(yaw_deg)
	_roll = 0.0
	_vel = Vector3.ZERO
	transform = Transform3D(Basis.from_euler(Vector3(_pitch, _yaw, 0.0)), pos)


func _begin_blend() -> void:
	var best: float = INF
	var best_i: int = 0
	for i in _pts.size():
		var d: float = _pts[i].distance_squared_to(position)
		if d < best:
			best = d
			best_i = i
	_s = _cum[best_i]
	_speed = _cur_vel.length()
	_blend_pos = position
	_blend_quat = Quaternion(basis.orthonormalized())
	_blend_dur = clampf(sqrt(best) / (autopilot_speed * 1.5), BLEND_MIN_SECONDS, BLEND_MAX_SECONDS)
	_blend_t = 0.0
	_init_follow_state()


func _init_follow_state() -> void:
	var look_dist: float = _look_ahead()
	_look_pos = _pos_at(_s + look_dist)
	_look_vel = _tangent_at(_s) * autopilot_speed
	_tilt = _tilt_target(_s, maxf(autopilot_speed, 1.0))
	_tilt_vel = Vector3.ZERO


func _look_ahead() -> float:
	return clampf(autopilot_speed * 1.8, 40.0, 220.0)


func _step_autopilot(delta: float) -> void:
	_speed += (autopilot_speed - _speed) * (1.0 - exp(-delta * 1.2))
	_s += _speed * delta
	if _s >= _length:
		_s = fposmod(_s, _length)
		lap_completed.emit()

	var path_pos: Vector3 = _pos_at(_s)
	var look: PackedVector3Array = _damp(_look_pos, _look_vel, _pos_at(_s + _look_ahead()), 0.5, delta)
	_look_pos = look[0]
	_look_vel = look[1]
	var tilt: PackedVector3Array = _damp(_tilt, _tilt_vel, _tilt_target(_s, maxf(_speed, 1.0)), 0.6, delta)
	_tilt = tilt[0]
	_tilt_vel = tilt[1]

	var pos: Vector3 = path_pos
	var fwd: Vector3 = _look_pos - pos
	if fwd.length_squared() < 0.01:
		fwd = _tangent_at(_s)
	var target_basis: Basis = Basis.looking_at(fwd.normalized(), (Vector3.UP + _tilt).normalized())
	var q: Quaternion = Quaternion(target_basis.orthonormalized())

	if _blend_t < 1.0:
		_blend_t = minf(_blend_t + delta / _blend_dur, 1.0)
		var w: float = _blend_t * _blend_t * _blend_t * (_blend_t * (_blend_t * 6.0 - 15.0) + 10.0)
		pos = _blend_pos.lerp(path_pos, w)
		q = _blend_quat.slerp(q, w)
	transform = Transform3D(Basis(q), pos)


func _step_free(delta: float) -> void:
	_validate_input_state()
	var dir := Vector3.ZERO
	if _keys.has(KEY_W):
		dir -= basis.z
	if _keys.has(KEY_S):
		dir += basis.z
	if _keys.has(KEY_A):
		dir -= basis.x
	if _keys.has(KEY_D):
		dir += basis.x
	if _keys.has(KEY_E):
		dir += Vector3.UP
	if _keys.has(KEY_Q):
		dir -= Vector3.UP
	var speed: float = free_speed
	if _keys.has(KEY_SHIFT):
		speed *= 4.0
	if _keys.has(KEY_CTRL):
		speed *= 0.25
	var target_vel: Vector3 = dir.normalized() * speed if dir.length_squared() > 0.0 else Vector3.ZERO
	_vel += (target_vel - _vel) * (1.0 - exp(-delta * 5.0))
	var pos: Vector3 = position + _vel * delta
	if _terrain != null:
		var floor_y: float = float(_terrain.call("height_at", pos.x, pos.z)) + ground_clearance
		if pos.y < floor_y:
			pos.y = floor_y
			_vel.y = maxf(_vel.y, 0.0)
	_roll *= exp(-delta * 2.5)
	transform = Transform3D(Basis.from_euler(Vector3(_pitch, _yaw, _roll)), pos)


# ---------------------------------------------------------------------------------------------
# Path evaluation
# ---------------------------------------------------------------------------------------------

func _pos_at(s: float) -> Vector3:
	var n: int = _pts.size()
	var ss: float = fposmod(s, _length)
	var i: int = clampi(_cum.bsearch(ss) - 1, 0, n - 1)
	var seg: float = _cum[i + 1] - _cum[i]
	var t: float = clampf((ss - _cum[i]) / seg, 0.0, 1.0) if seg > 0.0 else 0.0
	return _pts[i].cubic_interpolate(_pts[(i + 1) % n], _pts[(i - 1 + n) % n], _pts[(i + 2) % n], t)


func _tangent_at(s: float) -> Vector3:
	return (_pos_at(s + 1.5) - _pos_at(s - 1.5)).normalized()


## Banking vector (toward the centre of the turn) for the path at `s` flown at `speed`.
func _tilt_target(s: float, speed: float) -> Vector3:
	var d: float = 25.0
	var t1: Vector3 = _tangent_at(s - d * 0.5)
	var t2: Vector3 = _tangent_at(s + d * 0.5)
	t1.y = 0.0
	t2.y = 0.0
	var curvature: Vector3 = (t2 - t1) / d
	var tilt: Vector3 = curvature * (speed * speed / 9.81 * 0.12)
	return tilt.limit_length(0.22)


## Critically damped smoothing (SmoothDamp). Returns [new value, new velocity].
func _damp(cur: Vector3, vel: Vector3, target: Vector3, smooth_time: float, dt: float) -> PackedVector3Array:
	var omega: float = 2.0 / maxf(smooth_time, 0.0001)
	var x: float = omega * dt
	var e: float = 1.0 / (1.0 + x + 0.48 * x * x + 0.235 * x * x * x)
	var change: Vector3 = cur - target
	var temp: Vector3 = (vel + change * omega) * dt
	var new_vel: Vector3 = (vel - temp * omega) * e
	var new_val: Vector3 = target + (change + temp) * e
	return PackedVector3Array([new_val, new_vel])


# ---------------------------------------------------------------------------------------------
# Path generation
# ---------------------------------------------------------------------------------------------

func _height(x: float, z: float) -> float:
	return float(_terrain.call("height_at", x, z))


func _build_path() -> void:
	var ctrl: PackedVector3Array = _generate_control_points()  # x, clearance (y), z
	var limit: float = _size * 0.4

	# Dense closed Catmull-Rom through the control points.
	var dense := PackedVector3Array()
	var n_ctrl: int = ctrl.size()
	for i in n_ctrl:
		var p0: Vector3 = ctrl[(i - 1 + n_ctrl) % n_ctrl]
		var p1: Vector3 = ctrl[i]
		var p2: Vector3 = ctrl[(i + 1) % n_ctrl]
		var p3: Vector3 = ctrl[(i + 2) % n_ctrl]
		var steps: int = 48
		for k in steps:
			dense.append(p1.cubic_interpolate(p2, p0, p3, float(k) / steps))
	for i in dense.size():
		dense[i].x = clampf(dense[i].x, -limit, limit)
		dense[i].z = clampf(dense[i].z, -limit, limit)

	# Resample uniformly by horizontal arc length.
	var nd: int = dense.size()
	var dcum := PackedFloat32Array()
	dcum.resize(nd + 1)
	var acc: float = 0.0
	for i in nd:
		dcum[i] = acc
		var a: Vector3 = dense[i]
		var b: Vector3 = dense[(i + 1) % nd]
		acc += Vector2(b.x - a.x, b.z - a.z).length()
	dcum[nd] = acc
	var n: int = maxi(int(acc / SAMPLE_SPACING), 16)
	var xz := PackedVector3Array()
	xz.resize(n)
	var j: int = 0
	for i in n:
		var target_s: float = acc * float(i) / n
		while j < nd - 1 and dcum[j + 1] <= target_s:
			j += 1
		var seg: float = dcum[j + 1] - dcum[j]
		var t: float = (target_s - dcum[j]) / seg if seg > 0.0 else 0.0
		xz[i] = dense[j].lerp(dense[(j + 1) % nd], t)

	# Round off tight corners (petal tips) by smoothing the horizontal positions.
	var sm_r: int = int(100.0 / (acc / n))
	for axis in 2:
		var comp := PackedFloat32Array()
		comp.resize(n)
		for i in n:
			comp[i] = xz[i].x if axis == 0 else xz[i].z
		for pass_i in 2:
			comp = _box(comp, sm_r)
		for i in n:
			if axis == 0:
				xz[i].x = comp[i]
			else:
				xz[i].z = comp[i]

	# Terrain height window: maximum over a ring around each sample, then max-filter and two box
	# filters whose combined radius equals the max-filter radius (guarantees result >= raw ground).
	var spacing: float = acc / n
	var ground := PackedFloat32Array()
	ground.resize(n)
	var ring: float = 30.0
	for i in n:
		var p: Vector3 = xz[i]
		var g: float = _height(p.x, p.z)
		for k in 8:
			var ang: float = TAU * k / 8.0
			g = maxf(g, _height(p.x + cos(ang) * ring, p.z + sin(ang) * ring))
		ground[i] = maxf(g, _sea_level)
	var max_r: int = int(100.0 / spacing)
	var floor_alt: PackedFloat32Array = _box(_box(_max_filter(ground, max_r), max_r / 2), max_r / 2)
	var clearance := PackedFloat32Array()
	clearance.resize(n)
	for i in n:
		clearance[i] = xz[i].y
	clearance = _box(clearance, int(80.0 / spacing))

	_pts.resize(n)
	for i in n:
		var c: float = maxf(clearance[i], 20.0)
		_pts[i] = Vector3(xz[i].x, floor_alt[i] + c, xz[i].z)

	# Cumulative 3D arc length (n + 1 entries, the last closes the loop).
	_cum.resize(n + 1)
	var total: float = 0.0
	for i in n:
		_cum[i] = total
		total += _pts[i].distance_to(_pts[(i + 1) % n])
	_cum[n] = total
	_length = total
	_has_path = true


func _generate_control_points() -> PackedVector3Array:
	var rng := RandomNumberGenerator.new()
	rng.seed = 20240601
	var count: int = 44
	var s: float = _size
	var phase_a: float = rng.randf() * TAU
	var phase_b: float = rng.randf() * TAU
	var phase_c: float = rng.randf() * TAU
	var out := PackedVector3Array()
	for i in count:
		var theta: float = TAU * float(i) / count
		var lobe: float = 0.5 + 0.5 * sin(5.0 * theta + phase_a)
		var r_nom: float = s * (0.14 + 0.23 * lobe) + s * 0.025 * sin(7.0 * theta + phase_b)
		r_nom = minf(r_nom, s * 0.365)
		# Altitude profile: -1 = low pass through a valley, +1 = high overview section.
		var mode: float = sin(2.0 * theta + phase_c)
		var best: Vector3 = Vector3(cos(theta) * r_nom, 0.0, sin(theta) * r_nom)
		var best_score: float = -INF
		for dr: float in [-0.04, -0.02, 0.0, 0.02, 0.04]:
			for dt: float in [-0.03, 0.0, 0.03]:
				var r: float = clampf(r_nom + dr * s, s * 0.1, s * 0.37)
				var a: float = theta + dt
				var x: float = cos(a) * r
				var z: float = sin(a) * r
				var h: float = maxf(_height(x, z), _sea_level + 2.0)
				var score: float = 0.0
				if mode > 0.35:
					score = h
				elif mode < -0.1:
					score = -h
				score -= absf(dr) * 20.0 + absf(dt) * 100.0
				if score > best_score:
					best_score = score
					best = Vector3(x, 0.0, z)
		var clear: float = 70.0
		if mode > 0.35:
			clear = 170.0
		elif mode < -0.1:
			clear = 24.0
		out.append(Vector3(best.x, clear, best.z))
	return out


func _max_filter(src: PackedFloat32Array, radius: int) -> PackedFloat32Array:
	var n: int = src.size()
	var out := PackedFloat32Array()
	out.resize(n)
	for i in n:
		var m: float = src[i]
		for k in range(-radius, radius + 1):
			m = maxf(m, src[posmod(i + k, n)])
		out[i] = m
	return out


func _box(src: PackedFloat32Array, radius: int) -> PackedFloat32Array:
	var n: int = src.size()
	var out := PackedFloat32Array()
	out.resize(n)
	if radius <= 0:
		return src.duplicate()
	var w: float = float(2 * radius + 1)
	for i in n:
		var sum: float = 0.0
		for k in range(-radius, radius + 1):
			sum += src[posmod(i + k, n)]
		out[i] = sum / w
	return out
