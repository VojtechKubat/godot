class_name DemoWorldBuilder
extends Node
## Generates (or loads from the cache) the demo world: terrain, rocks, their Godotite DAGs and the
## Godot-LOD comparison meshes. Add the node to the scene tree, then `await build(preset)`.
##
## Cache: user://godotite_demo_cache/<id>_v2/ (heights.bin, meta.bin, *.res, `done` written last).
## On failure `finished` is emitted with { "error": String } instead of the usual dictionary.

signal progress(stage: String, fraction: float)
signal finished(world: Dictionary)

const CACHE_ROOT: String = "user://godotite_demo_cache/"
const CACHE_VERSION: String = "v2"
const DONE_FILE: String = "done"
const LOD_MERGE_ANGLE: float = 25.0
const LOD_SPLIT_ANGLE: float = 60.0

var _t0_usec: int = 0


static func presets() -> Array[Dictionary]:
	var list: Array[Dictionary] = [
		{
			"id": "small",
			"name": "Malý (terén 512, ~0,5 M trojúhelníků)",
			"terrain_resolution": 512,
			"terrain_size": 2048.0,
			"rock_variants": 4,
			"rock_detail": 1,
			"rock_count": 40,
			"seed": 2026,
			"description": "Terén 512x512 (0,5 M trojúhelníků) a 40 skal ze 4 variant po 145 tis. trojúhelníků, celkem ~6,3 M trojúhelníků ve zdroji. První sestavení cca 15 s.",
		},
		{
			"id": "medium",
			"name": "Střední (terén 1024, ~2,1 M trojúhelníků)",
			"terrain_resolution": 1024,
			"terrain_size": 2048.0,
			"rock_variants": 6,
			"rock_detail": 2,
			"rock_count": 90,
			"seed": 2026,
			"description": "Terén 1024x1024 (2,1 M trojúhelníků) a 90 skal ze 6 variant po 235 tis. trojúhelníků, celkem ~23 M trojúhelníků ve zdroji. První sestavení cca 30 s.",
		},
		{
			"id": "large",
			"name": "Velký (terén 2048, ~8,4 M trojúhelníků)",
			"terrain_resolution": 2048,
			"terrain_size": 2048.0,
			"rock_variants": 8,
			"rock_detail": 3,
			"rock_count": 150,
			"seed": 2026,
			"description": "Terén 2048x2048 (8,4 M trojúhelníků) a 150 skal z 8 variant po 347 tis. trojúhelníků, celkem ~60 M trojúhelníků ve zdroji. První sestavení cca 100 s.",
		},
	]
	return list


static func _cache_dir(preset: Dictionary) -> String:
	return CACHE_ROOT + String(preset["id"]) + "_" + CACHE_VERSION + "/"


## Parameters that must match for a cache to be valid.
static func _signature(preset: Dictionary) -> String:
	return "%d|%d|%f|%d|%d|%d|%d" % [preset["seed"], preset["terrain_resolution"], preset["terrain_size"],
			preset["rock_variants"], preset["rock_detail"], preset["rock_count"], 2]


static func is_cached(preset: Dictionary) -> bool:
	var marker: String = _cache_dir(preset) + DONE_FILE
	if not FileAccess.file_exists(marker):
		return false
	return FileAccess.get_file_as_string(marker) == _signature(preset)


func _report(stage: String, fraction: float) -> void:
	progress.emit(stage, clampf(fraction, 0.0, 1.0))


func _elapsed() -> float:
	return float(Time.get_ticks_usec() - _t0_usec) / 1000000.0


# Waits (one frame at a time) for a WorkerThreadPool task, reporting `stage` with elapsed seconds.
func _await_task(task: int, stage: String, f0: float, f1: float, expected_s: float) -> void:
	var start: int = Time.get_ticks_usec()
	while not WorkerThreadPool.is_task_completed(task):
		var el: float = float(Time.get_ticks_usec() - start) / 1000000.0
		_report("%s (%d s)" % [stage, int(el)], lerpf(f0, f1, minf(el / maxf(expected_s, 0.1), 0.95)))
		await get_tree().process_frame
	WorkerThreadPool.wait_for_task_completion(task)


func build(preset: Dictionary) -> void:
	_t0_usec = Time.get_ticks_usec()
	var dir: String = _cache_dir(preset)
	if is_cached(preset):
		var cached: Dictionary = await _load_cache(preset, dir)
		if not cached.is_empty():
			cached["from_cache"] = true
			cached["build_seconds"] = _elapsed()
			finished.emit(cached)
			return
		push_warning("DemoWorldBuilder: cache of '%s' is unreadable, rebuilding." % preset["id"])
		_t0_usec = Time.get_ticks_usec()
	var world: Dictionary = await _generate(preset, dir)
	world["from_cache"] = false
	world["build_seconds"] = _elapsed()
	finished.emit(world)


# ----------------------------------------------------------------------------------------------
# Generation
# ----------------------------------------------------------------------------------------------

func _generate(preset: Dictionary, dir: String) -> Dictionary:
	var res: int = preset["terrain_resolution"]
	var tsize: float = preset["terrain_size"]
	var variants: int = preset["rock_variants"]
	var detail: int = preset["rock_detail"]
	var seed_value: int = preset["seed"]
	var big: float = float(res) / 512.0
	var timings: Dictionary = {}

	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(dir))
	if FileAccess.file_exists(dir + DONE_FILE):
		DirAccess.remove_absolute(ProjectSettings.globalize_path(dir + DONE_FILE))

	# 1. Terrain height field.
	var terrain := DemoTerrain.new(seed_value, res, tsize)
	var t: int = Time.get_ticks_usec()
	var task: int = WorkerThreadPool.add_task(terrain.generate, true, "terrain height field")
	await _await_task(task, "Generuji výškovou mapu terénu", 0.0, 0.08, 2.0 + 2.0 * big)
	timings["heights"] = _since(t)

	# 2. Terrain mesh.
	t = Time.get_ticks_usec()
	var mesh_result: Array = [null]
	task = WorkerThreadPool.add_task(func() -> void: mesh_result[0] = terrain.build_mesh(), true, "terrain mesh")
	await _await_task(task, "Vytvářím síť terénu", 0.08, 0.16, 1.0 + 3.0 * big)
	var terrain_full: ArrayMesh = mesh_result[0]
	timings["terrain_mesh"] = _since(t)

	# 3. Rock variants (one task per variant, in parallel).
	t = Time.get_ticks_usec()
	var rock_full: Array[ArrayMesh] = []
	rock_full.resize(variants)
	var rock_tasks: Array[int] = []
	for v in range(variants):
		var idx: int = v
		rock_tasks.append(WorkerThreadPool.add_task(func() -> void:
			rock_full[idx] = DemoRocks.build_rock(seed_value * 101 + idx * 7 + 3, detail),
			true, "rock variant"))
	await _await_tasks(rock_tasks, "Generuji skály", 0.16, 0.36)
	timings["rocks_mesh"] = _since(t)

	var instances: Array[Dictionary] = DemoRocks.scatter(terrain, seed_value, preset["rock_count"], variants)
	_report("Rozmísťuji skály", 0.37)

	# 4. Godot's own LOD meshes, in the background while the Godotite DAGs are built.
	t = Time.get_ticks_usec()
	var lod_terrain: Array = [null]
	var lod_rocks: Array[ArrayMesh] = []
	lod_rocks.resize(variants)
	var lod_tasks: Array[int] = []
	lod_tasks.append(WorkerThreadPool.add_task(func() -> void:
		lod_terrain[0] = _make_godot_lod(terrain_full), false, "godot lod terrain"))
	for v in range(variants):
		var idx2: int = v
		lod_tasks.append(WorkerThreadPool.add_task(func() -> void:
			lod_rocks[idx2] = _make_godot_lod(rock_full[idx2]), false, "godot lod rock"))

	# 5. Godotite DAGs.
	var builder := GodotiteBuilder.new()
	add_child(builder)
	t = Time.get_ticks_usec()
	var terrain_built: Dictionary = await _build_dag(builder, terrain_full, "Godotite: sestavuji DAG terénu",
			0.38, 0.60, 3.0 + 6.0 * big * big)
	if terrain_built.is_empty():
		builder.queue_free()
		return {"error": "Godotite DAG terénu se nepodařilo sestavit."}
	timings["terrain_dag"] = _since(t)
	t = Time.get_ticks_usec()
	var rock_dags: Array[GodotiteDAG] = []
	for v in range(variants):
		var f0: float = lerpf(0.60, 0.86, float(v) / float(variants))
		var f1: float = lerpf(0.60, 0.86, float(v + 1) / float(variants))
		var built: Dictionary = await _build_dag(builder, rock_full[v],
				"Godotite: sestavuji DAG skály %d/%d" % [v + 1, variants], f0, f1, 2.0 + 0.5 * detail)
		if built.is_empty():
			builder.queue_free()
			return {"error": "Godotite DAG skály %d se nepodařilo sestavit." % (v + 1)}
		rock_dags.append(built["dag"])
	timings["rock_dags"] = _since(t)
	var terrain_dag: GodotiteDAG = terrain_built["dag"]
	var terrain_materials: Array = []
	var raw_materials: Variant = terrain_built.get("materials", [])
	if raw_materials is Array:
		terrain_materials = raw_materials
	builder.queue_free()

	t = Time.get_ticks_usec()
	await _await_tasks(lod_tasks, "Generuji LOD Godotu", 0.86, 0.92)
	timings["godot_lods"] = _since(t)
	var terrain_godot_lod: ArrayMesh = lod_terrain[0]

	# 6. Save the cache.
	var source_triangles: int = terrain.triangle_count()
	var rock_tris: PackedInt32Array = PackedInt32Array()
	for m in rock_full:
		rock_tris.append(int(m.surface_get_array_index_len(0) / 3))
	for inst in instances:
		source_triangles += rock_tris[int(inst["variant"])]

	t = Time.get_ticks_usec()
	var save_task: int = WorkerThreadPool.add_task(func() -> void:
		_save_cache(dir, preset, terrain, terrain_dag, terrain_full, terrain_godot_lod, rock_dags,
				rock_full, lod_rocks, instances, source_triangles), false, "save cache")
	await _await_task(save_task, "Ukládám do mezipaměti", 0.92, 0.99, 2.0 + 4.0 * big)
	timings["save"] = _since(t)
	_report("Hotovo", 1.0)
	print("DemoWorldBuilder timings: ", timings)

	var rock_dag_arr: Array[GodotiteDAG] = rock_dags
	var world: Dictionary = {
		"terrain": terrain,
		"terrain_dag": terrain_dag,
		"terrain_materials": terrain_materials,
		"terrain_full": terrain_full,
		"terrain_godot_lod": terrain_godot_lod,
		"rock_dags": rock_dag_arr,
		"rock_full": rock_full,
		"rock_godot_lod": lod_rocks,
		"rock_instances": instances,
		"source_triangles": source_triangles,
		"timings": timings,
	}
	return world


func _since(p_usec: int) -> float:
	return snappedf(float(Time.get_ticks_usec() - p_usec) / 1000000.0, 0.01)


func _await_tasks(p_tasks: Array[int], stage: String, f0: float, f1: float) -> void:
	var start: int = Time.get_ticks_usec()
	while true:
		var done: int = 0
		for id in p_tasks:
			if WorkerThreadPool.is_task_completed(id):
				done += 1
		if done == p_tasks.size():
			break
		var el: int = int(_since(start))
		_report("%s (%d/%d, %d s)" % [stage, done, p_tasks.size(), el], lerpf(f0, f1, float(done) / float(p_tasks.size())))
		await get_tree().process_frame
	for id in p_tasks:
		WorkerThreadPool.wait_for_task_completion(id)


# Builds a DAG with the async builder; keeps the UI alive. Returns {} on failure.
func _build_dag(builder: GodotiteBuilder, mesh: ArrayMesh, stage: String, f0: float, f1: float,
		expected_s: float) -> Dictionary:
	var state: Dictionary = {"done": false, "built": {}}
	var on_done: Callable = func(built: Dictionary) -> void:
		state["built"] = built
		state["done"] = true
	builder.build_finished.connect(on_done, CONNECT_ONE_SHOT)
	var start: int = Time.get_ticks_usec()
	builder.build_from_mesh_async(mesh)
	while not state["done"]:
		var el: float = float(Time.get_ticks_usec() - start) / 1000000.0
		_report("%s (%d s)" % [stage, int(el)], lerpf(f0, f1, minf(el / maxf(expected_s, 0.1), 0.95)))
		await get_tree().process_frame
	var built: Dictionary = state["built"]
	if built.is_empty() or not built.has("dag"):
		return {}
	return built


# Source mesh -> copy with Godot's automatic LODs (ImporterMesh.generate_lods). Thread-safe.
static func _make_godot_lod(p_mesh: ArrayMesh) -> ArrayMesh:
	var im := ImporterMesh.new()
	im.add_surface(Mesh.PRIMITIVE_TRIANGLES, p_mesh.surface_get_arrays(0))
	im.generate_lods(deg_to_rad(LOD_MERGE_ANGLE), deg_to_rad(LOD_SPLIT_ANGLE), [])
	return im.get_mesh()


# ----------------------------------------------------------------------------------------------
# Cache
# ----------------------------------------------------------------------------------------------

func _save_cache(dir: String, preset: Dictionary, terrain: DemoTerrain, terrain_dag: GodotiteDAG,
		terrain_full: ArrayMesh, terrain_godot_lod: ArrayMesh, rock_dags: Array[GodotiteDAG],
		rock_full: Array[ArrayMesh], rock_lods: Array[ArrayMesh], instances: Array[Dictionary],
		source_triangles: int) -> void:
	var hf := FileAccess.open(dir + "heights.bin", FileAccess.WRITE)
	hf.store_buffer(terrain.heights.to_byte_array())
	hf.close()
	var meta := FileAccess.open(dir + "meta.bin", FileAccess.WRITE)
	meta.store_var({
		"instances": instances,
		"source_triangles": source_triangles,
		"variants": rock_full.size(),
	})
	meta.close()
	# One task per resource: saving large meshes is slow and independent.
	var jobs: Array = [[terrain_dag, dir + "terrain_dag.res"], [terrain_full, dir + "terrain_full.res"],
			[terrain_godot_lod, dir + "terrain_lod.res"]]
	for i in range(rock_full.size()):
		jobs.append([rock_dags[i], dir + "rock_dag_%d.res" % i])
		jobs.append([rock_full[i], dir + "rock_full_%d.res" % i])
		jobs.append([rock_lods[i], dir + "rock_lod_%d.res" % i])
	var results: Array[bool] = []
	results.resize(jobs.size())
	var task_ids: Array[int] = []
	for i in range(jobs.size()):
		var idx: int = i
		task_ids.append(WorkerThreadPool.add_task(func() -> void:
			results[idx] = _save(jobs[idx][0], jobs[idx][1]), false, "save cache file"))
	for id in task_ids:
		WorkerThreadPool.wait_for_task_completion(id)
	var ok: bool = not results.has(false)
	if not ok:
		push_error("DemoWorldBuilder: saving the cache failed; it will be rebuilt next time.")
		return
	var done := FileAccess.open(dir + DONE_FILE, FileAccess.WRITE)
	done.store_string(_signature(preset))
	done.close()


func _save(res: Resource, path: String) -> bool:
	var err: Error = ResourceSaver.save(res, path)
	if err != OK:
		push_error("DemoWorldBuilder: cannot save %s (%s)" % [path, error_string(err)])
	return err == OK


func _load_cache(preset: Dictionary, dir: String) -> Dictionary:
	var variants: int = preset["rock_variants"]
	var paths: PackedStringArray = [dir + "terrain_dag.res", dir + "terrain_full.res", dir + "terrain_lod.res"]
	for i in range(variants):
		paths.append(dir + "rock_dag_%d.res" % i)
		paths.append(dir + "rock_full_%d.res" % i)
		paths.append(dir + "rock_lod_%d.res" % i)
	_report("Načítám z mezipaměti", 0.0)
	var heights_file := FileAccess.open(dir + "heights.bin", FileAccess.READ)
	var meta_file := FileAccess.open(dir + "meta.bin", FileAccess.READ)
	if heights_file == null or meta_file == null:
		return {}
	var res: int = preset["terrain_resolution"]
	var bytes: PackedByteArray = heights_file.get_buffer(heights_file.get_length())
	heights_file.close()
	if bytes.size() != (res + 1) * (res + 1) * 4:
		return {}
	var meta: Dictionary = meta_file.get_var()
	meta_file.close()
	var terrain := DemoTerrain.new(preset["seed"], res, preset["terrain_size"])
	terrain.set_heights(bytes.to_float32_array())
	_report("Načítám z mezipaměti", 0.05)

	for p in paths:
		if ResourceLoader.load_threaded_request(p, "", true) != OK:
			return {}
	var pending: Dictionary = {}
	for p in paths:
		pending[p] = true
	var loaded: Dictionary = {}
	while not pending.is_empty():
		var sum: float = 0.0
		for p: String in pending.keys():
			var prog: Array = []
			var status: ResourceLoader.ThreadLoadStatus = ResourceLoader.load_threaded_get_status(p, prog)
			if status == ResourceLoader.THREAD_LOAD_LOADED:
				loaded[p] = ResourceLoader.load_threaded_get(p)
				pending.erase(p)
			elif status == ResourceLoader.THREAD_LOAD_FAILED or status == ResourceLoader.THREAD_LOAD_INVALID_RESOURCE:
				push_warning("DemoWorldBuilder: cannot load " + p)
				return {}
			elif not prog.is_empty():
				sum += float(prog[0])
		var frac: float = (float(loaded.size()) + sum) / float(paths.size())
		_report("Načítám z mezipaměti (%d/%d)" % [loaded.size(), paths.size()], 0.05 + 0.95 * frac)
		await get_tree().process_frame

	var rock_dags: Array[GodotiteDAG] = []
	var rock_full: Array[ArrayMesh] = []
	var rock_lods: Array[ArrayMesh] = []
	for i in range(variants):
		rock_dags.append(loaded[dir + "rock_dag_%d.res" % i])
		rock_full.append(loaded[dir + "rock_full_%d.res" % i])
		rock_lods.append(loaded[dir + "rock_lod_%d.res" % i])
	# Placement is cheap and deterministic, so it is recomputed rather than read from the cache:
	# tuning the scatter then needs no rebuild of the DAGs.
	var instances: Array[Dictionary] = DemoRocks.scatter(terrain, int(preset["seed"]), int(preset["rock_count"]), variants)
	var source_triangles: int = _triangles(loaded[dir + "terrain_full.res"])
	for inst: Dictionary in instances:
		source_triangles += _triangles(rock_full[int(inst["variant"])])
	_report("Hotovo", 1.0)
	return {
		"terrain": terrain,
		"terrain_dag": loaded[dir + "terrain_dag.res"],
		"terrain_materials": [],
		"terrain_full": loaded[dir + "terrain_full.res"],
		"terrain_godot_lod": loaded[dir + "terrain_lod.res"],
		"rock_dags": rock_dags,
		"rock_full": rock_full,
		"rock_godot_lod": rock_lods,
		"rock_instances": instances,
		"source_triangles": source_triangles,
	}


static func _triangles(mesh: ArrayMesh) -> int:
	var total: int = 0
	for i in mesh.get_surface_count():
		var n: int = mesh.surface_get_array_index_len(i)
		total += (n if n > 0 else mesh.surface_get_array_len(i)) / 3
	return total
