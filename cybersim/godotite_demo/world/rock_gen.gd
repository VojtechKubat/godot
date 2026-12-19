class_name DemoRocks
extends RefCounted
## Procedural high-poly rocks and their placement on the terrain.
##
## A rock is a spherified cube (six welded grids of N x N quads) displaced by layered noise:
## lumpy bulk, sharp ridged crests, fine grain and horizontal strata, then cut by random planes
## (flat facets with hard edges) and flattened at the bottom. The mesh is closed, indexed, has
## outward normals and no UVs (the shader works in world space). Local size is about radius 1.

const BASE_GRID: int = 80
const GRID_PER_DETAIL: int = 30
const CUT_PLANES: int = 4
const BASE_Y: float = -0.36


## Quads per cube edge for a detail level.
static func grid_for_detail(p_detail: int) -> int:
	return BASE_GRID + GRID_PER_DETAIL * maxi(p_detail, 0)


## Triangle count of build_rock(): detail 0 = 76.8k, 1 = 145k, 2 = 235k, 3 = 347k.
static func triangles_for_detail(p_detail: int) -> int:
	var n: int = grid_for_detail(p_detail)
	return 12 * n * n


static func _noise(p_seed: int, p_freq: float, p_octaves: int, p_fractal: int, p_gain: float = 0.5,
		p_lacunarity: float = 2.0) -> FastNoiseLite:
	var n := FastNoiseLite.new()
	n.noise_type = FastNoiseLite.TYPE_SIMPLEX_SMOOTH
	n.seed = p_seed
	n.frequency = p_freq
	n.fractal_type = p_fractal
	n.fractal_octaves = p_octaves
	n.fractal_gain = p_gain
	n.fractal_lacunarity = p_lacunarity
	return n


static func build_rock(p_seed: int, p_detail: int) -> ArrayMesh:
	var n: int = grid_for_detail(p_detail)
	var m: int = n + 1
	var rng := RandomNumberGenerator.new()
	rng.seed = p_seed * 7919 + 17
	var bulk := _noise(p_seed + 11, 0.9, 3, FastNoiseLite.FRACTAL_FBM)
	var ridged := _noise(p_seed + 23, 1.35, 5, FastNoiseLite.FRACTAL_RIDGED, 0.5, 2.2)
	var grain := _noise(p_seed + 37, 5.5, 3, FastNoiseLite.FRACTAL_FBM)
	var axes := Vector3(rng.randf_range(0.9, 1.25), rng.randf_range(0.65, 0.95), rng.randf_range(0.85, 1.15))
	var ridge_amp: float = rng.randf_range(0.10, 0.19)
	var strata_freq: float = rng.randf_range(3.2, 5.5)
	var strata_amp: float = rng.randf_range(0.015, 0.045)
	# Random cut planes: unit normal + offset (distance from the centre in rock units).
	var cut_n := PackedVector3Array()
	var cut_o := PackedFloat32Array()
	for i in range(CUT_PLANES):
		var dir := Vector3(rng.randf_range(-1.0, 1.0), rng.randf_range(-0.6, 1.0), rng.randf_range(-1.0, 1.0)).normalized()
		cut_n.append(dir)
		cut_o.append(rng.randf_range(0.68, 0.95))

	var lattice := PackedInt32Array()
	lattice.resize(m * m * m)
	lattice.fill(-1)
	var face_ids := PackedInt32Array()
	face_ids.resize(m * m)
	var verts := PackedVector3Array()
	verts.resize(6 * n * n + 2)
	var normals := PackedVector3Array()
	var indices := PackedInt32Array()
	indices.resize(12 * n * n * 3)
	var vcount: int = 0
	var icount: int = 0

	for face in range(6):
		var axis: int = face >> 1
		var sgn: int = (face % 2) * n
		var ua: int = (axis + 1) % 3
		var va: int = (axis + 2) % 3
		for j in range(m):
			for i in range(m):
				var c0: int
				var c1: int
				var c2: int
				if axis == 0:
					c0 = sgn
					c1 = i
					c2 = j
				elif axis == 1:
					c1 = sgn
					c2 = i
					c0 = j
				else:
					c2 = sgn
					c0 = i
					c1 = j
				var key: int = (c0 * m + c1) * m + c2
				var id: int = lattice[key]
				if id < 0:
					id = vcount
					vcount += 1
					lattice[key] = id
					# Spherified cube mapping (even vertex density).
					var cx: float = float(c0) / float(n) * 2.0 - 1.0
					var cy: float = float(c1) / float(n) * 2.0 - 1.0
					var cz: float = float(c2) / float(n) * 2.0 - 1.0
					var x2: float = cx * cx
					var y2: float = cy * cy
					var z2: float = cz * cz
					var dx: float = cx * sqrt(1.0 - y2 * 0.5 - z2 * 0.5 + y2 * z2 / 3.0)
					var dy: float = cy * sqrt(1.0 - z2 * 0.5 - x2 * 0.5 + z2 * x2 / 3.0)
					var dz: float = cz * sqrt(1.0 - x2 * 0.5 - y2 * 0.5 + x2 * y2 / 3.0)
					verts[id] = _shape(dx, dy, dz, bulk, ridged, grain, axes, ridge_amp, strata_freq,
							strata_amp, cut_n, cut_o)
				face_ids[j * m + i] = id
		# Winding: (a, b, c) = (P00, P10, P01) has front normal -(u x v) in Godot's clockwise convention.
		var uv := Vector3.ZERO
		uv[ua] = 1.0
		var vv := Vector3.ZERO
		vv[va] = 1.0
		var face_normal := Vector3.ZERO
		face_normal[axis] = 1.0 if sgn > 0 else -1.0
		var flip: bool = (-uv.cross(vv)).dot(face_normal) < 0.0
		for j in range(n):
			for i in range(n):
				var a: int = face_ids[j * m + i]
				var b: int = face_ids[j * m + i + 1]
				var cc: int = face_ids[(j + 1) * m + i]
				var d: int = face_ids[(j + 1) * m + i + 1]
				if flip:
					indices[icount] = a
					indices[icount + 1] = cc
					indices[icount + 2] = b
					indices[icount + 3] = b
					indices[icount + 4] = cc
					indices[icount + 5] = d
				else:
					indices[icount] = a
					indices[icount + 1] = b
					indices[icount + 2] = cc
					indices[icount + 3] = b
					indices[icount + 4] = d
					indices[icount + 5] = cc
				icount += 6

	verts.resize(vcount)
	# Area-weighted vertex normals. Godot's front normal of (a, b, c) is (a - c) x (a - b).
	normals.resize(vcount)
	for t in range(0, icount, 3):
		var ia: int = indices[t]
		var ib: int = indices[t + 1]
		var ic: int = indices[t + 2]
		var pa: Vector3 = verts[ia]
		var fn: Vector3 = (pa - verts[ic]).cross(pa - verts[ib])
		normals[ia] += fn
		normals[ib] += fn
		normals[ic] += fn
	for v in range(vcount):
		normals[v] = normals[v].normalized()

	var arrays: Array = []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = verts
	arrays[Mesh.ARRAY_NORMAL] = normals
	arrays[Mesh.ARRAY_INDEX] = indices
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	return mesh


static func _shape(p_dx: float, p_dy: float, p_dz: float, p_bulk: FastNoiseLite, p_ridged: FastNoiseLite,
		p_grain: FastNoiseLite, p_axes: Vector3, p_ridge_amp: float, p_strata_freq: float,
		p_strata_amp: float, p_cut_n: PackedVector3Array, p_cut_o: PackedFloat32Array) -> Vector3:
	var b: float = p_bulk.get_noise_3d(p_dx, p_dy, p_dz)
	var r: float = 1.0 + 0.28 * b
	r += p_ridge_amp * p_ridged.get_noise_3d(p_dx, p_dy, p_dz)
	r += 0.03 * p_grain.get_noise_3d(p_dx, p_dy, p_dz)
	var px: float = p_dx * r * p_axes.x
	var py: float = p_dy * r * p_axes.y
	var pz: float = p_dz * r * p_axes.z
	# Strata: sawtooth steps in the radial distance along y, so side walls form ledges.
	var s: float = py * p_strata_freq + b * 1.6
	var saw: float = s - floorf(s)
	var k: float = 1.0 + p_strata_amp * (saw * saw - 0.33)
	px *= k
	pz *= k
	# Planar cuts: project points that stick out of a plane back onto it (flat facets, hard edges).
	for i in range(p_cut_o.size()):
		var nrm: Vector3 = p_cut_n[i]
		# The plane is bent by the ridged noise and the point pulled only part of the way onto
		# it, so facets read as fractured rock rather than as the sides of a box.
		var offset: float = p_cut_o[i] + 0.06 * p_ridged.get_noise_3d(p_dx * 2.1 + i, p_dy * 2.1, p_dz * 2.1)
		var over: float = px * nrm.x + py * nrm.y + pz * nrm.z - offset
		if over > 0.0:
			over *= 0.8
			px -= nrm.x * over
			py -= nrm.y * over
			pz -= nrm.z * over
	# Flattened base.
	if py < BASE_Y:
		py = BASE_Y
	return Vector3(px, py, pz)


## Places `count` rocks on the terrain. Each entry: { "variant": int, "transform": Transform3D }.
## Scale 3-25 m, about 6 % big formations 40-90 m, ~35 % of the small ones in boulder groups next
## to an earlier rock. Rocks are sunk into the ground, kept above the sea level and prefer slopes.
static func scatter(terrain: DemoTerrain, p_seed: int, count: int, variants: int) -> Array[Dictionary]:
	var rng := RandomNumberGenerator.new()
	rng.seed = p_seed * 31 + 5
	var result: Array[Dictionary] = []
	var half: float = terrain.size * 0.5
	var limit: float = half * 0.86
	var attempts: int = 0
	var last_pos := Vector3.ZERO
	var have_last: bool = false
	while result.size() < count and attempts < count * 400:
		attempts += 1
		var big: bool = rng.randf() < 0.12
		var group: bool = have_last and not big and rng.randf() < 0.35
		var x: float
		var z: float
		if group:
			var ang: float = rng.randf() * TAU
			var dist: float = rng.randf_range(20.0, 90.0)
			x = last_pos.x + cos(ang) * dist
			z = last_pos.z + sin(ang) * dist
		else:
			x = rng.randf_range(-limit, limit)
			z = rng.randf_range(-limit, limit)
		if absf(x) > limit or absf(z) > limit:
			continue
		var h: float = terrain.height_at(x, z)
		if h < terrain.sea_level + 1.5:
			continue
		var nrm: Vector3 = terrain.normal_at(x, z)
		var slope: float = 1.0 - nrm.y
		var accept: float = 0.12 + 0.88 * clampf(slope / 0.35, 0.0, 1.0)
		if big:
			accept = 0.35 + 0.65 * clampf(slope / 0.25, 0.0, 1.0)
		if not group and rng.randf() > accept:
			continue
		var scale_m: float
		if big:
			scale_m = rng.randf_range(60.0, 140.0)
		elif group:
			scale_m = rng.randf_range(6.0, 18.0)
		else:
			scale_m = exp(rng.randf_range(log(10.0), log(50.0)))
		var yaw: float = rng.randf() * TAU
		var basis := Basis(Vector3.UP, yaw)
		# Tilt a little towards the terrain normal and randomly.
		var tilt_axis: Vector3 = Vector3.UP.cross(nrm)
		if tilt_axis.length() > 0.001:
			basis = Basis(tilt_axis.normalized(), acos(clampf(nrm.y, -1.0, 1.0)) * 0.6) * basis
		basis = Basis(Vector3.RIGHT, rng.randf_range(-0.25, 0.25)) * basis
		var squash: Vector3 = Vector3(rng.randf_range(0.85, 1.2), rng.randf_range(0.8, 1.35), rng.randf_range(0.85, 1.2)) * scale_m
		basis = basis * Basis.from_scale(squash)
		# Base is at local y = BASE_Y; sink deeper on steeper ground.
		var sink: float = 0.10 + 0.25 * slope
		var origin := Vector3(x, h + sink * scale_m, z)
		result.append({
			"variant": rng.randi() % maxi(variants, 1),
			"transform": Transform3D(basis, origin),
		})
		last_pos = origin
		have_last = true
	return result
