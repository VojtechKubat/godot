class_name DemoTerrain
extends RefCounted
## Procedural mountain terrain for the Godotite demo.
##
## Shape: ridged multifractal noise on a domain-warped base grid (massifs selected by a low-frequency
## mask), carved by winding "stream" valleys, with partial terraces (cliff bands), an island-like
## falloff towards the border and fine ridged detail added on the full-resolution grid.
## The base grid is at most BASE_GRID cells per side (cheap native noise calls), then upsampled
## (bicubic) to the requested resolution, so generation time grows slowly with the resolution.
## Heavy loops run in parallel on the WorkerThreadPool and are deterministic for a given seed.

const BASE_GRID: int = 512
const CHUNK_ROWS: int = 32
const WARP_STRENGTH: float = 260.0
const EDGE_FALLOFF: float = 0.22
const EDGE_FLOOR: float = -24.0
const TERRACE_STEP: float = 36.0
const SEA_PERCENTILE: float = 0.2

var resolution: int
var size: float
## (resolution + 1)^2 heights in metres, row-major, row = z.
var heights: PackedFloat32Array = PackedFloat32Array()
var min_height: float = 0.0
var max_height: float = 0.0
var sea_level: float = 0.0

var _seed: int
var _peak: float = 420.0

# Generation-time state, shared read-only with the worker threads.
var _warp_a: FastNoiseLite
var _warp_b: FastNoiseLite
var _mask: FastNoiseLite
var _ridge: FastNoiseLite
var _hills: FastNoiseLite
var _stream: FastNoiseLite
var _terrace_mask: FastNoiseLite
var _base_n: int = BASE_GRID
var _base_step: float = 4.0
var _chunk_results: Array = []
var _detail_bytes: PackedByteArray = PackedByteArray()
var _fine: PackedFloat32Array = PackedFloat32Array()
var _mesh_chunks: Array = []


func _init(p_seed: int, p_resolution: int, p_size: float) -> void:
	_seed = p_seed
	resolution = p_resolution
	size = p_size


static func _make_noise(p_seed: int, p_freq: float, p_octaves: int, p_fractal: int,
		p_gain: float = 0.5, p_lacunarity: float = 2.0, p_weighted: float = 0.0) -> FastNoiseLite:
	var n := FastNoiseLite.new()
	n.noise_type = FastNoiseLite.TYPE_SIMPLEX_SMOOTH
	n.seed = p_seed
	n.frequency = p_freq
	n.fractal_type = p_fractal
	n.fractal_octaves = p_octaves
	n.fractal_lacunarity = p_lacunarity
	n.fractal_gain = p_gain
	n.fractal_weighted_strength = p_weighted
	return n


func _run_parallel(p_callable: Callable, p_count: int) -> void:
	var task: int = WorkerThreadPool.add_group_task(p_callable, p_count, -1, true, "DemoTerrain")
	WorkerThreadPool.wait_for_group_task_completion(task)


## Fills `heights`. Blocks the calling thread (use a worker thread to keep a UI alive).
func generate() -> void:
	var rng := RandomNumberGenerator.new()
	rng.seed = _seed
	_peak = rng.randf_range(390.0, 450.0)
	var s: int = rng.randi()
	_warp_a = _make_noise(s + 1, 0.0011, 3, FastNoiseLite.FRACTAL_FBM)
	_warp_b = _make_noise(s + 2, 0.0011, 3, FastNoiseLite.FRACTAL_FBM)
	_mask = _make_noise(s + 3, 0.00042, 3, FastNoiseLite.FRACTAL_FBM)
	_ridge = _make_noise(s + 4, 0.00058, 7, FastNoiseLite.FRACTAL_RIDGED, 0.5, 2.05, 0.6)
	_hills = _make_noise(s + 5, 0.003, 4, FastNoiseLite.FRACTAL_FBM)
	_stream = _make_noise(s + 6, 0.0013, 2, FastNoiseLite.FRACTAL_FBM)
	_terrace_mask = _make_noise(s + 7, 0.0007, 2, FastNoiseLite.FRACTAL_FBM)

	_base_n = mini(BASE_GRID, resolution)
	_base_step = size / float(_base_n)
	var rows: int = _base_n + 1

	# Pass 1: raw height on the base grid, in parallel by row chunks.
	var chunk_count: int = ceili(float(rows) / float(CHUNK_ROWS))
	_chunk_results.clear()
	_chunk_results.resize(chunk_count)
	_run_parallel(_sample_base_chunk, chunk_count)
	var raw := PackedFloat32Array()
	for c: PackedFloat32Array in _chunk_results:
		raw.append_array(c)
	_chunk_results.clear()

	# Pass 2: normalise to metres, terraces, island falloff.
	var lo: float = INF
	var hi: float = -INF
	for v: float in raw:
		lo = minf(lo, v)
		hi = maxf(hi, v)
	var inv_range: float = 1.0 / maxf(hi - lo, 0.0001)
	var half: float = size * 0.5
	var k: int = 0
	for rz in range(rows):
		var z: float = float(rz) * _base_step - half
		for rx in range(rows):
			var x: float = float(rx) * _base_step - half
			var h: float = (raw[k] - lo) * inv_range
			h = pow(h, 1.35) # more lowland, fewer high peaks
			h *= _peak
			if h > 28.0:
				var t_mask: float = smoothstep(0.0, 0.45, _terrace_mask.get_noise_2d(x, z)) * 0.6
				var t: float = h / TERRACE_STEP
				var fl: float = floorf(t)
				var shaped: float = (fl + smoothstep(0.30, 0.70, t - fl)) * TERRACE_STEP
				h = lerpf(h, shaped, t_mask)
			var edge: float = minf(minf(x + half, half - x), minf(z + half, half - z)) / (size * EDGE_FALLOFF)
			var f: float = smoothstep(0.0, 1.0, clampf(edge, 0.0, 1.0))
			raw[k] = lerpf(EDGE_FLOOR, h, f)
			k += 1

	# Upsample to the full grid and add fine ridged detail.
	var full_rows: int = resolution + 1
	var base: PackedFloat32Array = raw
	if _base_n != resolution:
		var img: Image = Image.create_from_data(rows, rows, false, Image.FORMAT_RF, raw.to_byte_array())
		img.resize(full_rows, full_rows, Image.INTERPOLATE_CUBIC)
		base = img.get_data().to_float32_array()
	var spacing: float = size / float(resolution)
	var detail_noise: FastNoiseLite = _make_noise(s + 8, 0.012 * spacing, 4 if spacing >= 3.0 else (5 if spacing >= 1.5 else 6),
			FastNoiseLite.FRACTAL_RIDGED, 0.5, 2.15, 0.4)
	var detail_img: Image = detail_noise.get_image(full_rows, full_rows, false, false, true)
	_detail_bytes = detail_img.get_data()
	_fine = base
	var fine_chunks: int = ceili(float(full_rows) / float(CHUNK_ROWS))
	_chunk_results.resize(fine_chunks)
	_run_parallel(_detail_chunk, fine_chunks)
	var result := PackedFloat32Array()
	for c: PackedFloat32Array in _chunk_results:
		result.append_array(c)
	_chunk_results.clear()
	_fine = PackedFloat32Array()
	_detail_bytes = PackedByteArray()
	set_heights(result)


func _raw_height(p_x: float, p_z: float) -> float:
	var wx: float = p_x + _warp_a.get_noise_2d(p_x, p_z) * WARP_STRENGTH
	var wz: float = p_z + _warp_b.get_noise_2d(p_x + 517.3, p_z - 211.7) * WARP_STRENGTH
	var m: float = smoothstep(-0.28, 0.38, _mask.get_noise_2d(wx, wz))
	var r: float = clampf(_ridge.get_noise_2d(wx, wz) * 0.5 + 0.55, 0.0, 1.0)
	var mount: float = pow(r, 1.15)
	var hills: float = _hills.get_noise_2d(wx, wz) * 0.5 + 0.5
	var raw: float = lerpf(0.04 + 0.10 * hills, 0.10 + 0.90 * mount, m)
	# Winding stream valleys, deeper inside the massifs.
	var s: float = absf(_stream.get_noise_2d(wx, wz))
	var cut: float = exp(-pow(s / 0.07, 2.0))
	raw -= cut * (0.03 + 0.12 * m)
	return maxf(raw, 0.0)


func _sample_base_chunk(p_chunk: int) -> void:
	var rows: int = _base_n + 1
	var r0: int = p_chunk * CHUNK_ROWS
	var r1: int = mini(r0 + CHUNK_ROWS, rows)
	var out := PackedFloat32Array()
	out.resize((r1 - r0) * rows)
	var half: float = size * 0.5
	var k: int = 0
	for rz in range(r0, r1):
		var z: float = float(rz) * _base_step - half
		for rx in range(rows):
			out[k] = _raw_height(float(rx) * _base_step - half, z)
			k += 1
	_chunk_results[p_chunk] = out


func _detail_chunk(p_chunk: int) -> void:
	var cols: int = resolution + 1
	var r0: int = p_chunk * CHUNK_ROWS
	var r1: int = mini(r0 + CHUNK_ROWS, cols)
	var out := PackedFloat32Array()
	out.resize((r1 - r0) * cols)
	var k: int = r0 * cols
	var o: int = 0
	for _rz in range(r0, r1):
		for _rx in range(cols):
			var h: float = _fine[k]
			var amp: float = 2.5 + 15.0 * clampf((h - 15.0) / 260.0, 0.0, 1.0)
			out[o] = h + (float(_detail_bytes[k]) * 0.00392157 - 0.5) * amp
			k += 1
			o += 1
	_chunk_results[p_chunk] = out


## Sets the height field (cache loading) and recomputes min/max and the sea level.
func set_heights(p: PackedFloat32Array) -> void:
	heights = p
	min_height = INF
	max_height = -INF
	for v: float in heights:
		min_height = minf(min_height, v)
		max_height = maxf(max_height, v)
	sea_level = _compute_sea_level()


func _compute_sea_level() -> float:
	# Percentile of the central 76 % of the map (the island rim is excluded on purpose).
	var cols: int = resolution + 1
	var a: int = int(resolution * 0.12)
	var b: int = int(resolution * 0.88)
	var stride: int = maxi(1, int(float(b - a) / 256.0))
	var samples := PackedFloat32Array()
	for rz in range(a, b, stride):
		for rx in range(a, b, stride):
			samples.append(heights[rz * cols + rx])
	samples.sort()
	if samples.is_empty():
		return min_height
	return samples[int(SEA_PERCENTILE * float(samples.size() - 1))]


func height_at(p_x: float, p_z: float) -> float:
	var cols: int = resolution + 1
	var half: float = size * 0.5
	var fx: float = clampf((p_x + half) / size * float(resolution), 0.0, float(resolution))
	var fz: float = clampf((p_z + half) / size * float(resolution), 0.0, float(resolution))
	var ix: int = mini(int(fx), resolution - 1)
	var iz: int = mini(int(fz), resolution - 1)
	var tx: float = fx - float(ix)
	var tz: float = fz - float(iz)
	var i: int = iz * cols + ix
	var h00: float = heights[i]
	var h10: float = heights[i + 1]
	var h01: float = heights[i + cols]
	var h11: float = heights[i + cols + 1]
	return lerpf(lerpf(h00, h10, tx), lerpf(h01, h11, tx), tz)


func normal_at(p_x: float, p_z: float) -> Vector3:
	var e: float = size / float(resolution)
	return Vector3(height_at(p_x - e, p_z) - height_at(p_x + e, p_z), 2.0 * e,
			height_at(p_x, p_z - e) - height_at(p_x, p_z + e)).normalized()


## Triangle count of build_mesh().
func triangle_count() -> int:
	return 2 * resolution * resolution


## One indexed surface: VERTEX, NORMAL, TEX_UV (world xz / 32). Parallel by row chunks; blocks the
## calling thread (call it from a worker thread to keep a UI alive).
func build_mesh() -> ArrayMesh:
	var cols: int = resolution + 1
	var chunk_count: int = ceili(float(cols) / float(CHUNK_ROWS))
	_mesh_chunks.clear()
	_mesh_chunks.resize(chunk_count)
	_run_parallel(_mesh_chunk, chunk_count)
	var verts := PackedVector3Array()
	var normals := PackedVector3Array()
	var uvs := PackedVector2Array()
	var indices := PackedInt32Array()
	for c: Array in _mesh_chunks:
		verts.append_array(c[0])
		normals.append_array(c[1])
		uvs.append_array(c[2])
		indices.append_array(c[3])
	_mesh_chunks.clear()
	var arrays: Array = []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = verts
	arrays[Mesh.ARRAY_NORMAL] = normals
	arrays[Mesh.ARRAY_TEX_UV] = uvs
	arrays[Mesh.ARRAY_INDEX] = indices
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	return mesh


func _mesh_chunk(p_chunk: int) -> void:
	var cols: int = resolution + 1
	var r0: int = p_chunk * CHUNK_ROWS
	var r1: int = mini(r0 + CHUNK_ROWS, cols)
	var step: float = size / float(resolution)
	var half: float = size * 0.5
	var count: int = (r1 - r0) * cols
	var verts := PackedVector3Array()
	var normals := PackedVector3Array()
	var uvs := PackedVector2Array()
	verts.resize(count)
	normals.resize(count)
	uvs.resize(count)
	var o: int = 0
	var inv_uv: float = 1.0 / 32.0
	for rz in range(r0, r1):
		var z: float = float(rz) * step - half
		var rzm: int = maxi(rz - 1, 0) * cols
		var rzp: int = mini(rz + 1, resolution) * cols
		var row: int = rz * cols
		for rx in range(cols):
			var x: float = float(rx) * step - half
			var rxm: int = maxi(rx - 1, 0)
			var rxp: int = mini(rx + 1, resolution)
			verts[o] = Vector3(x, heights[row + rx], z)
			var dx: float = heights[row + rxm] - heights[row + rxp]
			var dz: float = heights[rzm + rx] - heights[rzp + rx]
			normals[o] = Vector3(dx, 2.0 * step, dz).normalized()
			uvs[o] = Vector2(x * inv_uv, z * inv_uv)
			o += 1
	var quad_rows: int = mini(r1, resolution) - r0
	var indices := PackedInt32Array()
	indices.resize(maxi(quad_rows, 0) * resolution * 6)
	var w: int = 0
	for rz in range(r0, r0 + maxi(quad_rows, 0)):
		var a: int = rz * cols
		for rx in range(resolution):
			var i0: int = a + rx
			var i1: int = i0 + 1
			var i2: int = i0 + cols
			var i3: int = i2 + 1
			indices[w] = i0
			indices[w + 1] = i1
			indices[w + 2] = i2
			indices[w + 3] = i1
			indices[w + 4] = i3
			indices[w + 5] = i2
			w += 6
	_mesh_chunks[p_chunk] = [verts, normals, uvs, indices]
